#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "runtime/unique.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

// zsh arrays (#283): the state that holds them, and the executor that writes
// them. The expander's half is in expander_tests.cpp, the parser's in
// parser_tests.cpp, and what they cost in allocation_tests.cpp.

namespace {

std::vector<std::string> elements_of(const shell_state& state, std::string_view name) {
	parameter_value v;
	std::vector<std::string> out;
	if (!state.lookup_value(name, v) || !v.is_array)
		return {"<not an array>"};
	for (uint32_t i = 0; i < v.elements.count; ++i)
		out.emplace_back(v.elements[i]);
	return out;
}

using strings = std::vector<std::string>;

} // namespace

// --- the state ----------------------------------------------------------------

TEST(ShellStateArray, SetStoresTheElementsInOrder) {
	shell_state state;
	const std::string_view in[] = {"a", "", "b c"};
	ASSERT_TRUE(state.set_array("f", in));
	EXPECT_TRUE(state.is_array("f"));
	EXPECT_EQ(state.array_length("f"), 3u);
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "", "b c"}));
}

TEST(ShellStateArray, AnArrayIsUnsetToEveryScalarReader) {
	shell_state state;
	const std::string_view in[] = {"7"};
	ASSERT_TRUE(state.set_array("f", in));
	std::string_view value;
	EXPECT_FALSE(state.lookup("f", value));
	EXPECT_FALSE(state.defined("f"));
	EXPECT_EQ(state.get("f"), 7) << "arithmetic reads the elements, joined";
}

TEST(ShellStateArray, AppendGrowsAnArrayAndPromotesAScalar) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	const std::string_view cd[] = {"c", "d"};
	ASSERT_TRUE(state.set_array("f", ab));
	ASSERT_TRUE(state.append_array("f", cd));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b", "c", "d"}));

	ASSERT_TRUE(state.set("s", "x"));
	ASSERT_TRUE(state.append_array("s", cd));
	EXPECT_EQ(elements_of(state, "s"), (strings{"x", "c", "d"}));

	ASSERT_TRUE(state.append_array("u", cd));
	EXPECT_EQ(elements_of(state, "u"), (strings{"c", "d"}));
}

TEST(ShellStateArray, AScalarWriteMakesTheNameAScalarAgain) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	ASSERT_TRUE(state.set("f", "c"));
	EXPECT_FALSE(state.is_array("f"));
	std::string_view value;
	ASSERT_TRUE(state.lookup("f", value));
	EXPECT_EQ(value, "c");
}

TEST(ShellStateArray, AReleasedSlotIsReusedByTheNextArray) {
	// ASan cannot see a stale slot - it is an index, not a pointer - so reuse is
	// asserted by what the NEW array holds rather than by a crash.
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	const std::string_view xyz[] = {"x", "y", "z"};
	ASSERT_TRUE(state.set_array("f", ab));
	ASSERT_TRUE(state.unset("f"));
	ASSERT_TRUE(state.set_array("g", xyz));
	EXPECT_EQ(elements_of(state, "g"), (strings{"x", "y", "z"}));
	EXPECT_FALSE(state.is_array("f"));
	ASSERT_TRUE(state.set("g", "scalar"));
	ASSERT_TRUE(state.set_array("h", ab));
	EXPECT_EQ(elements_of(state, "h"), (strings{"a", "b"}));
	ASSERT_TRUE(state.set_array("g", xyz));
	EXPECT_EQ(elements_of(state, "h"), (strings{"a", "b"})) << "two names, one slot";
	EXPECT_EQ(elements_of(state, "g"), (strings{"x", "y", "z"}));
}

TEST(ShellStateArray, AReadonlyNameRefusesEveryArrayWrite) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	state.mark_readonly("f");
	EXPECT_FALSE(state.set_array("f", ab));
	EXPECT_FALSE(state.append_array("f", ab));
	EXPECT_FALSE(state.unset("f"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
	state.mark_readonly("r");
	EXPECT_FALSE(state.set_array("r", ab));
	EXPECT_FALSE(state.is_array("r"));
}

TEST(ShellStateArray, TheListingRowsCarryTheElements) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	bool seen = false;
	for (const auto& row : state.variables()) {
		if (row.name != "f")
			continue;
		seen = true;
		EXPECT_TRUE(row.is_array);
		ASSERT_EQ(row.elements.count, 2u);
		EXPECT_EQ(row.elements[1], "b");
	}
	EXPECT_TRUE(seen);
}

TEST(ShellStateArray, TheEnvironmentLeavesAnExportedArrayOut) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("LESH_ARRAY_TEST", ab));
	state.mark_exported("LESH_ARRAY_TEST");
	EXPECT_TRUE(state.is_exported("LESH_ARRAY_TEST"));
	for (char** e = state.environment_block(); *e != nullptr; ++e)
		EXPECT_NE(std::strncmp(*e, "LESH_ARRAY_TEST=", 16), 0) << *e;
	// The flag stays, and catches the next scalar.
	ASSERT_TRUE(state.set("LESH_ARRAY_TEST", "now"));
	bool found = false;
	for (char** e = state.environment_block(); *e != nullptr; ++e)
		found = found || std::strcmp(*e, "LESH_ARRAY_TEST=now") == 0;
	EXPECT_TRUE(found);
}

TEST(ShellStateArray, ASavedValueRoundTripsAnArray) {
	shell_state state;
	const std::string_view ab[] = {"a", "b c"};
	ASSERT_TRUE(state.set_array("f", ab));
	shell_state::saved_value saved = state.save_value("f");
	ASSERT_TRUE(state.set("f", "temporary"));
	state.restore_value(std::move(saved));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b c"}));

	shell_state::saved_value none = state.save_value("nothing");
	ASSERT_TRUE(state.set("nothing", "x"));
	state.restore_value(std::move(none));
	std::string_view value;
	EXPECT_FALSE(state.lookup("nothing", value));
}

TEST(ShellStateArray, TooManyElementsIsRefusedAndChangesNothing) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	// A span that claims more than the cap; no element is read before the
	// count is checked, so the pointer is never dereferenced.
	const std::string_view* const many = ab;
	const std::span<const std::string_view> huge{many, shell_state::kMaxArrayElements + 1};
	EXPECT_FALSE(state.set_array("f", huge));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
	EXPECT_FALSE(state.set_array("g", huge));
	EXPECT_FALSE(state.is_array("g"));
}

TEST(ShellStateArray, TheAbiReadsAnArrayJoinedAndWritesAScalar) {
	shell_state state;
	const std::string_view in[] = {"a", "b c", ""};
	ASSERT_TRUE(state.set_array("f", in));
	char out[16];
	size_t length = 0;
	ASSERT_EQ(lesh_var_get(abi_handle(state), "f", 1, out, sizeof out, &length), LESH_OK);
	EXPECT_EQ(std::string_view(out, length), "a b c ");
	EXPECT_EQ(lesh_var_get(abi_handle(state), "f", 1, out, 2, &length), LESH_ERR_TOOSMALL);
	EXPECT_EQ(length, 6u);

	const char* names[] = {"f"};
	const size_t name_lens[] = {1};
	const char* values[] = {"scalar"};
	const size_t value_lens[] = {6};
	int32_t status = -1;
	ASSERT_EQ(lesh_var_set(abi_handle(state), names, name_lens, values, value_lens, 1, nullptr,
	                       &status),
	          0);
	EXPECT_FALSE(state.is_array("f"));
}

// --- the executor -------------------------------------------------------------

namespace {

class ExecutorArray : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const tree t = parse(pool, src);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}
	std::string capture(std::string_view src, std::string_view fd = "1") {
		const std::string path = scratch.file("array_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } ";
		wrapped.append(fd);
		wrapped += "> ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		std::remove(path.c_str());
		return text.str();
	}
};

} // namespace

TEST_F(ExecutorArray, AssignmentsApplyInTheOrderTheyAreWritten) {
	EXPECT_EQ(run("a=1 f=($a 2) b=$f"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"1", "2"}));
	std::string_view b;
	ASSERT_TRUE(state.lookup("b", b));
	EXPECT_EQ(b, "1 2");
}

TEST_F(ExecutorArray, AListIsExpandedLikeArguments) {
	ASSERT_TRUE(state.set("x", "p q"));
	EXPECT_EQ(run("f=($x \"$x\" '' 'lit*')"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"p q", "p q", "", "lit*"}))
		<< "the lesh preset: an unquoted scalar is one element (#336)";
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336)
	EXPECT_EQ(run("f=($x \"$x\" '' 'lit*')"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"p", "q", "p q", "", "lit*"}));
}

TEST_F(ExecutorArray, TheStatusIsTheLastCommandSubstitutions) {
	EXPECT_EQ(run("f=($(exit 3))"), 3);
	EXPECT_EQ(run("f=(a)"), 0);
}

TEST_F(ExecutorArray, ATraceSpellsTheListAsZshDoes) {
	// zsh ends a line of assignments alone with a space.
	EXPECT_EQ(capture("PS4='+ '; set -x; f=(a b); f+=c; set +x", "2"),
	          "+ f=( a b ) \n+ f+=c \n+ set +x\n");
}

TEST_F(ExecutorArray, AnArrayAssignmentCannotPrefixACommand) {
	const lesh::testing::interactive_disposition_guard signals;
	state.set_interactive(true);  // report and carry on
	// Status 1: under errorabort a refused write is zsh's error abort (#394).
	EXPECT_EQ(run("f=(a b) true 2>/dev/null"), 1);
	EXPECT_FALSE(state.is_array("f"));
	EXPECT_EQ(run("f+=x true 2>/dev/null"), 0) << "a scalar can (#467)";
}

TEST_F(ExecutorArray, AScalarPrefixPutsAnArrayBack) {
	ASSERT_EQ(run("f=(a b)"), 0);
	EXPECT_EQ(capture("f=x command eval 'echo $f'; g() { echo $f; }; f=y g; echo $f"), "x\ny\na b\n");
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
}

TEST_F(ExecutorArray, AppendingAValueToAScalarConcatenates) {
	EXPECT_EQ(capture("s=x; s+=y; s+=$s; echo $s; u+=q; echo $u"), "xyxy\nq\n");
}

TEST_F(ExecutorArray, AReadonlyArrayRefusesTheWriteAndTheShellGoesOn) {
	const lesh::testing::interactive_disposition_guard signals;
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#329, D11)
	state.set_interactive(true);
	ASSERT_EQ(run("f=(a); readonly f"), 0);
	EXPECT_EQ(run("f+=(b) 2>/dev/null"), 2);
	EXPECT_EQ(run("f+=b 2>/dev/null"), 2);
	EXPECT_EQ(elements_of(state, "f"), (strings{"a"}));
}

TEST_F(ExecutorArray, TheListingsSayAnArrayInAFormTheShellReadsBack) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#329, D11)
	ASSERT_EQ(run("f=(a 'b c' ''); readonly f"), 0);
	EXPECT_EQ(capture("set | grep '^f='"), "f=('a' 'b c' '')\n");
	EXPECT_EQ(capture("readonly -p | grep -A1 '^f='"), "f=('a' 'b c' '')\nreadonly f\n");
	EXPECT_EQ(capture("export f; export -p | grep -c ' f'"), "0\n");
}

TEST_F(ExecutorArray, AnEmptyListIsNotAFunctionDefinition) {
	EXPECT_EQ(run("f=()"), 0);
	EXPECT_TRUE(state.is_array("f"));
	EXPECT_EQ(state.array_length("f"), 0u);
	EXPECT_FALSE(state.has_function("f="));
}

// --- the parser ---------------------------------------------------------------

namespace {

class ParserArray : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	node_index first_command(const tree& t) const { return t.child_of(t[t.root()], 0); }
};

} // namespace

TEST_F(ParserArray, AListHeadIsOneNodeHoldingItsWords) {
	const tree t = parse(pool, "f=(a 'b c' $x)");
	ASSERT_FALSE(t.has_errors());
	const node& cmd = t[first_command(t)];
	ASSERT_EQ(cmd.children_count, 1u);
	const node& list = t[t.child_of(cmd, 0)];
	EXPECT_EQ(list.kind, node_kind::extended_assignment);
	EXPECT_EQ(list.aux & extended_list, uint32_t{extended_list});
	EXPECT_EQ(list.aux & extended_append, 0u);
	EXPECT_EQ(list.children_count, 3u);
}

TEST_F(ParserArray, AppendFormsCarryTheirFlag) {
	const tree t = parse(pool, "f+=(a) g+=b");
	ASSERT_FALSE(t.has_errors());
	const node& cmd = t[first_command(t)];
	ASSERT_EQ(cmd.children_count, 2u);
	EXPECT_EQ(t[t.child_of(cmd, 0)].aux, uint32_t{extended_append | extended_list});
	const node& value = t[t.child_of(cmd, 1)];
	EXPECT_EQ(value.kind, node_kind::extended_assignment);
	EXPECT_EQ(value.aux, uint32_t{extended_append});
}

TEST_F(ParserArray, ABlankBeforeTheParenIsNotAList) {
	EXPECT_TRUE(parse(pool, "f= (a)").has_errors());
}

TEST_F(ParserArray, AnEmptyListIsNotAFunction) {
	const tree t = parse(pool, "f=()");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(t[t.child_of(t[first_command(t)], 0)].kind, node_kind::extended_assignment);
}

TEST_F(ParserArray, AListSpansLinesAndSkipsComments) {
	const tree t = parse(pool, "f=(a\nb # c\nd)");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(t[t.child_of(t[first_command(t)], 0)].children_count, 3u);
}

TEST_F(ParserArray, AnOperatorInsideAListIsASyntaxError) {
	EXPECT_TRUE(parse(pool, "f=(a;b)").has_errors());
	EXPECT_TRUE(parse(pool, "f=(a|b)").has_errors());
}

TEST_F(ParserArray, AnUnclosedListIsIncompleteForTheEditor) {
	const tree t = parse(pool, "f=(a b");
	EXPECT_TRUE(t.has_errors());
	EXPECT_TRUE(t.incomplete());
}

TEST_F(ParserArray, AfterTheCommandNameItIsAnArgument) {
	const tree t = parse(pool, "echo f+=x");
	ASSERT_FALSE(t.has_errors());
	const node& cmd = t[first_command(t)];
	EXPECT_EQ(t[t.child_of(cmd, 1)].kind, node_kind::word);
}

// --- the expander -------------------------------------------------------------

namespace {

class ExpanderArray : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;

	bool unset_is_error = false;
	bool fatal = false;  // the last expand's expander::fatal_error()

	// `zsh` false is what lesh's scripts did before #329, and what spec_zsh
	// still runs lesh as: the lesh preset with shwordsplit and globsubst on.
	strings expand(std::string_view src, bool zsh) {
		uint64_t flags = zsh_opt::preset_flags(emulation::lesh);
		if (!zsh)
			flags |= zsh_opt::flag(zsh_opt::opt::shwordsplit) | zsh_opt::flag(zsh_opt::opt::globsubst);
		return expand(src, zsh_opt::option_flags{flags});
	}
	strings expand(std::string_view src, zsh_opt::option_flags options) {
		const tree t = parse(pool, src);
		const node_index cmd = t.child_of(t[t.root()], 0);
		expander ex{pool, state, nullptr, true, &state, &state, unset_is_error, options};
		lesh::tl::arena_array<std::string_view> fields{pool, 8};
		for (uint32_t i = 0; i < t[cmd].children_count; ++i)
			std::ignore = ex.expand_word(t, t.child_of(t[cmd], i), fields);
		fatal = ex.fatal_error();
		strings out;
		for (const auto& f : fields)
			out.emplace_back(f);
		return out;
	}
	void set(std::string_view name, std::initializer_list<std::string_view> in) {
		ASSERT_TRUE(state.set_array(name, std::span<const std::string_view>{in.begin(), in.size()}));
	}
};

} // namespace

TEST_F(ExpanderArray, OffSplitsEachElementLikeDollarAt) {
	set("f", {"a b", "", "c"});
	EXPECT_EQ(expand("echo $f", false), (strings{"echo", "a", "b", "c"}));
	EXPECT_EQ(expand("echo x${f}y", false), (strings{"echo", "xa", "b", "cy"}));
}

TEST_F(ExpanderArray, OnKeepsEachElementWholeAndDropsEmpties) {
	set("f", {"a b", "", "c*"});
	EXPECT_EQ(expand("echo $f", true), (strings{"echo", "a b", "c*"}));
	EXPECT_EQ(expand("echo x${f}y", true), (strings{"echo", "xa b", "c*y"}));
}

TEST_F(ExpanderArray, QuotedIsOneFieldJoinedOnIfs) {
	set("f", {"a", "", "b"});
	EXPECT_EQ(expand("echo \"$f\"", false), (strings{"echo", "a  b"}));
	EXPECT_EQ(expand("echo \"$f\"", true), (strings{"echo", "a  b"}));
}

TEST_F(ExpanderArray, LengthIsTheElementCount) {
	set("f", {"aaa", "", "b"});
	EXPECT_EQ(expand("echo ${#f}", false), (strings{"echo", "3"}));
}

TEST_F(ExpanderArray, AnEmptyArrayIsNoFieldUnquotedAndOneQuoted) {
	set("f", {});
	EXPECT_EQ(expand("echo $f \"$f\"", true), (strings{"echo", ""}));
	EXPECT_EQ(expand("echo $f \"$f\"", false), (strings{"echo", ""}));
}

// Unquoted, an Array is absent only with no element; quoted, when its elements
// join to nothing. zsh's answers.
TEST_F(ExpanderArray, TheColonTestIsAbsentWhenTheJoinIsEmpty) {
	set("e", {""});
	set("two", {"", ""});
	EXPECT_EQ(expand("echo ${e:-x} ${e:+y}", false), (strings{"echo", "y"}));
	EXPECT_EQ(expand("echo \"${e:-x}\" \"${two:-x}\"", false), (strings{"echo", "x", " "}));
}

TEST_F(ExpanderArray, AnElementIndexIsOneBasedAndOutsideIsUnset) {
	set("f", {"a", "b", "c"});
	EXPECT_EQ(expand("echo $f[1] $f[-1] ${f[2]} x$f[0]x ${f[9]-d}", false),
	          (strings{"echo", "a", "c", "b", "xx", "d"}));
}

TEST_F(ExpanderArray, ARangeClampsAndRunsForwardOnly) {
	set("f", {"a", "b", "c", "d", "e"});
	EXPECT_EQ(expand("echo $f[2,3] $f[0,1] $f[4,99] x$f[4,2]x", false),
	          (strings{"echo", "b", "c", "a", "d", "e", "xx"}));
	EXPECT_EQ(expand("echo ${#f[2,4]} \"${f[2,3]}\"", false), (strings{"echo", "3", "b c"}));
}

TEST_F(ExpanderArray, AScalarSelectsCharactersAndStaysSet) {
	ASSERT_TRUE(state.set("s", "h\xc3\xa9llo"));
	EXPECT_EQ(expand("echo ${s[2]} ${s[2,4]} ${s[-1]} ${s[9]-unset}x", false),
	          (strings{"echo", "\xc3\xa9", "\xc3\xa9ll", "o", "x"}));
}

TEST_F(ExpanderArray, SubscriptsChainLeftToRight) {
	set("f", {"abcd", "wxyz"});
	ASSERT_TRUE(state.set("i", "2"));
	EXPECT_EQ(expand("echo ${f[i][2,3]} ${f[1,2][2]} ${f[-1][-1]}", false),
	          (strings{"echo", "xy", "wxyz", "z"}));
}

// ksharrays and posixidentifiers (#329, D6): no unbraced subscript or count
// binds, not even to an Array - ADR-0014's Array-only fallback is gone - and
// `$f` is the first element (#345).
TEST_F(ExpanderArray, UnderKshArraysNoUnbracedSubscriptBinds) {
	ASSERT_TRUE(state.set("s", "xyz"));
	set("f", {"a", "b"});
	EXPECT_EQ(expand("echo $s[1] $#s $nosuch[1] $f[2] $#f",
	                 zsh_opt::option_flags{zsh_opt::preset_flags(emulation::sh)}),
	          (strings{"echo", "xyz[1]", "0s", "[1]", "a[2]", "0f"}));
}

TEST_F(ExpanderArray, WithTheOptionAnUnbracedSubscriptBindsToAnything) {
	ASSERT_TRUE(state.set("s", "xyz"));
	EXPECT_EQ(expand("echo $s[1] $#s x$nosuch[1]x $#nosuch", true),
	          (strings{"echo", "x", "3", "xx", "0"}));
}

// ksharrays in full (#345): subscripts count from 0, a negative one from the
// end, and a name without one is its first element.
TEST_F(ExpanderArray, UnderKshArraysSubscriptsCountFromZero) {
	set("f", {"x", "yy", "z"});
	ASSERT_TRUE(state.set("s", "abc"));
	const zsh_opt::option_flags ksh{zsh_opt::flag(zsh_opt::opt::ksharrays)};
	EXPECT_EQ(expand("echo ${f[0]} ${f[2]} x${f[3]}x ${f[-1]} ${f[0,1]} ${s[0]}", ksh),
	          (strings{"echo", "x", "z", "xx", "z", "x", "yy", "a"}));
	EXPECT_EQ(expand("echo $f ${f} ${#f} ${#f[1]} ${#f[@]} ${f[@]}", ksh),
	          (strings{"echo", "x", "x", "1", "2", "3", "x", "yy", "z"}));
	EXPECT_EQ(expand("echo ${f[1]} $f", zsh_opt::option_flags{0}),
	          (strings{"echo", "x", "x", "yy", "z"}));
}

TEST(ShellStateArray, UnderKshArraysAScalarWriteIsElementZero) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	state.mutable_opts().set(zsh_opt::opt::ksharrays, true);
	ASSERT_TRUE(state.set("f", "c"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"c", "b"}));
	bool is_set = false;
	EXPECT_EQ(state.read_number("f", is_set), 0);  // "c" is no number
	ASSERT_TRUE(state.set("f", int64_t{7}));
	EXPECT_EQ(state.read_number("f", is_set), 7);
	EXPECT_TRUE(is_set);
}

static_assert(zsh_opt::subscript_index(0, true) == 1);
static_assert(zsh_opt::subscript_index(-1, true) == -1);
static_assert(zsh_opt::subscript_index(INT64_MAX, true) == zsh_opt::kHighestIndex);
static_assert(zsh_opt::subscript_index(0, false) == 0);

TEST_F(ExpanderArray, OnlyOneUnbracedSubscriptBinds) {
	set("f", {"abcd"});
	EXPECT_EQ(expand("echo $f[1][2]", false), (strings{"echo", "abcd[2]"}));
}

TEST_F(ExpanderArray, WithTheOptionAnElementIsOneField) {
	set("f", {"a b", "", "c*"});
	EXPECT_EQ(expand("echo $f[1] $f[2] $f[3]", true), (strings{"echo", "a b", "c*"}));
	EXPECT_EQ(expand("echo $f[1] $f[2]", false), (strings{"echo", "a", "b"}));
}

TEST_F(ExpanderArray, AtAsksForFieldsInsideQuotes) {
	set("f", {"a", "", "c"});
	EXPECT_EQ(expand("echo \"$f[@]\" \"${f[*]}\"", false), (strings{"echo", "a", "", "c", "a  c"}));
	EXPECT_EQ(expand("echo x\"${f[@][1,2]}\"y", false), (strings{"echo", "xa", "y"}));
}

TEST_F(ExpanderArray, SetUNamesTheSelectionAsWritten) {
	set("f", {"a"});
	unset_is_error = true;
	testing::internal::CaptureStderr();
	(void)expand("echo $f[5]", false);
	const std::string err = testing::internal::GetCapturedStderr();
	EXPECT_TRUE(fatal);
	EXPECT_NE(err.find("f[5]: parameter not set"), std::string::npos) << err;
}

TEST_F(ExpanderArray, ASubscriptThatRewritesTheArrayIsReadAfterIt) {
	// The view discipline of D2, which only ASan can fail: the subscript makes
	// `f` a scalar and frees its slot, and the name is read after - so what is
	// selected is the scalar's character, not a dangling element.
	set("f", {"a", "b", "c"});
	EXPECT_EQ(expand("echo ${f[$((f=7))]}x", false), (strings{"echo", "x"}));
	EXPECT_FALSE(state.is_array("f"));
	set("g", {"a", "b", "c"});
	set("h", {"p", "q"});
	EXPECT_EQ(expand("echo ${g[$((h=2))]}", false), (strings{"echo", "b"}));
}

// zsh's: a pattern operator on a whole Array applies to each element, and
// inside double quotes without `[@]` to the joined value.
TEST_F(ExpanderArray, AWholeArrayPatternOperatorAppliesToEachElement) {
	set("f", {"abc", "axy", "b"});
	EXPECT_EQ(expand("echo ${f#a} ${f%y} ${f/a/Z} ${f//[bx]/_}", true),
	          (strings{"echo", "bc", "xy", "b", "abc", "ax", "b", "Zbc", "Zxy", "b", "a_c", "a_y",
	                   "_"}));
	EXPECT_EQ(expand("echo \"${f#a}\" \"${f[@]#a}\"", true),
	          (strings{"echo", "bc axy b", "bc", "xy", "b"}));
	EXPECT_FALSE(fatal);
	EXPECT_EQ(expand("echo ${f[1]#a}", false), (strings{"echo", "bc"}));
}

TEST_F(ExpanderArray, ModifiersApplyToEachElement) {
	// zsh's (#372): each element, and joined first inside double quotes.
	set("f", {"a/b", "c/d", "e"});
	EXPECT_EQ(expand("echo ${f:t} ${f:h}", true), (strings{"echo", "b", "d", "e", "a", "c", "."}));
	EXPECT_EQ(expand("echo \"${f:t}\" \"${f[@]:u}\"", true),
	          (strings{"echo", "d e", "A/B", "C/D", "E"}));
	EXPECT_EQ(expand("echo $f:t ${f[2]:h} ${f:e}x", true), (strings{"echo", "b", "d", "e", "c", "x"}));
}

TEST_F(ExpanderArray, ANestedArrayKeepsItsElements) {
	// zsh's (#372): unquoted, the inner Array is an Array, even of one element;
	// inside double quotes it is joined unless `[@]` keeps it apart.
	set("f", {"ab", "cd", "ef"});
	EXPECT_EQ(expand("echo ${#${f}} ${${f}[2]} ${${f}#?}", true),
	          (strings{"echo", "3", "cd", "b", "d", "f"}));
	EXPECT_EQ(expand("echo \"${${f}[2,4]}\" \"${#${f[@]}}\"", true), (strings{"echo", "b c", "3"}));
	set("g", {"abc"});
	EXPECT_EQ(expand("echo ${#${g}} ${${g}[2]}x", true), (strings{"echo", "1", "x"}));
}

// Slices (#348): the offset counts from 0 with or without ksharrays, a negative
// one from the end and clamped, a negative length from the end.
TEST_F(ExpanderArray, ASliceTakesElementsFromAZeroBasedOffset) {
	set("f", {"a", "b", "c", "d", "e"});
	EXPECT_EQ(expand("echo \"${f[@]:1:2}\" ${f[@]: -2} ${f:3} ${f[@]:1:-3} x${f[@]:9}x", true),
	          (strings{"echo", "b", "c", "d", "e", "d", "e", "b", "xx"}));
	EXPECT_EQ(expand("echo \"${f[*]:1:2}\" \"${f:0:2}\" ${f[@]: -9:1} ${f[2,4]:1}", true),
	          (strings{"echo", "b c", "a b", "a", "c", "d"}));
	const zsh_opt::option_flags ksh{zsh_opt::preset_flags(emulation::bash)};
	EXPECT_EQ(expand("echo \"${f[@]:1:2}\" ${f:1}x", ksh), (strings{"echo", "b", "c", "x"}));
	testing::internal::CaptureStderr();
	(void)expand("echo ${f[@]:3:-3}", true);
	EXPECT_NE(testing::internal::GetCapturedStderr().find("2 < 3"), std::string::npos);
	EXPECT_TRUE(fatal);
}

TEST_F(ExpanderArray, TheIndicesAreListedUnderKshArrays) {
	set("f", {"x", "y", "z"});
	ASSERT_TRUE(state.set("s", "v"));
	const zsh_opt::option_flags bash{zsh_opt::preset_flags(emulation::bash)};
	EXPECT_EQ(expand("echo \"${!f[@]}\" \"${!f[*]}\" ${!s[@]} ${!u[@]}", bash),
	          (strings{"echo", "0", "1", "2", "0 1 2", "0"}));
	testing::internal::CaptureStderr();
	(void)expand("echo ${!f[@]}", true);
	(void)testing::internal::GetCapturedStderr();
	EXPECT_TRUE(fatal) << "zsh refuses it";
}

// zsh and bash both assign the element (#394): `${f[3]=x}` is `x`, and f
// has three elements after it.
TEST_F(ExpanderArray, AnAbsentDefaultAssignsThroughASubscript) {
	set("f", {"a"});
	EXPECT_EQ(expand("echo ${f[3]=x}", false), (strings{"echo", "x"}));
	EXPECT_FALSE(fatal);
	EXPECT_EQ(state.array_length("f"), 3u);
}

// --- subscript_end -------------------------------------------------------------

TEST(LexerSubscript, FindsTheMatchingBracket) {
	EXPECT_EQ(subscript_end("f[1]", 1, false), 4u);
	EXPECT_EQ(subscript_end("f[a[1]]x", 1, false), 7u);
	EXPECT_EQ(subscript_end("f[1][2]", 1, false), 4u);
}

TEST(LexerSubscript, StepsOverQuotesAndExpansions) {
	EXPECT_EQ(subscript_end("f[$(echo ])]", 1, false), 12u);
	EXPECT_EQ(subscript_end("f[${x-]}]", 1, false), 9u);
	EXPECT_EQ(subscript_end("f[']']", 1, false), 6u);
	EXPECT_EQ(subscript_end("f[\\]]", 1, false), 5u);
}

TEST(LexerSubscript, AnUnclosedBracketIsNoSubscript) {
	EXPECT_EQ(subscript_end("f[1", 1, false), 1u);
	EXPECT_EQ(subscript_end("f[$(]", 1, false), 1u);
	EXPECT_EQ(subscript_end("f", 1, false), 1u);
	EXPECT_EQ(subscript_end("f1]", 1, false), 1u);
}

// --- brace expansion ------------------------------------------------------------

namespace {

class BraceExpansion : public ExpanderArray {};

} // namespace

TEST_F(BraceExpansion, AListMakesAWordPerAlternative) {
	EXPECT_EQ(expand("echo pre{a,b}post {x,y}{1,2}", false),
	          (strings{"echo", "preapost", "prebpost", "x1", "x2", "y1", "y2"}));
	EXPECT_EQ(expand("echo {{a,b},c} a{,b} {a,}", false),
	          (strings{"echo", "a", "b", "c", "a", "ab", "a", ""}));
}

TEST_F(BraceExpansion, RangesCountBothWaysWithStepsAndPadding) {
	EXPECT_EQ(expand("echo {1..3} {3..1} {1..7..3} {1..3..-1} {08..10} {c..a}", false),
	          (strings{"echo", "1", "2", "3", "3", "2", "1", "1", "4", "7", "3", "2", "1", "08",
	                   "09", "10", "c", "b", "a"}));
	EXPECT_EQ(expand("echo {-1..1}", false), (strings{"echo", "-1", "0", "1"}));
}

TEST_F(BraceExpansion, AnEndpointIsExpandedFirst) {
	ASSERT_TRUE(state.set("n", "2"));
	const std::string_view three[] = {"a", "b", "c"};
	ASSERT_TRUE(state.set_array("f", three));
	EXPECT_EQ(expand("echo {1..$n} {1..$#f}", false), (strings{"echo", "1", "2", "1", "2", "3"}));
}

TEST_F(BraceExpansion, WhatIsNotAGroupIsText) {
	EXPECT_EQ(expand("echo { } {} {a} {1..} {1..3..0} {+1..2} {1.5..2} {a..c..2} {1..a} {a,b",
	                 false),
	          (strings{"echo", "{", "}", "{}", "{a}", "{1..}", "{1..3..0}", "{+1..2}", "{1.5..2}",
	                   "{a..c..2}", "{1..a}", "{a,b"}));
}

TEST_F(BraceExpansion, QuotingAndValuesHideStructure) {
	ASSERT_TRUE(state.set("v", "a,b"));
	EXPECT_EQ(expand("echo \"{a,b}\" '{a,b}' \\{a,b} {$v,c} {a,\"b c\"}", false),
	          (strings{"echo", "{a,b}", "{a,b}", "{a,b}", "a,b", "c", "a", "b c"}));
}

TEST_F(BraceExpansion, TheWordCapStopsARunawayRange) {
	testing::internal::CaptureStderr();
	const strings got = expand("echo {1..2000000}", false);
	const std::string err = testing::internal::GetCapturedStderr();
	EXPECT_TRUE(fatal);
	EXPECT_NE(err.find("brace expansion"), std::string::npos) << err;
	EXPECT_LE(got.size(), 2u);
}

TEST_F(BraceExpansion, APatternAndARedirectionTargetAreNotExpanded) {
	const tree t = parse(pool, "case {a,b} in {a,b}) ;; esac");
	ASSERT_FALSE(t.has_errors());
}

// --- element writes (step 4) ----------------------------------------------------

TEST(ShellStateArray, SetElementReplacesFillsAndCreates) {
	shell_state state;
	ASSERT_TRUE(state.set_element("f", 3, "x"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"", "", "x"}));
	ASSERT_TRUE(state.set_element("f", 1, "longer"));
	ASSERT_TRUE(state.set_element("f", -1, "z"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"longer", "", "z"}));
}

TEST(ShellStateArray, AWriteAtZeroIsRefusedAndChangesNothing) {
	shell_state state;
	const std::string_view abc[] = {"a", "b", "c"};
	ASSERT_TRUE(state.set_array("f", abc));
	EXPECT_FALSE(state.set_element("f", 0, "z"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b", "c"}));
	EXPECT_FALSE(state.set_element("g", 0, "z"));
	EXPECT_FALSE(state.is_array("g")) << "a refused write created the name";
}

TEST(ShellStateArray, AWriteBeforeTheStartGoesInFrontAsInZshAndIsRefusedInSh) {
	shell_state state;
	const std::string_view ab[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", ab));
	EXPECT_TRUE(state.set_element("f", -3, "y"));
	EXPECT_TRUE(state.set_element("f", -9, "x"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"x", "y", "a", "b"}));
	EXPECT_TRUE(state.set_element("g", -1, "z"));
	EXPECT_EQ(elements_of(state, "g"), (strings{"z"}));
	state.install_emulation({emulation::sh, true});
	EXPECT_FALSE(state.set_element("f", -9, "z"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"x", "y", "a", "b"}));
}

TEST(ShellStateArray, AnElementWriteToAScalarWritesItsCharacters) {
	shell_state state;
	ASSERT_TRUE(state.set("s", "abc"));
	EXPECT_TRUE(state.set_element("s", 2, "X"));
	std::string_view value;
	ASSERT_TRUE(state.lookup("s", value));
	EXPECT_EQ(value, "aXc");
	EXPECT_TRUE(state.append_element("s", 1, "Y"));
	ASSERT_TRUE(state.lookup("s", value));
	EXPECT_EQ(value, "aYXc");
	const std::string_view z[] = {"Z"};
	EXPECT_TRUE(state.splice("s", 3, 1, z)) << "zsh's `x[3,1]=Z`";
	ASSERT_TRUE(state.lookup("s", value));
	EXPECT_EQ(value, "aYZYXc");
}

TEST(ShellStateArray, UnderBasharraysAnElementWriteMakesAScalarAnArray) {
	shell_state state;
	state.install_emulation({emulation::bash, true});
	ASSERT_TRUE(state.set("s", "abc"));
	EXPECT_TRUE(state.set_element("s", 2, "X"));
	EXPECT_EQ(elements_of(state, "s"), (strings{"abc", "X"}));
}

TEST(ShellStateArray, SpliceReplacesDeletesInsertsAndPads) {
	shell_state state;
	const std::string_view abcde[] = {"a", "b", "c", "d", "e"};
	const std::string_view x[] = {"X"};
	const std::string_view xyz[] = {"x", "y", "z"};
	ASSERT_TRUE(state.set_array("f", abcde));
	ASSERT_TRUE(state.splice("f", 2, 4, x));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "X", "e"}));
	ASSERT_TRUE(state.splice("f", 2, 2, {}));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "e"}));
	ASSERT_TRUE(state.splice("f", 2, 1, xyz));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "x", "y", "z", "e"}));
	ASSERT_TRUE(state.splice("f", 7, 8, x));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "x", "y", "z", "e", "", "X"}));
}

TEST(ShellStateArray, AValueReadFromTheSameArrayIsCopiedBeforeTheMove) {
	shell_state state;
	const std::string_view in[] = {"first", "second"};
	ASSERT_TRUE(state.set_array("f", in));
	parameter_value v;
	ASSERT_TRUE(state.lookup_value("f", v));
	const std::string_view second = v.elements[1];
	ASSERT_TRUE(state.set_element("f", 1, second));
	EXPECT_EQ(elements_of(state, "f"), (strings{"second", "second"}));
}

// #478: the block moves on some of these writes and not on others, and the
// value views it every time. Under ASan a value read after the move fails.
TEST(ShellStateArray, AValueReadFromTheSameArraySurvivesTheBlockMoving) {
	shell_state state;
	const std::string text(40, 'q');
	const std::string_view in[] = {text, "b"};
	ASSERT_TRUE(state.set_array("f", in));
	strings want{text, "b"};
	parameter_value v;
	for (int64_t n = 3; n <= 300; ++n) {
		ASSERT_TRUE(state.lookup_value("f", v));
		ASSERT_TRUE(state.set_element("f", n, v.elements[0]));
		want.push_back(text);
	}
	// Two of them, inserted in front of themselves.
	for (int i = 0; i < 100; ++i) {
		ASSERT_TRUE(state.lookup_value("f", v));
		const std::string_view both[] = {v.elements[1], v.elements[0]};
		ASSERT_TRUE(state.splice("f", 1, 0, both));
		want.insert(want.begin(), {want[1], want[0]});
	}
	EXPECT_EQ(elements_of(state, "f"), want);
	for (int i = 0; i < 6; ++i) {
		ASSERT_TRUE(state.lookup_value("f", v));
		ASSERT_TRUE(state.append_element("f", 2, v.elements[1]));
		want[1] += want[1];
	}
	EXPECT_EQ(elements_of(state, "f"), want);
}

TEST(ShellStateArray, ACopyPutBackKeepsGrowing) {
	shell_state state;
	for (int64_t n = 1; n <= 20; ++n)
		ASSERT_TRUE(state.set_element("f", n, "x"));
	auto saved = state.save_value("f");
	for (int64_t n = 21; n <= 90; ++n)
		ASSERT_TRUE(state.set_element("f", n, "y"));
	state.restore_value(std::move(saved));
	EXPECT_EQ(elements_of(state, "f"), strings(20, "x"));
	ASSERT_TRUE(state.set_element("f", 21, "z"));
	EXPECT_EQ(state.array_length("f"), 21u);
}

TEST(ShellStateArray, AppendElementAddsText) {
	shell_state state;
	const std::string_view abc[] = {"a", "b", "c"};
	ASSERT_TRUE(state.set_array("f", abc));
	ASSERT_TRUE(state.append_element("f", 2, "X"));
	ASSERT_TRUE(state.append_element("f", 4, "Y"));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "bX", "c", "Y"}));
}

TEST(ShellStateArray, ClearElementBlanksAndKeepsTheCount) {
	shell_state state;
	const std::string_view abc[] = {"a", "b", "c"};
	ASSERT_TRUE(state.set_array("f", abc));
	ASSERT_TRUE(state.clear_element("f", 2));
	ASSERT_TRUE(state.clear_element("f", 9));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "", "c"}));
	state.mark_readonly("f");
	EXPECT_FALSE(state.clear_element("f", 1));
}

TEST_F(ExecutorArray, ARangeToTheHighestSubscriptIsToTheEnd) {
	EXPECT_EQ(run("setopt ksharrays; f=(a b c); g=(\"${f[1,9223372036854775807]}\");"
	              " h=(\"${f[9223372036854775807,9223372036854775807]}\");"
	              " f[1,9223372036854775807]=(X)"),
	          0);
	EXPECT_EQ(elements_of(state, "g"), (strings{"b c"}));
	EXPECT_EQ(elements_of(state, "h"), (strings{""}));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "X"}));
	EXPECT_NE(run("f[9223372036854775807]=x"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "X"}));
}

// --- typeset -U (#479) --------------------------------------------------------

namespace {

std::vector<std::string_view> views_of(const strings& in) { return {in.begin(), in.end()}; }

strings names(int from, int to) {
	strings out;
	for (int i = from; i < to; ++i)
		out.push_back("name" + std::to_string(i));
	return out;
}

} // namespace

TEST(ShellStateUnique, AnAppendLooksAtEachElementOnce) {
	shell_state state;
	ASSERT_TRUE(state.set_array("f", {}));
	ASSERT_TRUE(state.change_attributes("f", shell_state::attr_unique, 0, 0));
	for (int i = 0; i < 2000; ++i) {
		const std::string value = "name" + std::to_string(i % 1500);
		const std::string_view one[] = {value};
		const uint64_t before = g_unique_steps;
		ASSERT_TRUE(state.append_array("f", one));
		ASSERT_LE(g_unique_steps - before, static_cast<uint64_t>(std::min(i, 1500))) << i;
	}
	EXPECT_EQ(elements_of(state, "f"), names(0, 1500));
	const uint64_t before = g_unique_steps;
	ASSERT_TRUE(state.set_element("f", 700, "new"));
	EXPECT_LE(g_unique_steps - before, 1500u);
}

TEST(ShellStateUnique, AListIsNotComparedAllWithAll) {
	shell_state state;
	const strings once = names(0, 10000);
	strings twice = once;
	twice.insert(twice.end(), once.begin(), once.end());
	std::string joined;
	for (const std::string& e : twice)
		joined += (joined.empty() ? "" : ":") + e;
	const auto in = views_of(twice);
	const uint64_t limit = 4 * in.size();
	ASSERT_TRUE(state.set_array("late", in));
	uint64_t before = g_unique_steps;
	ASSERT_TRUE(state.change_attributes("late", shell_state::attr_unique, 0, 0));
	EXPECT_LE(g_unique_steps - before, limit);
	EXPECT_EQ(elements_of(state, "late"), once);
	before = g_unique_steps;
	ASSERT_TRUE(state.set_array("late", in));
	EXPECT_LE(g_unique_steps - before, limit);
	EXPECT_EQ(elements_of(state, "late"), once);
	before = g_unique_steps;
	ASSERT_TRUE(state.append_array("late", in));
	EXPECT_LE(g_unique_steps - before, limit + once.size() * 4);
	EXPECT_EQ(elements_of(state, "late"), once);
	ASSERT_TRUE(state.set("PATH", "/a"));
	ASSERT_TRUE(state.change_attributes("PATH", shell_state::attr_unique, 0, 0));
	before = g_unique_steps;
	ASSERT_TRUE(state.set("PATH", joined));
	EXPECT_LE(g_unique_steps - before, limit);
	EXPECT_EQ(elements_of(state, "path"), once);
}

// Every kind of write to `path`, whose repeats some of them keep, against the
// rule itself: a write that dedups leaves the first of all equal elements.
TEST(ShellStateUnique, AnyRunOfWritesLeavesTheFirstOfEqualElements) {
	for (unsigned seed = 0; seed < 60; ++seed) {
		std::mt19937 random(seed);
		const auto below = [&random](size_t n) { return static_cast<size_t>(random() % n); };
		const size_t pool = seed % 3 == 0 ? 6 : 60;
		const auto some = [&](size_t most) {
			strings out(below(most + 1));
			for (std::string& e : out)
				e = below(12) == 0 ? "" : std::string(below(3) + 1, 'x') + std::to_string(below(pool));
			return out;
		};
		shell_state state;
		ASSERT_TRUE(state.set("PATH", "/a"));
		ASSERT_TRUE(state.change_attributes("path", shell_state::attr_unique, 0, 0));
		strings model{"/a"};
		const auto dedup = [&model] {
			strings kept;
			for (const std::string& e : model)
				if (std::find(kept.begin(), kept.end(), e) == kept.end())
					kept.push_back(e);
			model = kept;
		};
		for (int step = 0; step < 80; ++step) {
			const strings list = some(seed % 2 == 0 ? 4 : 40);
			const auto in = views_of(list);
			const size_t kind = below(8);
			if (kind == 0) {
				ASSERT_TRUE(state.set_array("path", in));
				model = list;
				dedup();
			} else if (kind <= 2) {
				ASSERT_TRUE(state.append_array("path", in));
				model.insert(model.end(), list.begin(), list.end());
				dedup();
			} else if (kind == 3) {
				// Past the end too: the gap is filled with empty elements.
				const size_t from = below(model.size() + 4);
				const size_t upto = from + below(4);
				ASSERT_TRUE(state.splice("path", static_cast<int64_t>(from + 1),
				                         static_cast<int64_t>(upto), in));
				if (from > model.size())
					model.resize(from);
				const auto at = model.begin() + static_cast<std::ptrdiff_t>(from);
				const auto end =
					model.begin() + static_cast<std::ptrdiff_t>(std::min(upto, model.size()));
				model.insert(model.erase(at, std::max(at, end)), list.begin(), list.end());
				dedup();
			} else if (kind == 4) {
				const size_t at = below(model.size() + 3);
				ASSERT_TRUE(state.set_element("path", static_cast<int64_t>(at + 1), "x1"));
				if (at >= model.size())
					model.resize(at + 1);
				model[at] = "x1";
				dedup();
			} else if (kind == 5) {
				const size_t at = below(model.size() + 1);
				ASSERT_TRUE(state.clear_element("path", static_cast<int64_t>(at + 1)));
				if (at < model.size())
					model[at].clear();
			} else if (kind == 6) {
				std::string joined = "x2";
				model = {"x2"};
				for (const std::string& e : list) {
					joined += ":" + e;
					model.push_back(e);
				}
				ASSERT_TRUE(state.set("PATH", joined));
			} else {
				auto saved = state.save_value("path");
				ASSERT_TRUE(state.set_array("path", in));
				state.restore_value(std::move(saved));
			}
			ASSERT_EQ(elements_of(state, "path"), model)
				<< "seed " << seed << " step " << step << " kind " << kind;
		}
	}
}

TEST_F(ParserArray, ASubscriptedHeadIsAnExtendedAssignment) {
	const tree t = parse(pool, "f[i+1]=x g[2]+=y h[1,2]=(a b)");
	ASSERT_FALSE(t.has_errors());
	const node& cmd = t[first_command(t)];
	ASSERT_EQ(cmd.children_count, 3u);
	EXPECT_EQ(t[t.child_of(cmd, 0)].aux, uint32_t{extended_subscript});
	EXPECT_EQ(t[t.child_of(cmd, 1)].aux, uint32_t{extended_subscript | extended_append});
	EXPECT_EQ(t[t.child_of(cmd, 2)].aux, uint32_t{extended_subscript | extended_list});
}

TEST_F(ParserArray, ASubscriptedWordAfterTheCommandNameIsAnArgument) {
	const tree t = parse(pool, "echo a[1]=x");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(t[t.child_of(t[first_command(t)], 1)].kind, node_kind::word);
}

TEST_F(ExecutorArray, ElementWritesEvaluateTheSubscript) {
	EXPECT_EQ(run("i=2; f=(a b c); f[i]=X; f[i+1]+=Y; f[1,1]=(p q)"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"p", "q", "X", "cY"}));
}

TEST_F(ExecutorArray, UnsetBlanksAnElement) {
	const lesh::testing::interactive_disposition_guard signals;
	ASSERT_EQ(run("f=(a b c); i=1; unset 'f[2]' \"f[$i]\" 'f[9]'"), 0);
	EXPECT_EQ(elements_of(state, "f"), (strings{"", "", "c"}));
	state.set_interactive(true);
	EXPECT_EQ(run("unset 'x[1]' 2>/dev/null"), 0) << "nothing there, as in zsh";
}

TEST_F(ExecutorArray, ARefusedElementWriteIsAnAssignmentError) {
	const lesh::testing::interactive_disposition_guard signals;
	state.set_interactive(true);
	ASSERT_EQ(run("f=(a b)"), 0);
	// zsh's error abort, status 1, under errorabort (#394); 2 without it.
	EXPECT_EQ(run("f[0]=z 2>/dev/null"), 1);
	EXPECT_EQ(run("s=x; s[1]+=(y) 2>/dev/null"), 1) << "a list into a scalar";
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("f[-9]=z 2>/dev/null"), 2);
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
}

TEST_F(ExecutorArray, AnElementWriteIsTraced) {
	EXPECT_EQ(capture("PS4='+ '; f=(a b); set -x; f[2]=x; f[3]=(y z); set +x", "2"),
	          "+ f[2]=x \n+ f[3]=( y z ) \n+ set +x\n");
}
