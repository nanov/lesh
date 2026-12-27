#include "runtime/expander.h"
#include "runtime/modifiers.h"

#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

// A fake shell state. The expander depends on a port rather than a concrete
// state type precisely so this is possible - #12 has not designed the real one
// yet, and this ticket did not have to wait for it.
class FakeParams final : public parameter_source {
public:
	std::map<std::string, std::string> vars;
	std::string home = "/home/tester";
	std::string separators = " \t\n";

	bool lookup(std::string_view name, std::string_view& value) const override {
		const auto it = vars.find(std::string(name));
		if (it == vars.end())
			return false;
		value = it->second;
		return true;
	}
	std::string_view home_directory() const override { return home; }

	// `~user`. A fake table, so a test can name a user that exists on no machine -
	// which is the only way to assert what a MISS does without depending on the
	// password database of whoever runs the suite.
	std::map<std::string, std::string> user_homes;
	bool home_directory_of(std::string_view user, std::string_view& out) const override {
		const auto it = user_homes.find(std::string(user));
		if (it == user_homes.end())
			return false;
		out = it->second;
		return true;
	}
	std::string_view ifs() const override { return separators; }

	// Special and positional parameters.
	std::vector<std::string> args;
	int status = 0;

	int last_status_value() const override { return status; }
	int process_id_value() const override { return 4242; }
	size_t positional_count() const override { return args.size(); }
	bool positional_at(size_t index, std::string_view& out) const override {
		if (index == 0 || index > args.size())
			return false;
		out = args[index - 1];
		return true;
	}
	std::string_view script_name_value() const override { return "lesh"; }

	std::string flags;
	std::string_view option_flags() const override { return flags; }
};

// Records ${x=default} assignments so tests can assert they happened.
class FakeAssigner final : public parameter_assigner {
public:
	std::map<std::string, std::string> assigned;
	bool assign_parameter(std::string_view name, std::string_view value) override {
		assigned[std::string(name)] = std::string(value);
		return true;
	}
};

// A runner that records what it was asked to execute, so tests can assert the
// expander asked rather than assuming.
//
// `answer` is what it reports back. The default is `ok`, which is every existing
// test; the other two are what the real runner says when the body will not parse
// or when there is no process to run it in, and the expander has to tell all
// three apart (#57).
class FakeRunner final : public command_runner {
public:
	std::vector<std::string> asked;
	std::string reply;
	substitution_result answer = substitution_result::ok;

	substitution_result run_and_capture(std::string_view code,
	                                    lesh::tl::arena_array<char>& out) override {
		asked.emplace_back(code);
		if (answer != substitution_result::ok)
			return answer;
		for (const char c : reply)
			out.push(c);
		return answer;
	}
};

// The mutable state arithmetic needs. Separate from FakeParams because
// arithmetic ASSIGNS, and the expander refuses to evaluate at all without it -
// which is completion's mode and a case these tests have to be able to pick.
class FakeVars final : public arithmetic_variables {
public:
	std::map<std::string, int64_t> values;
	bool refuse = false;

	int64_t get(std::string_view name) const override {
		const auto it = values.find(std::string(name));
		return it == values.end() ? 0 : it->second;
	}
	bool set(std::string_view name, int64_t value) override {
		if (refuse)
			return false;
		values[std::string(name)] = value;
		return true;
	}
	bool defined(std::string_view name) const override {
		return values.count(std::string(name)) != 0;
	}
};

class ExpanderTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	FakeParams params;
	// The option word every helper's expander takes: the lesh preset, as a
	// default-constructed shell_state is (ADR-0018). A test asserting POSIX's
	// splitting or globbing of an unquoted value installs sh (#336, #337).
	zsh_opt::option_flags options;
	void install_sh() { options = zsh_opt::option_flags{zsh_opt::preset_flags(emulation::sh)}; }

	// Expands the first word of a command and returns its fields.
	//
	// `fatal_out` reports expander::fatal_error(), which is a SEPARATE channel from
	// the returned status and the only one a defect inside a parameter default can
	// travel on: expand_value returns a value, so it has no status to
	// hand back to expand_text. It is also the channel the executor acts on.
	//
	// `vars` supplies the mutable state arithmetic needs; nullptr is completion's
	// mode, where arithmetic is not evaluated at all.
	std::vector<std::string> expand(std::string_view src, command_runner* runner = nullptr,
	                                expansion_status* status_out = nullptr,
	                                bool* fatal_out = nullptr,
	                                arithmetic_variables* vars = nullptr) {
		const tree t = parse(pool, src);
		const node_index cmd = t.child_of(t[t.root()], 0);
		expander ex{pool, params, runner, true, vars, nullptr, false, options};
		lesh::tl::arena_array<std::string_view> fields{pool, 8};

		expansion_status last = expansion_status::ok;
		for (uint32_t i = 0; i < t[cmd].children_count; ++i) {
			const node_index child = t.child_of(t[cmd], i);
			if (t[child].kind != node_kind::word)
				continue;
			const expansion_status s = ex.expand_word(t, child, fields);
			if (s != expansion_status::ok)
				last = s;
		}
		if (status_out != nullptr)
			*status_out = last;
		if (fatal_out != nullptr)
			*fatal_out = ex.fatal_error();

		std::vector<std::string> out;
		for (const auto& f : fields)
			out.emplace_back(f);
		return out;
	}

	// Expands the patterns of the first item of a `case` clause.
	//
	// Goes through the same expand_word() every other word takes, deliberately:
	// what makes a case pattern a pattern is the ROLE the parser recorded on the
	// node, so a helper that passed the property itself would assert nothing about
	// the mechanism under test.
	std::vector<std::string> patterns(std::string_view src) {
		const tree t = parse(pool, src);
		const node_index clause = t.child_of(t[t.root()], 0);
		const node& item = t[t.child_of(t[clause], 1)];
		expander ex{pool, params, nullptr, /*glob_enabled=*/true, nullptr, nullptr, false, options};
		lesh::tl::arena_array<std::string_view> fields{pool, 8};
		for (uint32_t i = 0; i < item.aux; ++i)
			std::ignore = ex.expand_word(t, t.child_of(item, i), fields);

		std::vector<std::string> out;
		for (const auto& f : fields)
			out.emplace_back(f);
		return out;
	}

	// Expands the SUBJECT of a `case` clause - the word it matches against.
	std::vector<std::string> subject(std::string_view src) {
		const tree t = parse(pool, src);
		const node_index clause = t.child_of(t[t.root()], 0);
		expander ex{pool, params, nullptr, /*glob_enabled=*/true, nullptr, nullptr, false, options};
		lesh::tl::arena_array<std::string_view> fields{pool, 4};
		std::ignore = ex.expand_word(t, t.child_of(t[clause], 0), fields);

		std::vector<std::string> out;
		for (const auto& f : fields)
			out.emplace_back(f);
		return out;
	}

	// Expands text into a single VALUE in one of the three value contexts. The
	// three differ in their quoting rules, which is the whole reason
	// value_context exists (#42).
	std::string value(std::string_view text, value_context context) {
		expander ex{pool, params, nullptr, true, nullptr, nullptr, false, options};
		return std::string(ex.expand_value(text, context));
	}
};

} // namespace

TEST_F(ExpanderTest, LiteralWordsExpandToThemselves) {
	EXPECT_EQ(expand("echo hello world"),
	          (std::vector<std::string>{"echo", "hello", "world"}));
}

TEST_F(ExpanderTest, LiteralWordsAreZeroCopyViewsIntoTheSource) {
	// The point of the lexer's flag_literal: most words need no work at all, and
	// paying an allocation and a copy for them would defeat the whole constraint.
	const std::string src = "echo hello";
	const tree t = parse(pool, src);
	const node_index cmd = t.child_of(t[t.root()], 0);
	expander ex{pool, params};
	lesh::tl::arena_array<std::string_view> fields{pool, 4};
	ex.expand_word(t, t.child_of(t[cmd], 1), fields);

	ASSERT_EQ(fields.size(), 1u);
	const char* source_begin = t.source().data();
	EXPECT_GE(fields[0].data(), source_begin);
	EXPECT_LT(fields[0].data(), source_begin + t.source().size())
		<< "a literal field should point into the original source, not a copy";
}

// A word that is one variable takes expand_bare_variable (#326), and must give
// exactly the fields the general path gives: split, globbed, dropped when empty
// and unquoted, one empty field when quoted - and the general path's answer
// whenever the value holds a byte one of those steps acts on.
TEST_F(ExpanderTest, BareVariableWordsMatchTheGeneralPath) {
	install_sh();  // POSIX's answer (#336, #337)
	params.vars["one"] = "abc";
	params.vars["two"] = "a b";
	params.vars["empty"] = "";
	params.vars["star"] = "x*";
	using v = std::vector<std::string>;
	EXPECT_EQ(expand("e $one ${one} \"$one\" \"${one}\""), (v{"e", "abc", "abc", "abc", "abc"}));
	EXPECT_EQ(expand("e $two"), (v{"e", "a", "b"}));
	EXPECT_EQ(expand("e \"$two\""), (v{"e", "a b"}));
	EXPECT_EQ(expand("e $empty $unset"), (v{"e"}));
	EXPECT_EQ(expand("e \"$empty\" \"${unset}\""), (v{"e", "", ""}));
	EXPECT_EQ(expand("e \"$star\""), (v{"e", "x*"}));
	params.separators = "b";
	EXPECT_EQ(expand("e $one"), (v{"e", "a", "c"}));
	EXPECT_EQ(subject("case $two in *) ;; esac"), (v{"a b"}));
	EXPECT_EQ(subject("case $unset in *) ;; esac"), (v{""}));
}

// The lesh preset (#336): without shwordsplit an unquoted value is one field
// and an empty one none, on the bare-variable path and the general one alike,
// for an operator's result and each positional parameter too.
TEST_F(ExpanderTest, WithoutShwordsplitAnUnquotedValueIsOneField) {
	params.vars["two"] = "a b";
	params.vars["empty"] = "";
	using v = std::vector<std::string>;
	EXPECT_EQ(expand("e $two ${two} x$two ${two#a}"), (v{"e", "a b", "a b", "xa b", " b"}));
	EXPECT_EQ(expand("e $empty $unset ${empty#x} x$empty"), (v{"e", "x"}));
	EXPECT_EQ(expand("e ${unset:-a b} ${two:+c  d}"), (v{"e", "a b", "c  d"}));
	params.args = {"a b", "", "c"};
	EXPECT_EQ(expand("e $@ $* p$@q"), (v{"e", "a b", "c", "a b", "c", "pa b", "cq"}));
}

// The lesh preset (#337): without globsubst a value is data to a pattern -
// a case pattern escapes it, and a trim or replacement matches it literally.
TEST_F(ExpanderTest, WithoutGlobsubstAValueIsNotAPattern) {
	params.vars["star"] = "x*";
	params.vars["s"] = "a*b";
	params.vars["p"] = "*";
	using v = std::vector<std::string>;
	EXPECT_EQ(patterns("case a in $star) ;; esac"), (v{"x\\*"}));
	EXPECT_EQ(patterns("case a in x*$p) ;; esac"), (v{"x*\\*"}));
	EXPECT_EQ(expand("e ${s##$p} ${s/$p/X} ${s##*}"), (v{"e", "a*b", "aXb"}));
	install_sh();
	EXPECT_EQ(patterns("case a in $star) ;; esac"), (v{"x*"}));
	EXPECT_EQ(expand("e ${s##$p} ${s/$p/X}"), (v{"e", "X"}));
}

// terminate_fields is build_argv's mode: every field is a NUL-terminated copy
// the expander owns, so the argv can be the fields themselves (#326).
TEST_F(ExpanderTest, TerminatedFieldsAreCStrings) {
	params.vars["x"] = "val";
	params.vars["y"] = "p q";
	const std::string src = "echo lit $x \"$y\" a$x {m,} \"\"";
	const tree t = parse(pool, src);
	const node_index cmd = t.child_of(t[t.root()], 0);
	expander ex{pool, params};
	ex.terminate_fields();
	lesh::tl::arena_array<std::string_view> fields{pool, 8};
	for (uint32_t i = 0; i < t[cmd].children_count; ++i)
		std::ignore = ex.expand_word(t, t.child_of(t[cmd], i), fields);
	ASSERT_EQ(fields.size(), 8u);
	const char* source_begin = t.source().data();
	for (const auto& f : fields) {
		EXPECT_EQ(f.data()[f.size()], '\0') << f;
		EXPECT_FALSE(f.data() >= source_begin && f.data() < source_begin + src.size())
			<< f << " is a view into the source";
	}
}

TEST_F(ExpanderTest, ParameterExpansionSubstitutesTheValue) {
	params.vars["NAME"] = "world";
	EXPECT_EQ(expand("echo $NAME"), (std::vector<std::string>{"echo", "world"}));
	EXPECT_EQ(expand("echo ${NAME}"), (std::vector<std::string>{"echo", "world"}));
}

TEST_F(ExpanderTest, ParameterWithPrefixAndSuffix) {
	// The defect that started this whole effort: `echo a$HOME-b` printed just "a".
	params.vars["X"] = "MID";
	EXPECT_EQ(expand("echo a${X}b"), (std::vector<std::string>{"echo", "aMIDb"}));
	EXPECT_EQ(expand("echo a$X-b"), (std::vector<std::string>{"echo", "aMID-b"}));
	EXPECT_EQ(expand("echo $X/sub"), (std::vector<std::string>{"echo", "MID/sub"}));
}

TEST_F(ExpanderTest, TwoParametersInOneWordConcatenate) {
	// The other half of that defect: the second expansion used to overwrite the
	// first rather than append to it.
	params.vars["A"] = "one";
	params.vars["B"] = "two";
	EXPECT_EQ(expand("echo $A$B"), (std::vector<std::string>{"echo", "onetwo"}));
	EXPECT_EQ(expand("echo ${A}x${B}"), (std::vector<std::string>{"echo", "onextwo"}));
}

TEST_F(ExpanderTest, UnsetParameterExpandsToNothingAtAll) {
	// POSIX: an unquoted unset parameter produces ZERO fields, not one empty one.
	// `echo $nope` passes no argument.
	EXPECT_EQ(expand("echo $nope"), (std::vector<std::string>{"echo"}));
}

TEST_F(ExpanderTest, QuotedUnsetParameterStillProducesAnEmptyField) {
	// ...but quoted, it produces one empty field. This is the distinction that
	// makes `[ -z "$x" ]` work and `[ -z $x ]` a syntax error.
	EXPECT_EQ(expand("echo \"$nope\""), (std::vector<std::string>{"echo", ""}));
}

TEST_F(ExpanderTest, UnquotedExpansionIsFieldSplit) {
	install_sh();  // POSIX's answer (#336, #337)
	params.vars["LIST"] = "a b c";
	EXPECT_EQ(expand("echo $LIST"), (std::vector<std::string>{"echo", "a", "b", "c"}));
}

TEST_F(ExpanderTest, QuotedExpansionIsNotFieldSplit) {
	params.vars["LIST"] = "a b c";
	EXPECT_EQ(expand("echo \"$LIST\""), (std::vector<std::string>{"echo", "a b c"}));
}

TEST_F(ExpanderTest, LiteralBlanksAreNeverSplitByExpansion) {
	// Only the RESULT of an expansion is split. Literal text is already words.
	params.vars["X"] = "v";
	EXPECT_EQ(expand("echo a$X"), (std::vector<std::string>{"echo", "av"}));
}

TEST_F(ExpanderTest, FieldSplittingHonoursIfs) {
	install_sh();  // POSIX's answer (#336, #337)
	params.separators = ":";
	params.vars["P"] = "a:b:c";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "a", "b", "c"}));
}

// POSIX 2.6.5 gives a separator a shape - IFS white space, then at most one
// non-white-space IFS character, then more IFS white space - and the consequence
// is EMPTY fields, which the previous "drop every IFS byte" loop could not
// produce at all. Ten of fsplit-p.tst's twelve failures were this one rule (#42).
TEST_F(ExpanderTest, SuccessiveNonWhitespaceSeparatorsLeaveAnEmptyFieldBetweenThem) {
	install_sh();  // POSIX's answer (#336, #337)
	params.separators = "-";
	params.vars["P"] = "1--2";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "1", "", "2"}));
}

TEST_F(ExpanderTest, ALeadingNonWhitespaceSeparatorLeavesAnEmptyFieldBeforeIt) {
	install_sh();  // POSIX's answer (#336, #337)
	params.separators = "-";
	params.vars["P"] = "-1";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "", "1"}));
}

TEST_F(ExpanderTest, ALeadingWhitespaceSeparatorDoesNot) {
	install_sh();  // POSIX's answer (#336, #337)
	// The asymmetry is the point: white space at the start of the input is not a
	// separator, so there is no field for it to end.
	params.separators = " ";
	params.vars["P"] = " 1";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "1"}));
}

TEST_F(ExpanderTest, WhitespaceAroundANonWhitespaceSeparatorIsPartOfIt) {
	install_sh();  // POSIX's answer (#336, #337)
	// ` - ` is ONE separator, not three, so this is two fields rather than four.
	params.separators = " -";
	params.vars["P"] = "1 - 2";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "1", "2"}));
}

TEST_F(ExpanderTest, ASeparatorThatHasUsedItsSlotStartsANewOne) {
	install_sh();  // POSIX's answer (#336, #337)
	// fsplit-p.tst's 'complex field splitting with successive non-whitespace IFS':
	// leading white space has no field to close, so the first `-` produces the
	// empty field and the second produces another.
	params.separators = " -";
	params.vars["P"] = "  --33";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "", "", "33"}));
}

TEST_F(ExpanderTest, ATrailingSeparatorDoesNotAddAnEmptyLastField) {
	install_sh();  // POSIX's answer (#336, #337)
	// "empty last field is ignored": one separator at the end yields nothing extra,
	// two yield one empty field. Achieved by never emitting a field until content
	// arrives, so the end of the word simply drops what is owed.
	params.separators = "-";
	params.vars["P"] = "1-";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "1"}));
	params.vars["P"] = "1--";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", "1", ""}));
	params.vars["P"] = "-";
	EXPECT_EQ(expand("echo $P"), (std::vector<std::string>{"echo", ""}));
}

TEST_F(ExpanderTest, OneSeparatorMaySpanTwoExpansions) {
	install_sh();  // POSIX's answer (#336, #337)
	// The separator state has to outlive a segment: `$a$b` is `1  2` here, which is
	// ONE separator and two fields. Resetting per segment made it three.
	params.separators = " ";
	params.vars["A"] = "1 ";
	params.vars["B"] = " 2";
	EXPECT_EQ(expand("echo $A$B"), (std::vector<std::string>{"echo", "1", "2"}));
}

TEST_F(ExpanderTest, SingleQuotesSuppressEverything) {
	params.vars["X"] = "value";
	EXPECT_EQ(expand("echo '$X'"), (std::vector<std::string>{"echo", "$X"}));
	EXPECT_EQ(expand("echo 'a b'"), (std::vector<std::string>{"echo", "a b"}));
}

TEST_F(ExpanderTest, DoubleQuotesExpandButDoNotSplit) {
	params.vars["X"] = "a b";
	EXPECT_EQ(expand("echo \"pre $X post\""),
	          (std::vector<std::string>{"echo", "pre a b post"}));
}

TEST_F(ExpanderTest, QuoteRemovalHappens) {
	EXPECT_EQ(expand("echo \"quoted\""), (std::vector<std::string>{"echo", "quoted"}));
	EXPECT_EQ(expand("echo 'quoted'"), (std::vector<std::string>{"echo", "quoted"}));
}

TEST_F(ExpanderTest, EmptyQuotesStillProduceAField) {
	EXPECT_EQ(expand("echo ''"), (std::vector<std::string>{"echo", ""}));
	EXPECT_EQ(expand("echo \"\""), (std::vector<std::string>{"echo", ""}));
}

TEST_F(ExpanderTest, BackslashEscapesAreRemoved) {
	EXPECT_EQ(expand("echo a\\ b"), (std::vector<std::string>{"echo", "a b"}));
}

// The three value contexts, which one `quoted` flag could not tell apart. It meant
// "no field splitting" and "double-quoted backslash rules" at once, so suppressing
// the first switched the second (#42).
TEST_F(ExpanderTest, AnAssignmentValueUsesUNQUOTEDBackslashRules) {
	// `x=\!` assigned `\!`, because the flag that turned field splitting off also
	// said "inside double quotes", where a backslash before `!` is literal.
	EXPECT_EQ(value("\\!", value_context::assignment), "!");
	EXPECT_EQ(value("a\\ b", value_context::assignment), "a b") << "and still one value";
}

TEST_F(ExpanderTest, ARedirectionOperandUsesUNQUOTEDBackslashRulesToo) {
	// `cat <\i'n'"0"` looked for a file called `\in0` - redir-p.tst:73.
	EXPECT_EQ(value("\\i'n'\"0\"", value_context::redirection_operand), "in0");
}

TEST_F(ExpanderTest, AHereDocumentBodyKeepsItsQuotes) {
	// POSIX 2.7.4: the body behaves as if double-quoted EXCEPT that `"` is not
	// special - so neither quote character is. Lexed as a word interior instead,
	// `it's` came out as `its` and `a"b` as `ab`: quote removal on text that never
	// had quotes.
	EXPECT_EQ(value("it's", value_context::here_document_body), "it's");
	EXPECT_EQ(value("a\"b\"c", value_context::here_document_body), "a\"b\"c");
	// The escapes that DO apply there, and the one that does not.
	EXPECT_EQ(value("\\$ \\\\ \\\" \\z", value_context::here_document_body), "$ \\ \\\" \\z");
}

TEST_F(ExpanderTest, QuotesInsideABraceArgumentInAHereDocumentAreQuotes) {
	// #273: the body's "`\"` is a byte" rule reached INTO `${u-"d"}`, which printed
	// `"d"`. bash and dash read a brace argument there as they would inside double
	// quotes: `d`, `'d'` kept, `\"q\"` as `"q"`.
	params.vars["v"] = "val";
	const auto body = value_context::here_document_body;
	EXPECT_EQ(value("${u-\"d\"}", body), "d");
	EXPECT_EQ(value("${u-'d'}", body), "'d'");
	EXPECT_EQ(value("${u-\"$v\"}", body), "val");
	EXPECT_EQ(value("${v+\"x y\"}", body), "x y");
	EXPECT_EQ(value("${u:-\"a\\$b\"}", body), "a$b");
	EXPECT_EQ(value("${u-\\\"q\\\"}", body), "\"q\"");
	EXPECT_EQ(value("\"${u-d}\"", body), "\"d\"") << "the body's own quotes are still bytes";
}

TEST_F(ExpanderTest, AnUnquotedDollarAtInAValueJoinsRatherThanLosingEveryFieldButTheLast) {
	// `x=$@` assigned `c` for `set a b c`: the branch produced a field list into an
	// array the value path discards. dash joins on IFS, and so does `x="$@"`.
	params.args = {"a", "b", "c"};
	EXPECT_EQ(value("$@", value_context::assignment), "a b c");
	EXPECT_EQ(value("\"$@\"", value_context::assignment), "a b c");
	params.separators = ":";
	EXPECT_EQ(value("$@", value_context::assignment), "a:b:c");
}

TEST_F(ExpanderTest, AQuotedDollarAtInACommandWordStillMakesOneFieldPerParameter) {
	// The other half of the same distinction: inside double quotes in a command's
	// argument, field splitting is off while `"$@"` still yields a field each.
	params.args = {"a b", "c"};
	EXPECT_EQ(expand("echo \"$@\""), (std::vector<std::string>{"echo", "a b", "c"}));
}

// The argument of a ${...} operator is part of the WORD, so it is expanded in the
// context of the expansion rather than flattened to a value and appended.
TEST_F(ExpanderTest, ADefaultsArgumentIsExpandedInContext) {
	install_sh();  // POSIX's answer (#336, #337)
	// Unquoted, so the backslash escapes anything and the escaped blank does not
	// separate while the bare one does. quote-p.tst's eleven 'backslashes in
	// substitution of expansion' cases are this.
	EXPECT_EQ(expand("echo ${u-\\!a b}"),
	          (std::vector<std::string>{"echo", "!a", "b"}));
	// Inside double quotes, the double-quote rules and no splitting at all.
	EXPECT_EQ(expand("echo \"${u-\\!a b}\""),
	          (std::vector<std::string>{"echo", "\\!a b"}));
}

TEST_F(ExpanderTest, ASingleQuoteInADefaultIsAQuoteOutsideDoubleQuotesAndAByteInside) {
	EXPECT_EQ(expand("echo ${u-a'b c'd}"),
	          (std::vector<std::string>{"echo", "ab cd"}));
	EXPECT_EQ(expand("echo \"${u-a'b}\""),
	          (std::vector<std::string>{"echo", "a'b"}));
}

TEST_F(ExpanderTest, AssignDefaultRemovesQuotesBeforeAssigningAndThenSplitsTheValue) {
	install_sh();  // POSIX's answer (#336, #337)
	// The one operator that needs a value AND a substitution, and they are not the
	// same string: quote removal happens before the assignment, so the value holds
	// a literal blank where the word held `\ ` - and the substitution then splits
	// the VALUE, leading blank and all. quote-p.tst's 'quotes in substitution of
	// expansion ${a=b}': `${a=\ x}` substitutes `[x]` while `${a+\ x}` gives `[ x]`.
	FakeAssigner assigner;
	const tree t = parse(pool, "echo ${a=\\ x}");
	const node_index cmd = t.child_of(t[t.root()], 0);
	expander ex{pool, params, nullptr, true, nullptr, &assigner, false, options};
	lesh::tl::arena_array<std::string_view> fields{pool, 4};
	ex.expand_word(t, t.child_of(t[cmd], 1), fields);
	ASSERT_EQ(fields.size(), 1u);
	EXPECT_EQ(std::string(fields[0]), "x") << "the substitution is split, so the blank goes";
	EXPECT_EQ(assigner.assigned["a"], " x") << "the value keeps it, quotes removed";
}

TEST_F(ExpanderTest, OnlyHashAndPercentHaveADoubledForm) {
	// `${u--x}` is the default `-x`, not a `--` operator. Testing every operator
	// for a repeated character ate the first byte of the argument and substituted
	// `x`, which is three of fsplit-p.tst's cases - their defaults all begin with a
	// hyphen.
	EXPECT_EQ(expand("echo ${u--x}"), (std::vector<std::string>{"echo", "-x"}));
	EXPECT_EQ(expand("echo ${u-=x}"), (std::vector<std::string>{"echo", "=x"}));
	params.vars["v"] = "aab";
	EXPECT_EQ(expand("echo ${v##a*}"), (std::vector<std::string>{"echo"}))
		<< "and ## is still the longest-prefix form: it consumes everything, and an "
		   "unquoted expansion that yields one empty field yields no field at all";
	EXPECT_EQ(expand("echo ${v#a*}"), (std::vector<std::string>{"echo", "ab"}));
}

// `"$@"` with no positional parameters is ZERO fields, quotes and all.
TEST_F(ExpanderTest, AnAbsentDollarAtInDoubleQuotesDoesNotEvenStartAField) {
	// The quotes normally start a field, which is why `echo ""` passes one empty
	// argument. POSIX exempts an absent `"$@"`, and forcing the field here printed
	// one empty one where dash, bash and zsh all print nothing (param-p.tst:560).
	EXPECT_EQ(expand("echo \"$@\""), (std::vector<std::string>{"echo"}));
	EXPECT_EQ(expand("echo \"$@\"\"$@\""), (std::vector<std::string>{"echo"}));
}

TEST_F(ExpanderTest, ButAnythingElseInThoseQuotesStillStartsIt) {
	// The line either side of the exemption. An empty VARIABLE is content and an
	// absent `$@` is not, so `"$null$@"` is one empty field and `"$@"` is none -
	// which is why this takes two flags rather than one.
	params.vars["null"] = "";
	EXPECT_EQ(expand("echo \"$null\"\"$@\""), (std::vector<std::string>{"echo", ""}));
	EXPECT_EQ(expand("echo \"=$@=\""), (std::vector<std::string>{"echo", "=="}));
	EXPECT_EQ(expand("echo \"\""), (std::vector<std::string>{"echo", ""}));
}

TEST_F(ExpanderTest, AssigningToAPositionalOrSpecialParameterIsRefusedNotIgnored) {
	// A stub that succeeded: `${1:=}` reported nothing and quietly substituted the
	// default. dash says `1: bad variable name` and exits 2 (param-p.tst:198, :202).
	// The zsh presets assign a positional, but still not `*` or `@`.
	install_sh();
	FakeAssigner assigner;
	for (const std::string_view form : {"${1:=x}", "${*:=x}", "${@:=x}", "${1=x}"}) {
		const std::string src = std::string("echo ") + std::string(form);
		const tree t = parse(pool, src);
		const node_index cmd = t.child_of(t[t.root()], 0);
		expander ex{pool, params, nullptr, true, nullptr, &assigner, false, options};
		lesh::tl::arena_array<std::string_view> fields{pool, 4};
		ex.expand_word(t, t.child_of(t[cmd], 1), fields);
		EXPECT_TRUE(ex.fatal_error()) << form;
	}
	EXPECT_TRUE(assigner.assigned.empty()) << "and nothing was assigned";
	const tree t = parse(pool, "echo ${1:=x}");
	expander ex{pool, params, nullptr, true, nullptr, &assigner};
	lesh::tl::arena_array<std::string_view> fields{pool, 4};
	ex.expand_word(t, t.child_of(t[t.child_of(t[t.root()], 0)], 1), fields);
	EXPECT_FALSE(ex.fatal_error());
	EXPECT_EQ(assigner.assigned["1"], "x");
}

TEST_F(ExpanderTest, ButOnlyWhenTheAssignmentWouldActuallyHappen) {
	// dash's rule rather than an approximation of it: `set a; echo ${1=x}`
	// substitutes `a` at status zero, because a set parameter needs no assignment.
	params.args = {"a"};
	bool fatal = false;
	EXPECT_EQ(expand("echo ${1=x}", nullptr, nullptr, &fatal),
	          (std::vector<std::string>{"echo", "a"}));
	EXPECT_FALSE(fatal);
}

TEST_F(ExpanderTest, DollarAtAndDollarStarAreAlwaysSet) {
	// `${@-unset}` is EMPTY in dash, not `unset`: only the colon forms treat an
	// empty `$@` as absent. Reported unset, `${@=x}` took the assignment path and
	// refused a name dash accepts.
	// In zsh it is no field.
	EXPECT_EQ(expand("echo \"${@-unset}\""), (std::vector<std::string>{"echo"}));
	install_sh();
	EXPECT_EQ(expand("echo \"${@-unset}\""), (std::vector<std::string>{"echo", ""}));
	EXPECT_EQ(expand("echo \"${@:-unset}\""),
	          (std::vector<std::string>{"echo", "unset"}));
}

TEST_F(ExpanderTest, TheLengthFormNeedsAnAmeAfterTheHash) {
	// POSIX 2.6.2's disambiguation. `${#+y}` read as a length gave the length of an
	// unset parameter called `+y` - zero - where dash prints `y`, and `${#?}` read
	// as an operator gave the count where dash gives the length of `$?`.
	params.args = {"a", "b"};
	EXPECT_EQ(expand("echo ${#+y}"), (std::vector<std::string>{"echo", "y"}));
	EXPECT_EQ(expand("echo ${#-y}"), (std::vector<std::string>{"echo", "2"}));
	EXPECT_EQ(expand("echo ${#?}"), (std::vector<std::string>{"echo", "1"}))
		<< "the length of $?, which is one digit";
	EXPECT_EQ(expand("echo ${#?X}"), (std::vector<std::string>{"echo", "2"}))
		<< "but with a message it is the count again";
	params.vars["v"] = "hello";
	EXPECT_EQ(expand("echo ${#v}"), (std::vector<std::string>{"echo", "5"}));
}

// `${#x}` counts characters - code points - as bash 5.3 and zsh 5.9 do under a
// UTF-8 locale, not bytes as dash does (#235).
TEST_F(ExpanderTest, TheLengthIsInCharactersNotBytes) {
	params.vars["a"] = "abc";
	EXPECT_EQ(expand("echo ${#a}"), (std::vector<std::string>{"echo", "3"}));
	params.vars["m"] = "\xC3\xA9\xE4\xB8\xAD" "x";                  // é中x
	EXPECT_EQ(expand("echo ${#m}"), (std::vector<std::string>{"echo", "3"}));
	params.vars["c"] = "e\xCC\x81";                                 // e + U+0301
	EXPECT_EQ(expand("echo ${#c}"), (std::vector<std::string>{"echo", "2"}))
		<< "code points, not grapheme clusters";
	params.vars["bad"] = "\xFF\xFE" "a";
	EXPECT_EQ(expand("echo ${#bad}"), (std::vector<std::string>{"echo", "3"}))
		<< "an invalid byte is one character each";
	params.vars["e"] = "";
	EXPECT_EQ(expand("echo ${#e}"), (std::vector<std::string>{"echo", "0"}));
	EXPECT_EQ(expand("echo ${#nope}"), (std::vector<std::string>{"echo", "0"}));
}

TEST_F(ExpanderTest, PositionalLengthsCountCharactersAndCountsStayCounts) {
	params.args = {"\xC3\xA9\xE4\xB8\xAD", "b"};
	EXPECT_EQ(expand("echo ${#1} ${#2} ${#@} ${#*} $#"),
	          (std::vector<std::string>{"echo", "2", "1", "2", "2", "2"}));
}

// The trims match characters, not bytes (#238): the issue's table, x=é中x, each
// row measured against bash 5.3 and zsh 5.9 under en_US.UTF-8.
TEST_F(ExpanderTest, TrimsTakeWholeCharacters) {
	params.vars["x"] = "\xC3\xA9\xE4\xB8\xAD" "x";                // é中x
	EXPECT_EQ(expand("echo \"${x#?}\""), (std::vector<std::string>{"echo", "\xE4\xB8\xAD" "x"}));
	EXPECT_EQ(expand("echo \"${x#??}\""), (std::vector<std::string>{"echo", "x"}));
	EXPECT_EQ(expand("echo \"${x#[\xC3\xA9]}\""),
	          (std::vector<std::string>{"echo", "\xE4\xB8\xAD" "x"}));
	EXPECT_EQ(expand("echo \"${x%?}\""), (std::vector<std::string>{"echo", "\xC3\xA9\xE4\xB8\xAD"}));
	EXPECT_EQ(expand("echo \"${x%??}\""), (std::vector<std::string>{"echo", "\xC3\xA9"}));
	EXPECT_EQ(expand("echo \"${x%%?*}\""), (std::vector<std::string>{"echo", ""}));
	params.vars["bad"] = "\x80\x80" "a";
	EXPECT_EQ(expand("echo \"${bad#?}\""), (std::vector<std::string>{"echo", "\x80" "a"}))
		<< "an invalid byte is one character";
}

// A pattern keeps its quoting, as escapes. Removing the quotes made every quoted
// metacharacter a metacharacter again.
TEST_F(ExpanderTest, AQuotedMetacharacterInATrimPatternIsData) {
	// Quoted, because the `**` left behind is glob-eligible unquoted (#213) and
	// would match whatever the test's working directory holds.
	params.vars["s"] = "***";
	EXPECT_EQ(expand("echo \"${s#'*'}\""), (std::vector<std::string>{"echo", "**"}))
		<< "one literal asterisk, not all three";
	EXPECT_EQ(expand("echo \"${s##'*'}\""), (std::vector<std::string>{"echo", "**"}));
	EXPECT_EQ(expand("echo \"${s#\\*}\""), (std::vector<std::string>{"echo", "**"}));
}

TEST_F(ExpanderTest, AnUnquotedMetacharacterInATrimPatternStillWildcards) {
	// The other half: `pattern` must not turn the pattern into a literal string.
	params.vars["a"] = "1-2-3-4";
	EXPECT_EQ(expand("echo ${a#*-}"), (std::vector<std::string>{"echo", "2-3-4"}));
	EXPECT_EQ(expand("echo ${a##*-}"), (std::vector<std::string>{"echo", "4"}));
	EXPECT_EQ(expand("echo \"${a#*1}\""), (std::vector<std::string>{"echo", "-2-3-4"}))
		<< "and the outer double quotes do not quote the pattern";
}

TEST_F(ExpanderTest, AMetacharacterSurvivingATrimIsGlobEligible) {
	install_sh();  // POSIX's answer (#336, #337)
	// #213: the RESULT of a trim is a value like any other, so an unquoted one is
	// subject to pathname expansion - the eligibility check the bare `$x` and
	// command-substitution branches make was missing here. A real directory,
	// because a field-only test cannot tell `**` from an unmatched `**`. Checked
	// against /bin/dash and bash: unquoted prints the files, quoted prints `**`.
	lesh::testing::temp_path scratch;
	for (const char* name : {"afile", "bfile"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}
	const std::vector<std::string> both{"echo", scratch.file("afile"),
	                                    scratch.file("bfile")};
	params.vars["s"] = scratch.file("***");

	EXPECT_EQ(expand("echo ${s%'*'}"), both) << "a suffix trim";
	EXPECT_EQ(expand("echo ${s%%'*'}"), both);
	params.vars["s"] = "***" + scratch.file("**");
	EXPECT_EQ(expand("echo ${s#'***'}"), both) << "a prefix trim";
	EXPECT_EQ(expand("echo ${s##\"***\"}"), both);

	// The control: quoted, the same result is one literal field.
	EXPECT_EQ(expand("echo \"${s#'***'}\""),
	          (std::vector<std::string>{"echo", scratch.file("**")}));
	params.vars["s"] = scratch.file("***");
	EXPECT_EQ(expand("echo \"${s%'*'}\""),
	          (std::vector<std::string>{"echo", scratch.file("**")}));
}

TEST_F(ExpanderTest, AnExpansionInAPatternIsAPatternUnlessItWasQuoted) {
	install_sh();  // POSIX's answer (#336, #337)
	// param-p.tst's 'parameter expansion in embedded pattern': the value of `a` is
	// an asterisk, so unquoted it wildcards and quoted it is one literal asterisk
	// that `ab\bc` does not contain.
	params.vars["w"] = "ab\\bc";
	params.vars["a"] = "*";
	EXPECT_EQ(expand("echo ${w#${a}b}"), (std::vector<std::string>{"echo", "\\bc"}));
	EXPECT_EQ(expand("echo ${w#\"${a}b\"}"),
	          (std::vector<std::string>{"echo", "ab\\bc"}));
}

// A `case` pattern is the same PATTERN property, reached through the role the
// parser recorded rather than through a `#` operator. It was not reached at all:
// the pattern went through expand_word like a command argument, so quote removal
// threw the quoting away and every quoted metacharacter became a metacharacter
// again - `case '*ab' in '***')` matched.
TEST_F(ExpanderTest, AQuotedMetacharacterInACasePatternIsData) {
	EXPECT_EQ(patterns("case x in \\*\\*\\*|'***'|\"***\") :; esac"),
	          (std::vector<std::string>{"\\*\\*\\*", "\\*\\*\\*", "\\*\\*\\*"}))
		<< "all three quotings say the same thing to the matcher";
	EXPECT_EQ(patterns("case x in \\?\\?) :; esac"), (std::vector<std::string>{"\\?\\?"}));
	EXPECT_EQ(patterns("case x in '[['abc]) :; esac"),
	          (std::vector<std::string>{"\\[\\[abc]"}));
}

TEST_F(ExpanderTest, AnUnquotedMetacharacterInACasePatternStillWildcards) {
	// The other half, and the reason the escaping cannot simply be applied to the
	// whole pattern: `*)` has to stay a wildcard.
	EXPECT_EQ(patterns("case x in \\**) :; esac"), (std::vector<std::string>{"\\**"}));
	EXPECT_EQ(patterns("case x in a?c|[ab]*) :; esac"),
	          (std::vector<std::string>{"a?c", "[ab]*"}));
}

TEST_F(ExpanderTest, ABackslashArrivingFromAnExpansionInACasePatternIsSpecial) {
	install_sh();  // POSIX's answer (#336, #337)
	// XCU 2.9.4: an unquoted backslash in the pattern is special even when it came
	// out of an expansion, so `$bs` wildcards nothing and escapes the `a`. Quoting
	// the expansion makes both backslashes data. Same rule append_value already
	// applies to `${w#${a}b}`.
	params.vars["bs"] = "\\a\\z";
	EXPECT_EQ(patterns("case x in $bs) :; esac"), (std::vector<std::string>{"\\a\\z"}));
	EXPECT_EQ(patterns("case x in \"$bs\") :; esac"),
	          (std::vector<std::string>{"\\\\a\\\\z"}));
}

TEST_F(ExpanderTest, ACasePatternIsOneFieldEvenWhenItExpandsToNothing) {
	// A command argument that expands to nothing is NO argument; a pattern that
	// expands to nothing is the EMPTY pattern, which matches an empty subject. The
	// executor skipped an item whose pattern list came back empty, so
	// `case $(true) in $(true))` never ran - case-p.tst's 'redirection on case
	// command', which is not about redirection at all.
	params.separators = " \t\n";
	EXPECT_EQ(patterns("case x in $nope) :; esac"), (std::vector<std::string>{""}));
	EXPECT_EQ(patterns("case x in \"\") :; esac"), (std::vector<std::string>{""}));
}

TEST_F(ExpanderTest, ACasePatternIsNotFieldSplit) {
	// POSIX subjects a case pattern to the expansions but not to field splitting,
	// so an IFS that appears in the value must not break the pattern in two - and
	// the second field would have been read as the item's SECOND pattern.
	params.vars["p"] = "a:b";
	params.separators = ":";
	EXPECT_EQ(patterns("case x in $p) :; esac"), (std::vector<std::string>{"a:b"}));
}

TEST_F(ExpanderTest, ACaseSubjectIsOneValueAndNotAPattern) {
	// POSIX subjects the word a `case` matches against to the expansions and NOT
	// to field splitting. It was split like a command argument, and the executor
	// compares against the first field - so `IFS=:; case a:b in 'a:b')` compared
	// the pattern against `a` and matched nothing, and a subject holding a single
	// blank expanded to no field at all.
	params.vars["v"] = "a:b";
	params.separators = ":";
	EXPECT_EQ(subject("case $v in x) :; esac"), (std::vector<std::string>{"a:b"}));

	params.separators = " \t\n";
	params.vars["blank"] = " ";
	EXPECT_EQ(subject("case $blank in x) :; esac"), (std::vector<std::string>{" "}));
	EXPECT_EQ(subject("case $nope in x) :; esac"), (std::vector<std::string>{""}))
		<< "and a subject that expands to nothing is the empty subject";

	// Text, not a pattern: a backslash the subject HOLDS is one of its bytes, and
	// escaping it would make the subject match patterns it does not equal.
	params.vars["bs"] = "\\a";
	EXPECT_EQ(subject("case \"$bs\" in x) :; esac"), (std::vector<std::string>{"\\a"}));
	EXPECT_EQ(subject("case '*' in x) :; esac"), (std::vector<std::string>{"*"}));
}

TEST_F(ExpanderTest, ABackslashEscapesABraceInsideBracesEvenInDoubleQuotes) {
	// The one byte double-quote rules do NOT cover, and they cannot: a `}` would end
	// the expansion, so `\}` is the only way to write a literal one there. dash
	// prints `a}b` for `"${a+a\}b}"` and lesh printed `a\}b` - the whole of
	// quote-p.tst's remaining three cases, one character each.
	params.vars["a"] = "set";
	EXPECT_EQ(expand("echo \"${a+a\\}b}\""),
	          (std::vector<std::string>{"echo", "a}b"}));
	EXPECT_EQ(expand("echo \"${a+\\{}\""), (std::vector<std::string>{"echo", "\\{"}))
		<< "and an opening brace is NOT special, so its backslash stays";
}

TEST_F(ExpanderTest, ABackquotedSubstitutionHasItsEscapesRemovedFirst) {
	// POSIX 2.6.3: a backslash inside backquotes keeps its literal meaning except
	// before `$`, a backquote or another backslash - so the body handed to the
	// parser is not the body as written. Unconditionally, not quote-aware:
	// `` `echoraw '\$y'` `` prints `$y`, so the escape inside SINGLE quotes was
	// removed too, before the body was ever parsed.
	FakeRunner runner;
	runner.reply = "out\n";
	expand("echo `a \\` b \\$c \\\\ \\z`", &runner);
	ASSERT_EQ(runner.asked.size(), 1u);
	EXPECT_EQ(runner.asked[0], "a ` b $c \\ \\z");
}

TEST_F(ExpanderTest, AndDoubleQuotesAddTheQuoteToThatSet) {
	// `"`echoraw \"1\"`"` prints `1`: the `\"` is in the source only to stop the
	// quoted string ending, so it comes off. Outside double quotes it does not -
	// `` `echoraw \"1\"` `` prints `"1"` there.
	FakeRunner runner;
	runner.reply = "out\n";
	expand("echo \"`a \\\"1\\\"`\"", &runner);
	ASSERT_EQ(runner.asked.size(), 1u);
	EXPECT_EQ(runner.asked[0], "a \"1\"");

	FakeRunner bare;
	bare.reply = "out\n";
	expand("echo `a \\\"1\\\"`", &bare);
	ASSERT_EQ(bare.asked.size(), 1u);
	EXPECT_EQ(bare.asked[0], "a \\\"1\\\"") << "outside quotes the backslash stays";
}

TEST_F(ExpanderTest, TildeExpandsToHome) {
	EXPECT_EQ(expand("echo ~"), (std::vector<std::string>{"echo", "/home/tester"}));
}

TEST_F(ExpanderTest, ANamedTildeExpandsToThatUsersHome) {
	params.user_homes["known"] = "/home/known";
	EXPECT_EQ(expand("echo ~known"), (std::vector<std::string>{"echo", "/home/known"}));
	EXPECT_EQ(expand("echo ~known/sub"),
	          (std::vector<std::string>{"echo", "/home/known/sub"}));
}

TEST_F(ExpanderTest, AnUnknownUserLeavesTheWordAlone) {
	// dash prints `~nosuchuser` at status zero rather than reporting anything, and
	// POSIX leaves the case unspecified. Reporting would break `mkdir ~tmp` on a
	// machine where the shell is right and the user is not.
	EXPECT_EQ(expand("echo ~nobodyhere"),
	          (std::vector<std::string>{"echo", "~nobodyhere"}));
}

TEST_F(ExpanderTest, AQuotedNameIsNotALoginNameButItsQuotesStillCome0ff) {
	// POSIX 2.6.1: if ANY character of the tilde-prefix is quoted, none of them is
	// part of a login name - so the tilde stays and quote removal still runs. dash
	// prints `~known` for all three, and lesh printed `~"known"` with the quotes.
	params.user_homes["known"] = "/home/known";
	EXPECT_EQ(expand("echo ~\"known\""), (std::vector<std::string>{"echo", "~known"}));
	EXPECT_EQ(expand("echo ~'known'"), (std::vector<std::string>{"echo", "~known"}));
	EXPECT_EQ(expand("echo ~kno\\wn"), (std::vector<std::string>{"echo", "~known"}));
	EXPECT_EQ(expand("echo ~\\/"), (std::vector<std::string>{"echo", "~/"}))
		<< "tilde-p.tst's `~\\/`, which kept its backslash";
}

TEST_F(ExpanderTest, ATildeIsEligibleAfterAnUnquotedColonInAnAssignmentValueOnly) {
	// POSIX confines the after-colon rule to assignments, which is why it is a lex
	// MODE rather than a property of the word: `PATH=~/bin:~/sbin` expands both,
	// and `echo ~:~` expands only the first.
	params.user_homes["known"] = "/home/known";
	EXPECT_EQ(value("a:~:~known", value_context::assignment),
	          "a:/home/tester:/home/known");
	EXPECT_EQ(value("a:~", value_context::redirection_operand), "a:~")
		<< "not in a redirection operand: dash does not do it there either";
	EXPECT_EQ(expand("echo a:~"), (std::vector<std::string>{"echo", "a:~"}))
		<< "and not in an ordinary word";
}

TEST_F(ExpanderTest, AQuotedColonDoesNotMakeTheFollowingTildeEligible) {
	// `x=':'~` assigns `:~` in dash: the colon has to be UNQUOTED for the tilde
	// after it to be a tilde-prefix.
	EXPECT_EQ(value("':'~", value_context::assignment), ":~");
}

// --- the port that breaks the cycle ------------------------------------------

TEST_F(ExpanderTest, CommandSubstitutionGoesThroughTheRunner) {
	FakeRunner runner;
	runner.reply = "captured\n";
	const auto fields = expand("echo $(inner cmd)", &runner);
	EXPECT_EQ(fields, (std::vector<std::string>{"echo", "captured"}));
	ASSERT_EQ(runner.asked.size(), 1u);
	EXPECT_EQ(runner.asked[0], "inner cmd");
}

TEST_F(ExpanderTest, CommandSubstitutionStripsTrailingNewlines) {
	FakeRunner runner;
	runner.reply = "out\n\n\n";
	EXPECT_EQ(expand("echo $(x)", &runner), (std::vector<std::string>{"echo", "out"}));
}

TEST_F(ExpanderTest, CommandSubstitutionDropsNulBytes) {
	// #273 B-17: `x=$(printf 'a\0b')` kept the NUL, so ${#x} was 3 and every C
	// string the value later became stopped at `a`. bash and dash drop it: `ab`.
	// zsh keeps it, a byte of the value inside quotes and in the default IFS
	// outside them (#347).
	FakeRunner runner;
	runner.reply = std::string("a\0b\0\n", 5);
	EXPECT_EQ(expand("echo \"$(x)\"", &runner),
	          (std::vector<std::string>{"echo", std::string("a\0b\0", 4)}));
	install_sh();
	EXPECT_EQ(expand("echo $(x)", &runner), (std::vector<std::string>{"echo", "ab"}));
	EXPECT_EQ(expand("echo \"$(x)\"", &runner), (std::vector<std::string>{"echo", "ab"}));
	runner.reply = std::string("\0\0", 2);
	EXPECT_EQ(expand("echo \"$(x)\"", &runner), (std::vector<std::string>{"echo", ""}));
}

TEST_F(ExpanderTest, CommandSubstitutionWithoutARunnerIsRefusedNotExecuted) {
	// Completion's mode. Expanding `$(...)` merely to offer a suggestion would run
	// arbitrary commands as a side effect of typing. With no runner supplied there
	// is nothing that COULD execute - it is prevented by construction rather than
	// by remembering to check a flag.
	expansion_status status = expansion_status::ok;
	const auto fields = expand("echo $(anything)", nullptr, &status);
	EXPECT_EQ(status, expansion_status::command_substitution_unavailable);
	EXPECT_EQ(fields, (std::vector<std::string>{"echo"}));
}

TEST_F(ExpanderTest, CommandSubstitutionResultIsFieldSplitWhenUnquoted) {
	FakeRunner runner;
	runner.reply = "a b";
	EXPECT_EQ(expand("echo $(x)", &runner), (std::vector<std::string>{"echo", "a", "b"}));
}

TEST_F(ExpanderTest, CommandSubstitutionResultIsNotSplitWhenQuoted) {
	FakeRunner runner;
	runner.reply = "a b";
	EXPECT_EQ(expand("echo \"$(x)\"", &runner), (std::vector<std::string>{"echo", "a b"}));
}

// --- malformed nesting the word scan cannot see (#48) ------------------------

TEST_F(ExpanderTest, UnterminatedArithmeticInsideAParameterDefaultIsRefused) {
	// The whole of #48. `${x-$((1}` is well formed AT THE COMMAND LEVEL - the word
	// scan counts braces, the `}` closes the parameter expansion - so no defect
	// reaches the parser and the damage is entirely inside the expansion. The
	// arithmetic case then strips `$((` and `))` from a segment too short to hold
	// them, so expand_text and expand_to_value re-expanded the same four
	// bytes until the stack ran out. Before the check below this test did not fail,
	// it CRASHED: ASan reported a stack overflow alternating between the two.
	bool fatal = false;
	const auto fields = expand("echo ${x-$((1}", nullptr, nullptr, &fatal);
	EXPECT_TRUE(fatal);
	EXPECT_EQ(fields, (std::vector<std::string>{"echo"}));
}

TEST_F(ExpanderTest, EveryParameterOperatorRefusesAnUnterminatedArithmetic) {
	// Not one shape but nine: every operator that EXPANDS its argument reached the
	// same recursion, and each was confirmed to crash on its own rather than
	// trusted to share a code path with `-`.
	//
	// Which operators need x SET is the point of the split. `${x-d}` expands its
	// default only when x is absent, while `${x+d}` and the trim forms expand
	// theirs only when it is present - so an argument the operator never reaches is
	// never lexed, and never refused. That is the visible edge of reporting this at
	// expansion time rather than at parse time, and it is asserted below.
	for (const std::string_view form : {"${x-$((1}", "${x:-$((1}", "${x=$((1}",
	                                    "${x:=$((1}", "${x?$((1}", "${x:?$((1}"}) {
		params.vars.erase("x");
		bool fatal = false;
		const std::string src = std::string("echo ") + std::string(form);
		const auto fields = expand(src, nullptr, nullptr, &fatal);
		EXPECT_TRUE(fatal) << form;
		EXPECT_EQ(fields, (std::vector<std::string>{"echo"})) << form;
	}

	// Only the diagnostic is asserted for these: the trim forms go on to trim with
	// the pattern they could not expand, so the field they leave behind is whatever
	// that produced. It never reaches a command - fatal_error() stops it first -
	// and asserting it would pin a value nothing reads.
	for (const std::string_view form : {"${x+$((1}", "${x:+$((1}", "${x#$((1}",
	                                    "${x%%$((1}"}) {
		params.vars["x"] = "value";
		bool fatal = false;
		const std::string src = std::string("echo ") + std::string(form);
		expand(src, nullptr, nullptr, &fatal);
		EXPECT_TRUE(fatal) << form;
	}
}

TEST_F(ExpanderTest, AnArgumentTheOperatorNeverReachesIsRefusedTOO) {
	// #48 recorded this as a divergence: dash reports `${x-$((1}` at PARSE time and
	// so refuses it whether or not x is set, while lesh's word scan counted braces,
	// could not see inside `${...}`, and only found the defect when the default was
	// expanded - which a set x never does. The scan now follows the nesting, so the
	// word itself carries the defect and the command is refused before anything
	// runs. Kept as a test because it is the case that closes the divergence.
	params.vars["x"] = "value";
	bool fatal = false;
	EXPECT_EQ(expand("echo ${x-$((1}", nullptr, nullptr, &fatal),
	          (std::vector<std::string>{"echo"}));
	EXPECT_TRUE(fatal);
}

TEST_F(ExpanderTest, UnterminatedCommandSubstitutionInsideADefaultIsRefused) {
	// This one never recursed - substitution_body returns nothing for a segment too
	// short - so it expanded to an empty field at status zero, which is the silent
	// half of the same bug: dash reports a syntax error.
	bool fatal = false;
	EXPECT_EQ(expand("echo ${x-$(}", nullptr, nullptr, &fatal),
	          (std::vector<std::string>{"echo"}));
	EXPECT_TRUE(fatal);
}

TEST_F(ExpanderTest, UnterminatedQuoteInsideADefaultIsNotRefused) {
	// The DELIBERATE edge of the check, asserted so it cannot be widened by
	// accident. Whether a quote inside `${x-...}` is a quote at all depends on the
	// double-quote context POSIX 2.6.2 gives it: inside double quotes it is an
	// ordinary byte, and dash prints it - `dash -c 'echo "${x-'"'"'}"'` writes one
	// single quote at status zero. Only the constructs whose delimiters the
	// expander STRIPS are refused.
	//
	// The expected value used to be the empty string, because the default was
	// re-lexed without the enclosing context and the quote ate the rest (#42). The
	// default is now expanded in place, so the byte survives.
	bool fatal = false;
	EXPECT_EQ(expand("echo \"${x-'}\"", nullptr, nullptr, &fatal),
	          (std::vector<std::string>{"echo", "'"}));
	EXPECT_FALSE(fatal);
}

TEST(ExpanderDepthTest, DeeplyNestedExpansionIsRefusedRatherThanExhaustingTheStack) {
	// Well formed, and still unbounded. Refusing an unterminated construct bounds
	// the recursion by the length of the input, which is not a bound: every level
	// of `${x-...}` re-enters expand_text, so
	// nesting in the input is nesting on the C++ stack. Measured on the debug build
	// before the limit: 1500 levels expanded, 2000 overflowed the stack. dash gets
	// further on the same input and then does the same thing - `hi` at 16000,
	// SIGSEGV at 18000.
	//
	// Its own pool: 5000 levels of source is 25 KB, and the fixture's is sized for
	// one command line.
	lesh::tl::buffer_pool pool{1024 * 1024};
	FakeParams params;
	expander ex{pool, params};

	std::string text;
	for (int i = 0; i < 5000; ++i)
		text += "${x-";
	text += "hi";
	text.append(5000, '}');

	EXPECT_TRUE(ex.expand_value(text, value_context::assignment).empty());
	EXPECT_TRUE(ex.fatal_error());
}

// --- an expansion that cannot be performed is an ERROR, not an empty field (#39)

TEST_F(ExpanderTest, ArithmeticThatWillNotEvaluateIsAFatalExpansionError) {
	// The line #39 named. The evaluator already refused every one of these -
	// `division by zero`, `unexpected end of expression` - and the refusal was
	// turned into `unsupported_construct` above it, which nothing treats as fatal.
	// So `echo $((1/0))` printed an empty line and reported SUCCESS, which is a
	// wrong answer rather than a missing feature. dash reports and exits 2.
	FakeVars vars;
	for (const std::string_view form : {"$((1/0))", "$((--))", "$((1%0))",
	                                    "$(( 0 && + ))", "$((1+))"}) {
		bool fatal = false;
		expansion_status status = expansion_status::ok;
		const std::string src = std::string("echo ") + std::string(form);
		const auto fields = expand(src, nullptr, &status, &fatal, &vars);
		EXPECT_TRUE(fatal) << form;
		EXPECT_EQ(status, expansion_status::expansion_error) << form;
		EXPECT_EQ(fields, (std::vector<std::string>{"echo"})) << form;
	}
}

TEST_F(ExpanderTest, AnErrorAndAnUnimplementedConstructAreNoLongerTheSameAnswer) {
	// The half of #39 that is about the enum rather than about the flag.
	// `unsupported_construct` was standing for BOTH "lesh has not built that" and
	// "this expansion failed", and collapsing the two is how a real error came to
	// travel on a value nothing acts on. Completion is the case that keeps the
	// distinction honest: with no mutable state there is nothing to evaluate
	// against, so `$((1/0))` is genuinely unsupported THERE and must not be fatal -
	// a line editor drawing a suggestion may not kill the shell.
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	expand("echo $((1/0))", nullptr, &status, &fatal, nullptr);
	EXPECT_FALSE(fatal) << "completion's mode expands without the power to fail";
	EXPECT_EQ(status, expansion_status::unsupported_construct);
}

TEST_F(ExpanderTest, ArithmeticThatEvaluatesIsUntouchedByAnyOfThis) {
	// The line the check must not cross, asserted so it cannot widen by accident.
	FakeVars vars;
	vars.values["i"] = 7;
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	EXPECT_EQ(expand("echo $((6/2)) $((i+1)) $((0 && 1/0))", nullptr, &status, &fatal, &vars),
	          (std::vector<std::string>{"echo", "3", "8", "0"}));
	EXPECT_FALSE(fatal);
	EXPECT_EQ(status, expansion_status::ok)
		<< "and a short-circuited division by zero is not evaluated at all (#56)";
}

TEST_F(ExpanderTest, ARefusedArithmeticAssignmentStaysTheVariableAssignmentError) {
	// It was already fatal, and it must not start printing an ARITHMETIC
	// diagnostic on top of the readonly one shell_state has already produced: the
	// expression is fine, the variable refused the write. Two errors for one cause
	// is what the branch order prevents.
	FakeVars vars;
	vars.refuse = true;
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	expand("echo $((x=1))", nullptr, &status, &fatal, &vars);
	EXPECT_TRUE(fatal);
	EXPECT_EQ(status, expansion_status::expansion_error);
}

// --- a syntax error inside a substitution crosses the fork (#57) --------------

TEST_F(ExpanderTest, ASubstitutionBodyThatWillNotParseIsAFatalExpansionError) {
	// The whole of #57 at this layer. The answer used to be a bool, so the runner
	// could say only "I produced output" or "I could not run at all" - and a child
	// that refused `if true` and _exit(2)ed was indistinguishable from one that ran
	// `exit 2`. The refusal therefore had nowhere to go, and `echo $(if true)`
	// printed the diagnostic and then reported success.
	FakeRunner runner;
	runner.answer = substitution_result::malformed;
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	const auto fields = expand("echo $(if true)", &runner, &status, &fatal);
	EXPECT_TRUE(fatal);
	EXPECT_EQ(status, expansion_status::malformed_expansion)
		<< "the INPUT is at fault, which is what malformed_expansion means (#48)";
	EXPECT_EQ(fields, (std::vector<std::string>{"echo"}));
	ASSERT_EQ(runner.asked.size(), 1u);
	EXPECT_EQ(runner.asked[0], "if true");
}

TEST_F(ExpanderTest, ASubstitutionThatCouldNotBeRunAtAllIsFatalToo) {
	// No pipe or no process: not the input's fault, and not a substitution that
	// produced nothing either - which is what discarding the old `false` made it
	// look like.
	//
	// The FIELD is still built out of the literal bytes around it - `a$(x)b` is
	// `ab` - and that is exactly the wrong answer the flag exists to stop: nothing
	// in the field says the middle went missing. It never reaches a command,
	// because fatal_error() is consulted first.
	FakeRunner runner;
	runner.answer = substitution_result::unavailable;
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	EXPECT_EQ(expand("echo a$(x)b", &runner, &status, &fatal),
	          (std::vector<std::string>{"echo", "ab"}));
	EXPECT_TRUE(fatal);
	EXPECT_EQ(status, expansion_status::expansion_error);
}

TEST_F(ExpanderTest, ASubstitutionThatRanIsNotAnErrorWhateverItsCommandDid) {
	// The boundary. A body that parses and then FAILS at run time - a missing
	// command, an `exit 7` - is an ordinary result: POSIX gives its status to the
	// command with no command name (#50) and the shell carries on. dash agrees:
	// `x=$(eval "if true")` reports 2 through $? and runs the next line.
	FakeRunner runner;
	runner.reply = "out\n";
	bool fatal = false;
	expansion_status status = expansion_status::ok;
	EXPECT_EQ(expand("echo $(x)", &runner, &status, &fatal),
	          (std::vector<std::string>{"echo", "out"}));
	EXPECT_FALSE(fatal);
	EXPECT_EQ(status, expansion_status::ok);
}

// --- POSIX 2.9.1's declaration utility (#55) ---------------------------------

TEST(DeclarationScanTest, TheAssignmentFormIsReadFromTheWordAsWritten) {
	// The unexpanded text decides, which is the whole of declutil-p.tst's two
	// halves: `export A=$a` is an assignment and is not split, `export $a` is an
	// ordinary argument and is. dash reads the same text and answers the same way.
	declaration_scan scan;
	std::ignore = scan.note_expanded_word("export", true);
	EXPECT_TRUE(scan.operand_is_assignment("A=$a"));
	EXPECT_TRUE(scan.operand_is_assignment("A="));
	EXPECT_TRUE(scan.operand_is_assignment("_x9=~:~"));
	EXPECT_FALSE(scan.operand_is_assignment("$a"))
		<< "declutil-p.tst's `export $a` really does split into two names";
	EXPECT_FALSE(scan.operand_is_assignment("\"A\"=~"))
		<< "dash leaves the tilde alone here: the word does not OPEN with a name";
	EXPECT_FALSE(scan.operand_is_assignment("=v"));
	EXPECT_FALSE(scan.operand_is_assignment("1A=v"));
	EXPECT_FALSE(scan.operand_is_assignment("A"));
	EXPECT_FALSE(scan.operand_is_assignment("A-b=v"));
}

TEST(DeclarationScanTest, NothingIsAnAssignmentOperandUntilTheUtilityIsNamed) {
	declaration_scan scan;
	EXPECT_FALSE(scan.operand_is_assignment("A=$a")) << "this word is the command name";
	std::ignore = scan.note_expanded_word("printf", true);
	EXPECT_FALSE(scan.operand_is_assignment("A=$a"))
		<< "`printf A=$a` is an ordinary argument and splits";
}

TEST(DeclarationScanTest, BothDeclarationUtilitiesAreOne) {
	for (const std::string_view name : {"export", "readonly"}) {
		declaration_scan scan;
		std::ignore = scan.note_expanded_word(name, true);
		EXPECT_TRUE(scan.operand_is_assignment("A=$a")) << name;
	}
}

TEST(DeclarationScanTest, ACommandPrefixDoesNotHideTheUtility) {
	// declutil-p.tst's 'command command export', which zsh fails and dash passes.
	declaration_scan scan;
	std::ignore = scan.note_expanded_word("command", true);
	std::ignore = scan.note_expanded_word("command", true);
	std::ignore = scan.note_expanded_word("export", true);
	EXPECT_TRUE(scan.operand_is_assignment("A=$a"));

	// `command`'s own options come between the two, and dash keeps the rule
	// through them: `command -p export A=~:~` expands both tildes.
	declaration_scan with_option;
	std::ignore = with_option.note_expanded_word("command", true);
	std::ignore = with_option.note_expanded_word("-p", true);
	std::ignore = with_option.note_expanded_word("readonly", true);
	EXPECT_TRUE(with_option.operand_is_assignment("A=$a"));
}

TEST(DeclarationScanTest, TheUtilityOnceNamedIsNotTakenBack) {
	// `export B A=$a` assigns `x y` in dash: an operand that is not an assignment
	// does not end the rule for the operands after it.
	declaration_scan scan;
	std::ignore = scan.note_expanded_word("export", true);
	std::ignore = scan.note_expanded_word("B", true);
	EXPECT_TRUE(scan.operand_is_assignment("A=$a"));
}

TEST(DeclarationScanTest, AnOptionBeforeAnyCommandPrefixIsTheCommandName) {
	// Only `command` has options to skip. A word opening with `-` in the command
	// name's own position is the name, however unlikely, and must not leave the
	// scan waiting for a utility that never comes.
	declaration_scan scan;
	std::ignore = scan.note_expanded_word("-p", true);
	std::ignore = scan.note_expanded_word("export", true);
	EXPECT_FALSE(scan.operand_is_assignment("A=$a"));
}

// --- a positional parameter index, read through the one numeric parser (#63) -

TEST_F(ExpanderTest, APositionalIndexTooLargeToBeOneIsUnsetRatherThanWrapped) {
	// It accumulated into a size_t and WRAPPED: `${18446744073709551617}` is
	// 2^64 + 1, which came back as 1 and substituted the FIRST ARGUMENT. An index
	// past the end is an unset parameter, which is exactly where the clamp lands -
	// INT64_MAX is past every $# there can be.
	params.args = {"a", "b", "c"};
	EXPECT_EQ(expand("echo [${18446744073709551617}]"),
	          (std::vector<std::string>{"echo", "[]"}));
	EXPECT_EQ(expand("echo [${4294967297}]"), (std::vector<std::string>{"echo", "[]"}));
	EXPECT_EQ(expand("echo [${9999999999999999999999999}]"),
	          (std::vector<std::string>{"echo", "[]"}));
	// And an index that IS one still resolves.
	EXPECT_EQ(expand("echo [${2}]"), (std::vector<std::string>{"echo", "[b]"}));
	EXPECT_EQ(expand("echo [${4}]"), (std::vector<std::string>{"echo", "[]"}));
}

TEST_F(ExpanderTest, APositionalIndexWithLeadingZerosIsDecimal) {
	// #273: `${01}` was empty. bash, dash and zsh read the digits as a decimal
	// index - `${010}` is the tenth, not the eighth - and `${00}` is `$0`.
	params.args = {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j"};
	EXPECT_EQ(expand("echo [${01}] [${002}] [${010}]"),
	          (std::vector<std::string>{"echo", "[a]", "[b]", "[j]"}));
	EXPECT_EQ(expand("echo [${00}]"),
	          (std::vector<std::string>{"echo", "[lesh]"}));
}

// --- $'...' : the decoding, which is the EXPANDER's job (#75) ---------------
//
// Where the decoded bytes live is the whole design question, and the answer is
// "here". The lexer delimits and owns nothing; the expander already builds every
// field into an arena buffer it owns, so a decoded byte is written exactly where
// a literal byte would be and costs no allocation of its own. See the note in
// expand_text's seg_dollar_single_quoted case.

TEST_F(ExpanderTest, DollarSingleQuoteDecodesTheNamedEscapes) {
	EXPECT_EQ(expand("echo $'a\\nb'"), (std::vector<std::string>{"echo", "a\nb"}));
	EXPECT_EQ(expand("echo $'a\\tb'"), (std::vector<std::string>{"echo", "a\tb"}));
	EXPECT_EQ(expand("echo $'\\a\\b\\f\\n\\r\\t\\v'"),
	          (std::vector<std::string>{"echo", "\a\b\f\n\r\t\v"}));
	EXPECT_EQ(expand("echo $'a\\\\b'"), (std::vector<std::string>{"echo", "a\\b"}));
	EXPECT_EQ(expand("echo $'a\\'b'"), (std::vector<std::string>{"echo", "a'b"}));
	EXPECT_EQ(expand("echo $'a\\\"b'"), (std::vector<std::string>{"echo", "a\"b"}));
	EXPECT_EQ(expand("echo $'plain'"), (std::vector<std::string>{"echo", "plain"}));
	EXPECT_EQ(expand("echo $''"), (std::vector<std::string>{"echo", ""}))
		<< "an empty one still produces a field, exactly as '' does";
}

TEST_F(ExpanderTest, DollarSingleQuoteDecodesControlEscapes) {
	// `\cX` is toupper(X) XOR 0x40, which is why `\cA` and `\ca` agree and `\c?`
	// is DEL, in bash and POSIX Issue 8. zsh has no `\cX` (#471).
	EXPECT_EQ(expand("echo $'\\cA\\c'"), (std::vector<std::string>{"echo", "cAc"}));
	install_sh();
	EXPECT_EQ(expand("echo $'\\cA'"), (std::vector<std::string>{"echo", "\x01"}));
	EXPECT_EQ(expand("echo $'\\ca'"), (std::vector<std::string>{"echo", "\x01"}));
	EXPECT_EQ(expand("echo $'\\cM'"), (std::vector<std::string>{"echo", "\r"}));
	EXPECT_EQ(expand("echo $'\\c?'"), (std::vector<std::string>{"echo", "\x7f"}));
	EXPECT_EQ(expand("echo $'\\c^'"), (std::vector<std::string>{"echo", "\x1e"}));
	EXPECT_EQ(expand("echo $'a\\c'"), (std::vector<std::string>{"echo", "a\\c"}))
		<< "a `\\c` with nothing after it is not an escape";
	// `\e` and `\E` are ESC. Not in POSIX Issue 8's list, and left out on that
	// reading until quote-p.tst:402 - the assertion this ticket exists to move -
	// turned out to require it. bash and zsh both produce 033 as well.
	EXPECT_EQ(expand("echo $'\\e'"), (std::vector<std::string>{"echo", "\x1b"}));
	EXPECT_EQ(expand("echo $'\\E'"), (std::vector<std::string>{"echo", "\x1b"}));
}

TEST_F(ExpanderTest, DollarSingleQuoteControlEscapeReadsItsArgumentAsAnEscape) {
	// The character `\c` applies to is itself unescaped first, so
	// control-backslash is `\c\\` and takes four bytes - leaving a following
	// `\c?` intact.
	//
	// THIS IS A DELIBERATE DIFFERENCE FROM BASH, which takes the raw byte after
	// `\c` and therefore prints `\c?` as three stray bytes here. bash FAILS
	// quote-p.tst:402 for exactly this; yash's reading is the one the POSIX
	// conformance suite asserts, and the only one under which control-backslash
	// has an unambiguous spelling at all.
	install_sh();
	EXPECT_EQ(expand("echo $'\\cA\\ca\\c^\\c\\\\\\c?'"),
	          (std::vector<std::string>{"echo", "\x01\x01\x1e\x1c\x7f"}));
	EXPECT_EQ(expand("echo $'\\c\\\\'"), (std::vector<std::string>{"echo", "\x1c"}));
}

TEST_F(ExpanderTest, DollarSingleQuoteHexTakesAtMostTwoDigits) {
	// `\x414243` is the byte 0x41 and then the TEXT `4243`, in bash and zsh
	// alike - two digits at most, which is what keeps it a byte escape.
	EXPECT_EQ(expand("echo $'\\x41'"), (std::vector<std::string>{"echo", "A"}));
	EXPECT_EQ(expand("echo $'\\x4'"), (std::vector<std::string>{"echo", "\x04"}));
	EXPECT_EQ(expand("echo $'\\xaF'"), (std::vector<std::string>{"echo", "\xaf"}));
	EXPECT_EQ(expand("echo $'\\x414243'"), (std::vector<std::string>{"echo", "A4243"}));
	EXPECT_EQ(expand("echo $'\\XA'"), (std::vector<std::string>{"echo", "XA"}))
		<< "an uppercase X is not the escape at all";
	// An incomplete `\x` is a NUL in zsh and keeps both bytes in bash.
	EXPECT_EQ(expand("echo $'\\xZ'"), (std::vector<std::string>{"echo", std::string("\0Z", 2)}));
	install_sh();
	EXPECT_EQ(expand("echo $'\\xZ'"), (std::vector<std::string>{"echo", "\\xZ"}));
	EXPECT_EQ(expand("echo $'a\\x'"), (std::vector<std::string>{"echo", "a\\x"}));
}

TEST_F(ExpanderTest, DollarSingleQuoteOctalTakesAtMostThreeDigits) {
	// POSIX Issue 8 spells it `\0nnn`, which reads as a zero plus three digits.
	// No shell implements that: bash AND zsh both take up to three octal digits
	// after the backslash with the leading zero merely one of them, so `\0101` is
	// 0x08 followed by the text `1`. Two shells agreeing beats a literal reading
	// of the draft.
	EXPECT_EQ(expand("echo $'\\101'"), (std::vector<std::string>{"echo", "A"}));
	EXPECT_EQ(expand("echo $'\\0101'"), (std::vector<std::string>{"echo", "\b1"}));
	EXPECT_EQ(expand("echo $'\\0377'"), (std::vector<std::string>{"echo", "\x1f" "7"}));
	EXPECT_EQ(expand("echo $'\\377'"), (std::vector<std::string>{"echo", "\xff"}));
	EXPECT_EQ(expand("echo $'\\7'"), (std::vector<std::string>{"echo", "\a"}));
	EXPECT_EQ(expand("echo $'\\08'"), (std::vector<std::string>{"echo", std::string("\0" "8", 2)}));
	install_sh();
	EXPECT_EQ(expand("echo $'\\08'"), (std::vector<std::string>{"echo", ""}))
		<< "`\\0` is the value zero, which truncates - `8` is not an octal digit";
}

TEST_F(ExpanderTest, DollarSingleQuoteTruncatesAtANulByte) {
	// zsh keeps the NUL (#347): a builtin or a function gets the whole word, and
	// a program's argument ends at it. bash truncates, and the sh and bash
	// presets with it.
	EXPECT_EQ(expand("echo x$'a\\0b'y"),
	          (std::vector<std::string>{"echo", std::string("xa\0by", 5)}));
	EXPECT_EQ(expand("echo $'\\400'"), (std::vector<std::string>{"echo", std::string(1, '\0')}));
	install_sh();
	EXPECT_EQ(expand("echo $'a\\0bc'"), (std::vector<std::string>{"echo", "a"}));
	EXPECT_EQ(expand("echo $'a\\x00bc'"), (std::vector<std::string>{"echo", "a"}));
	EXPECT_EQ(expand("echo $'\\400'"), (std::vector<std::string>{"echo", ""}))
		<< "an octal escape that overflows a byte to zero truncates too";
	EXPECT_EQ(expand("echo $'x\\c@y'"), (std::vector<std::string>{"echo", "x"}));
	// Truncation ends THE SEGMENT's contribution and nothing more - the word goes
	// on. Measured against bash rather than assumed: the first guess here was that
	// the whole word ended, and bash prints `xay`.
	EXPECT_EQ(expand("echo x$'a\\0b'y"), (std::vector<std::string>{"echo", "xay"}));
}

TEST_F(ExpanderTest, DollarSingleQuoteDropsTheBackslashOfAnUnrecognisedEscape) {
	// zsh's answer; bash keeps the backslash.
	EXPECT_EQ(expand("echo $'a\\qb'"), (std::vector<std::string>{"echo", "aqb"}));
	// A backslash-newline is not a line continuation in here either: it is an
	// unrecognised escape like any other, and the newline survives.
	EXPECT_EQ(expand("echo $'a\\\nb'"), (std::vector<std::string>{"echo", "a\nb"}));
	// `\u` and `\U` with no hex digit are a NUL, as `\x` is; bash keeps the text.
	const std::string nul(1, '\0');
	EXPECT_EQ(expand("echo $'\\u' $'\\uZ' $'\\U'"),
	          (std::vector<std::string>{"echo", nul, nul + "Z", nul}));
	install_sh();
	EXPECT_EQ(expand("echo $'\\u' $'\\uZ' $'\\U'"),
	          (std::vector<std::string>{"echo", "\\u", "\\uZ", "\\U"}));
}

// `\u` and `\U` (#430): a code point of up to four or eight hex digits, in
// UTF-8, as bash 5.3 and zsh 5.9 write it - RFC 2279's encoder in both, so a
// value past U+10FFFF has six bytes at most, and past 31 bits nothing. The
// digits are split from the `\u` in these literals only so no tool reading
// this file mistakes them for an escape of its own.
TEST_F(ExpanderTest, DollarSingleQuoteDecodesACodePoint) {
	using v = std::vector<std::string>;
	EXPECT_EQ(expand("echo $'\\u" "00e9' $'\\U" "0001F600' $'\\u" "41'"),
	          (v{"echo", "\xc3\xa9", "\xf0\x9f\x98\x80", "A"}));
	EXPECT_EQ(expand("echo $'\\u" "263a1' $'a\\u" "00e9b' $'\\U" "000000411'"),
	          (v{"echo", "\xe2\x98\xba" "1", "a\xc3\xa9" "b", "A1"}))
		<< "at most four digits, or eight";
	EXPECT_EQ(expand("echo $'\\U" "0010FFFF' $'\\U" "00110000' $'\\u" "d800'"),
	          (v{"echo", "\xf4\x8f\xbf\xbf", "\xf4\x90\x80\x80", "\xed\xa0\x80"}));
	EXPECT_EQ(expand("echo $'\\U" "7fffffff' $'a\\U" "ffffffffb'"),
	          (v{"echo", "\xfd\xbf\xbf\xbf\xbf\xbf", "ab"}))
		<< "six bytes at most; past 31 bits, nothing - bash's";
	EXPECT_EQ(expand("echo $'a\\u" "0000b'"), (v{"echo", std::string("a\0b", 3)})) << "zsh's";
	install_sh();
	EXPECT_EQ(expand("echo $'a\\u" "0000b'"), (v{"echo", "a"})) << "a NUL truncates";
	EXPECT_EQ(expand("echo $'\\u{41}'"), (v{"echo", "\\u{41}"})) << "no braced form";
}

TEST_F(ExpanderTest, DollarSingleQuoteIsAQuotingForm) {
	// Not field-split and not pathname-expanded, exactly like '...'. This needed
	// no new expand_context property and no new caller: the decoded bytes go
	// through append_quoted, which is where seg_single_quoted already sends its
	// interior, so both treatments fall out of reusing that path (#42, #54).
	params.separators = " \t\n";
	EXPECT_EQ(expand("echo $'a b'"), (std::vector<std::string>{"echo", "a b"}))
		<< "one field, though the decoded bytes hold an IFS blank";
	EXPECT_EQ(expand("echo $'a\\tb'"), (std::vector<std::string>{"echo", "a\tb"}))
		<< "and a DECODED separator does not split either - the interesting half";
	EXPECT_EQ(expand("echo $'*'"), (std::vector<std::string>{"echo", "*"}))
		<< "a decoded metacharacter is data, so no pathname expansion is attempted";
	EXPECT_EQ(expand("echo $'\\x2a'"), (std::vector<std::string>{"echo", "*"}));
	EXPECT_EQ(expand("echo x$'a\\nb'y"), (std::vector<std::string>{"echo", "xa\nby"}))
		<< "it joins the word around it rather than becoming a word of its own";
}

TEST_F(ExpanderTest, DollarSingleQuoteInAPatternKeepsItsQuoting) {
	// The pattern side of the same property: quoting inside a pattern is
	// TRANSLATED into backslash escapes rather than removed, so `$'*'` matches an
	// asterisk and nothing else. If the decoding lost the quoting this would
	// wildcard, and `case abc in $'*')` would match.
	EXPECT_EQ(patterns("case x in $'*') ;; esac"),
	          (std::vector<std::string>{"\\*"}));
	EXPECT_EQ(patterns("case x in $'\\x2a') ;; esac"),
	          (std::vector<std::string>{"\\*"}))
		<< "a metacharacter arriving from an ESCAPE is data too";
	EXPECT_EQ(patterns("case x in $'a\\tb') ;; esac"),
	          (std::vector<std::string>{"a\tb"}))
		<< "an ordinary decoded byte needs no escape and gets none";
	EXPECT_EQ(patterns("case x in $'a'*) ;; esac"),
	          (std::vector<std::string>{"a*"}))
		<< "an UNQUOTED metacharacter beside it still wildcards";
}

TEST_F(ExpanderTest, DollarSingleQuoteIsLiteralInsideDoubleQuotes) {
	// A single quote is an ordinary byte inside double quotes, so there is no
	// construct to recognise - `"$'a\nb'"` is seven literal bytes in bash and
	// zsh alike, and the same rule that makes `echo "it's"` print `it's`.
	EXPECT_EQ(expand("echo \"$'a\\nb'\""),
	          (std::vector<std::string>{"echo", "$'a\\nb'"}));
}

// --- POSIX 2.13.1's bracket rule at the field level (#204) -------------------

TEST_F(ExpanderTest, AnUnterminatedBracketIsAnOrdinaryCharacterInAField) {
	install_sh();  // POSIX's answer: zsh's badpattern makes `a[` an error
	// The word names itself, and - the point of #204 - reaches that answer without
	// a directory scan. `[ $i -lt 1 ]` is two such words per loop iteration.
	EXPECT_EQ(expand("echo ["), (std::vector<std::string>{"echo", "["}));
	EXPECT_EQ(expand("echo ]"), (std::vector<std::string>{"echo", "]"}));
	EXPECT_EQ(expand("echo [abc"), (std::vector<std::string>{"echo", "[abc"}));
	EXPECT_EQ(expand("echo a[b"), (std::vector<std::string>{"echo", "a[b"}));
	EXPECT_EQ(expand("echo []"), (std::vector<std::string>{"echo", "[]"}));
	EXPECT_EQ(expand("echo [ $i -lt 1 ]"),
	          (std::vector<std::string>{"echo", "[", "-lt", "1", "]"}));
}

TEST_F(ExpanderTest, QuotingABracketIsUnchangedByTheRule) {
	// `\[` and `"["` were literal before the rule and are literal after it - by a
	// different mechanism, which is why both spellings are pinned here: quoting
	// never sets the glob-eligible flag at all, so the rule is never consulted.
	EXPECT_EQ(expand("echo \\[a\\]"), (std::vector<std::string>{"echo", "[a]"}));
	EXPECT_EQ(expand("echo \"[a]\""), (std::vector<std::string>{"echo", "[a]"}));
	EXPECT_EQ(expand("echo '[a]'"), (std::vector<std::string>{"echo", "[a]"}));
}

TEST_F(ExpanderTest, ABracketExpressionMayBeASSEMBLEDFromSeveralSegments) {
	install_sh();  // POSIX's answer (#336, #337)
	// The reason the strict test lives at the WALK and not at the segment gate. A
	// segment test strict enough to reject `[a` on its own would refuse this word
	// pathname expansion entirely, and `[a]` is a perfectly good pattern once the
	// value of $x has arrived.
	lesh::testing::temp_path scratch;
	for (const char* name : {"a", "b"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}
	params.vars["x"] = "]";

	EXPECT_EQ(expand("echo " + scratch.file("[a$x")),
	          (std::vector<std::string>{"echo", scratch.file("a")}));
	// ...and the same word without the closing half is literal, in the same
	// directory, so this is the rule and not an unreachable scratch tree.
	EXPECT_EQ(expand("echo " + scratch.file("[a")),
	          (std::vector<std::string>{"echo", scratch.file("[a")}));
}

// --- quoting survives into pathname expansion (#210) -------------------------
//
// Every case here is a REAL file in a scratch directory, because the bug was
// invisible to a test that only inspected the field: the escape was removed at
// exactly the right moment for quote removal and one step too early for the
// walk, so the field was always right and only the set of files it selected was
// wrong. All ten spellings below were checked byte-for-byte against /bin/dash.

TEST_F(ExpanderTest, AnEscapedMetacharacterIsLiteralInAGlob) {
	// POSIX 2.13.1: a quoted or escaped metacharacter is an ordinary character.
	// The escape has to REACH the matcher for that to be true of a glob, and until
	// #210 it was removed with the rest of quote removal BEFORE the walk - so
	// `a\*b*` arrived as `a*b*` and the escaped asterisk wildcarded again.
	lesh::testing::temp_path scratch;
	for (const char* name : {"a*b", "aXb", "ab", "a[b]"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}
	const std::string a_star_b = scratch.file("a*b");

	// The UNESCAPED `*` at the end is what makes each word a pattern at all - an
	// escaped one is not a metacharacter, so `a\*b` on its own opens no directory.
	// The escaped one beside it must select the file literally called `a*b`, where
	// a live one would take `aXb` and `ab` as well.
	EXPECT_EQ(expand("echo " + scratch.file("a\\*b") + "*"),
	          (std::vector<std::string>{"echo", a_star_b}))
		<< "a backslash-escaped metacharacter";
	EXPECT_EQ(expand("echo \"" + scratch.file("a*b") + "\"*"),
	          (std::vector<std::string>{"echo", a_star_b}))
		<< "the same asterisk inside double quotes";
	EXPECT_EQ(expand("echo '" + scratch.file("a*") + "'*"),
	          (std::vector<std::string>{"echo", a_star_b}))
		<< "and inside single quotes";
	EXPECT_EQ(expand("echo " + scratch.file("a\\*[b]")),
	          (std::vector<std::string>{"echo", a_star_b}))
		<< "a bracket expression makes the word a pattern just as well";
	EXPECT_EQ(expand("echo " + scratch.file("a\\*[bc]")),
	          (std::vector<std::string>{"echo", a_star_b}))
		<< "the case from #210's report, where escape and metacharacter differ";

	// An escaped `[` is not a bracket expression, so `a\[b]` names `a[b]`.
	EXPECT_EQ(expand("echo " + scratch.file("a\\[b]") + "*"),
	          (std::vector<std::string>{"echo", scratch.file("a[b]")}));
	// A metacharacter quoted INSIDE a bracket expression is a member of the set,
	// which is what is_pattern_syntax being wider than the three metacharacters is
	// for: `[\*]` is the one-character set holding an asterisk.
	EXPECT_EQ(expand("echo " + scratch.file("a[\\*]b")),
	          (std::vector<std::string>{"echo", a_star_b}));
	EXPECT_EQ(expand("echo " + scratch.file("[a]Xb")),
	          (std::vector<std::string>{"echo", scratch.file("aXb")}))
		<< "the control: an unquoted bracket expression still wildcards";
}

TEST_F(ExpanderTest, AnUnmatchedGlobExpandsToTheQuoteRemovedWord) {
	// POSIX leaves an unmatched pattern UNCHANGED - and then quote removal runs on
	// it, so what comes out is the field and not the pattern the walk was given.
	// The escaped asterisk loses its backslash here even though the matcher needed
	// it a moment earlier, which is why the two forms are kept side by side rather
	// than one being unescaped back into the other.
	lesh::testing::temp_path scratch;
	EXPECT_EQ(expand("echo " + scratch.file("a\\*b") + "*"),
	          (std::vector<std::string>{"echo", scratch.file("a*b") + "*"}));
	EXPECT_EQ(expand("echo \"" + scratch.file("a*b") + "\"*"),
	          (std::vector<std::string>{"echo", scratch.file("a*b") + "*"}));
}

TEST_F(ExpanderTest, ABackslashFromAVALUEIsNotQuotingAndIsNotRemoved) {
	install_sh();  // POSIX's answer (#336, #337)
	// The reason the pattern form is a second buffer instead of the field escaped
	// in place. Both words below reach the matcher as `*\Q`; only one of the two
	// backslashes was ever quoting.
	//
	// A backslash the USER typed is quoting, and quote removal takes it out. One
	// that arrived in a VARIABLE'S VALUE was never quoting - POSIX removes only
	// what was in the original word - so it survives into the unmatched word, and
	// dash and bash both print it. One backslash in one buffer cannot say which of
	// the two it is, and unescaping the field at the end would have removed both.
	lesh::testing::temp_path scratch;
	{
		std::ofstream touch(scratch.file("aQ"));
		ASSERT_TRUE(touch.good());
	}
	params.vars["x"] = "\\Q";

	// Matching first, because the value's backslash IS a live pattern escape: the
	// pattern `*\Q` selects the file called `aQ`, exactly as `*\Q` typed out does.
	EXPECT_EQ(expand("echo " + scratch.file("*$x")),
	          (std::vector<std::string>{"echo", scratch.file("aQ")}));
	EXPECT_EQ(expand("echo " + scratch.file("*\\Q")),
	          (std::vector<std::string>{"echo", scratch.file("aQ")}));

	// ...and now the same two spellings where nothing matches. `"-"` is a quoted
	// byte, so the word has a pattern form of its own and the fallback is a real
	// choice rather than the same string twice.
	EXPECT_EQ(expand("echo " + scratch.file("*\"-\"$x")),
	          (std::vector<std::string>{"echo", scratch.file("*-\\Q")}))
		<< "the value's backslash is data and stays";
	EXPECT_EQ(expand("echo " + scratch.file("*\"-\"\\Q")),
	          (std::vector<std::string>{"echo", scratch.file("*-Q")}))
		<< "the typed one was quoting and goes";
}

TEST_F(ExpanderTest, QuotingStillSuppressesTheWalkEntirely) {
	// The pattern form exists for words that ARE patterns. A fully quoted
	// metacharacter never made the field glob-eligible in the first place, so the
	// escapes go into a buffer nobody reads and the field is unchanged - which is
	// what these assert, in a directory where a walk would have found something.
	lesh::testing::temp_path scratch;
	for (const char* name : {"a*b", "aXb"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}
	EXPECT_EQ(expand("echo \"" + scratch.file("a*b") + "\""),
	          (std::vector<std::string>{"echo", scratch.file("a*b")}));
	EXPECT_EQ(expand("echo " + scratch.file("a\\*b")),
	          (std::vector<std::string>{"echo", scratch.file("a*b")}));
	EXPECT_EQ(expand("echo " + scratch.file("a\\Xb")),
	          (std::vector<std::string>{"echo", scratch.file("aXb")}))
		<< "an escape before an ordinary byte is removed too, and opens nothing";
}

// --- ${x:offset:length} (#239) -------------------------------------------------
//
// Every expectation below was measured against zsh 5.9 and bash 5.3 on macOS;
// where they differ the test says which one lesh follows, and it is zsh.

namespace {

using fields_t = std::vector<std::string>;

class SubstringTest : public ExpanderTest {
protected:
	FakeVars vars;

	fields_t e(std::string_view src) {
		return expand(src, nullptr, nullptr, nullptr, &vars);
	}
	// Expands `src` and reports whether it was refused: a fatal error at
	// expansion_error, which is what stops a non-interactive shell.
	bool refused(std::string_view src) {
		expansion_status status = expansion_status::ok;
		bool fatal = false;
		std::ignore = expand(src, nullptr, &status, &fatal, &vars);
		return fatal && status == expansion_status::expansion_error;
	}
};

} // namespace

TEST_F(SubstringTest, TakesCharactersFromAnOffset) {
	params.vars["x"] = "abcdef";
	EXPECT_EQ(e("echo ${x:1}"), (fields_t{"echo", "bcdef"}));
	EXPECT_EQ(e("echo ${x:1:2}"), (fields_t{"echo", "bc"}));
	EXPECT_EQ(e("echo ${x:0}"), (fields_t{"echo", "abcdef"}));
	EXPECT_EQ(e("echo ${x::2}"), (fields_t{"echo", "ab"})) << "an empty offset is zero";
	EXPECT_EQ(e("echo ${x:3:100}"), (fields_t{"echo", "def"}));
	EXPECT_EQ(e("echo \"${x:2:0}\""), (fields_t{"echo", ""})) << "length zero";
	EXPECT_EQ(e("echo \"${x:6}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo \"${x:10}\""), (fields_t{"echo", ""})) << "past the end";
	EXPECT_EQ(e("echo ${x:1 :2 }"), (fields_t{"echo", "bc"})) << "blanks are arithmetic's";
	EXPECT_EQ(e("echo [${x:1:2}${x:3:1}]"), (fields_t{"echo", "[bcd]"}));
}

TEST_F(SubstringTest, ANegativeOffsetCountsFromTheEnd) {
	params.vars["x"] = "abcdef";
	EXPECT_EQ(e("echo ${x: -2}"), (fields_t{"echo", "ef"}));
	EXPECT_EQ(e("echo ${x:(-2)}"), (fields_t{"echo", "ef"}));
	EXPECT_EQ(e("echo ${x: -2:1}"), (fields_t{"echo", "e"}));
	EXPECT_EQ(e("echo ${x:-2}"), (fields_t{"echo", "abcdef"}))
		<< "`:-` is still the default-value operator, in both shells";
	EXPECT_EQ(e("echo ${unset:-2}"), (fields_t{"echo", "2"}));
	// zsh clamps an offset before the start to the start; bash substitutes
	// nothing. zsh is the parity target.
	EXPECT_EQ(e("echo ${x: -10}"), (fields_t{"echo", "abcdef"}));
	EXPECT_EQ(e("echo ${x: -10:2}"), (fields_t{"echo", "ab"}));
}

TEST_F(SubstringTest, ANegativeLengthCountsFromTheEnd) {
	params.vars["x"] = "abcdef";
	EXPECT_EQ(e("echo ${x:1:-2}"), (fields_t{"echo", "bcd"}));
	EXPECT_EQ(e("echo ${x: -3:-1}"), (fields_t{"echo", "de"}));
	EXPECT_EQ(e("echo ${x: -10:-1}"), (fields_t{"echo", "abcde"}));
	EXPECT_EQ(e("echo \"${x:5:-1}\""), (fields_t{"echo", ""})) << "end meets offset";
	// An end before the offset is an error in both shells.
	EXPECT_TRUE(refused("echo ${x:1:-10}"));
	EXPECT_TRUE(refused("echo ${x:4:-3}"));
	EXPECT_TRUE(refused("echo ${x:6:-1}"));
	EXPECT_TRUE(refused("echo ${x:10:-1}")) << "zsh: an offset past the end is not clamped first";
}

TEST_F(SubstringTest, OffsetAndLengthAreArithmetic) {
	params.vars["x"] = "abcdef";
	params.vars["n"] = "1";
	vars.values["i"] = 2;
	EXPECT_EQ(e("echo ${x:1+1:2*2}"), (fields_t{"echo", "cdef"}));
	EXPECT_EQ(e("echo ${x: i}"), (fields_t{"echo", "cdef"}));
	EXPECT_EQ(e("echo ${x:1: i}"), (fields_t{"echo", "bc"}));
	EXPECT_EQ(e("echo ${x:1+i}"), (fields_t{"echo", "def"}));
	EXPECT_EQ(e("echo ${x:_}"), (fields_t{"echo", "abcdef"})) << "`_` is no letter";
	EXPECT_EQ(e("echo ${x:$n:2}"), (fields_t{"echo", "bc"}));
	EXPECT_EQ(e("echo ${x:${n}:2}"), (fields_t{"echo", "bc"}));
	EXPECT_EQ(e("echo ${x:${z:-2}:2}"), (fields_t{"echo", "cd"}))
		<< "a colon inside a nested expansion does not end the offset";
	EXPECT_EQ(e("echo ${x:$((1?2:3))}"), (fields_t{"echo", "cdef"}));
	EXPECT_EQ(e("echo ${x:0x2}"), (fields_t{"echo", "cdef"}));
	EXPECT_EQ(e("echo \"${x:010}\""), (fields_t{"echo", ""})) << "octal eight";
	EXPECT_EQ(e("echo ${x:!1}"), (fields_t{"echo", "abcdef"}));
	EXPECT_EQ(e("echo ${x:~1}"), (fields_t{"echo", "ef"}));
	EXPECT_EQ(e("echo \"${x:1:$nothing}\""), (fields_t{"echo", ""}))
		<< "a length that EXPANDS to nothing is zero";
	EXPECT_EQ(e("echo ${x:$nothing:2}"), (fields_t{"echo", "ab"}));
	vars.values["k"] = 0;
	std::ignore = e("echo ${unset:(k+=1)}");
	EXPECT_EQ(vars.values["k"], 1) << "zsh evaluates the offset of an unset parameter too";
	EXPECT_TRUE(refused("echo ${x:1/0}"));
	EXPECT_TRUE(refused("echo ${x:1a}"));
}

TEST_F(SubstringTest, ALiteralOffsetNeedsNoArithmeticState) {
	// Completion's mode has no variables to evaluate against. A plain number does
	// not need any, and the fast path that answers it is the common case.
	params.vars["x"] = "abcdef";
	EXPECT_EQ(expand("echo ${x:1:2} ${x: -2}"), (fields_t{"echo", "bc", "ef"}));
	expansion_status status = expansion_status::ok;
	std::ignore = expand("echo ${x:i}", nullptr, &status);
	EXPECT_NE(status, expansion_status::ok);
	std::ignore = expand("echo ${x:1+1}", nullptr, &status);
	EXPECT_EQ(status, expansion_status::unsupported_construct);
}

TEST_F(SubstringTest, APlainNumberAgreesWithArithmeticPastTheLimit) {
	// The fast path reads the digits itself, and must answer what `$(( ))`
	// answers for the same text: an overlong literal saturates, and its negation
	// is -INT64_MAX (#239).
	params.vars["x"] = "abcdef";
	EXPECT_EQ(e("echo \"${x:99999999999999999999}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo \"${x:$((99999999999999999999))}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo ${x: -99999999999999999999}"), (fields_t{"echo", "abcdef"}));
	EXPECT_EQ(e("echo ${x:$((-99999999999999999999))}"), (fields_t{"echo", "abcdef"}));
	EXPECT_EQ(e("echo ${x:1:99999999999999999999}"), (fields_t{"echo", "bcdef"}));
	EXPECT_EQ(e("echo ${x: -9223372036854775807:2}"), (fields_t{"echo", "ab"}));
	EXPECT_TRUE(refused("echo ${x:1:-99999999999999999999}"));
	EXPECT_TRUE(refused("echo ${x:1:$((-99999999999999999999))}"));
	EXPECT_EQ(e("echo ${x: +2}"), (fields_t{"echo", "cdef"})) << "a unary plus";
}

TEST_F(SubstringTest, CountsCharactersNotBytes) {
	params.vars["m"] = "h\xC3\xA9llo";                                         // héllo
	EXPECT_EQ(e("echo ${m:1:3}"), (fields_t{"echo", "\xC3\xA9ll"}));
	EXPECT_EQ(e("echo ${m: -3}"), (fields_t{"echo", "llo"}));
	EXPECT_EQ(e("echo ${m:0:2}"), (fields_t{"echo", "h\xC3\xA9"}));
	params.vars["j"] = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xAD";  // 日本語テキ
	EXPECT_EQ(e("echo ${j:2:2}"), (fields_t{"echo", "\xE8\xAA\x9E\xE3\x83\x86"}));
	EXPECT_EQ(e("echo ${j: -1}"), (fields_t{"echo", "\xE3\x82\xAD"}));
	params.vars["c"] = "e\xCC\x81x";
	EXPECT_EQ(e("echo ${c:1:1}"), (fields_t{"echo", "\xCC\x81"})) << "code points";
	params.vars["bad"] = "\xFF\xFE" "ab";
	EXPECT_EQ(e("echo ${bad:1:2}"), (fields_t{"echo", "\xFE" "a"})) << "a bad byte is one";
}

TEST_F(SubstringTest, UnsetAndEmptyAreEmpty) {
	params.vars["empty"] = "";
	EXPECT_EQ(e("echo \"${unset:1:2}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo \"${empty:1:2}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo ${unset:1:2}"), (fields_t{"echo"})) << "unquoted, no field at all";
}

TEST_F(SubstringTest, TheResultIsSplitUnquotedAndKeptWholeQuoted) {
	install_sh();  // POSIX's answer (#336, #337)
	params.vars["x"] = "a b  c";
	EXPECT_EQ(e("echo ${x:0:5}"), (fields_t{"echo", "a", "b"}));
	EXPECT_EQ(e("echo \"${x:0:5}\""), (fields_t{"echo", "a b  "}));
	EXPECT_EQ(e("echo \"<${x:2}>\""), (fields_t{"echo", "<b  c>"}));
}

TEST_F(SubstringTest, SlicesThePositionalParameters) {
	params.args = {"a", "b", "c", "d", "e"};
	EXPECT_EQ(e("printf \"${@:2:2}\""), (fields_t{"printf", "b", "c"}));
	EXPECT_EQ(e("printf \"${*:2:2}\""), (fields_t{"printf", "b c"}));
	EXPECT_EQ(e("printf ${@:2:2}"), (fields_t{"printf", "b", "c"}));
	EXPECT_EQ(e("printf \"${@:2}\""), (fields_t{"printf", "b", "c", "d", "e"}));
	EXPECT_EQ(e("printf \"${@: -2}\""), (fields_t{"printf", "d", "e"}));
	EXPECT_EQ(e("printf \"${@: -2:1}\""), (fields_t{"printf", "d"}));
	EXPECT_EQ(e("printf \"x${@:2:2}y\""), (fields_t{"printf", "xb", "cy"}));
	// Offset zero is $0 in both shells.
	EXPECT_EQ(e("printf \"${@:0:2}\""), (fields_t{"printf", "lesh", "a"}));
	EXPECT_EQ(e("printf \"${*:0}\""), (fields_t{"printf", "lesh a b c d e"}));
	// zsh takes a negative length from the end and clamps a negative offset; bash
	// refuses the first and substitutes nothing for the second.
	EXPECT_EQ(e("printf \"${@:1:-1}\""), (fields_t{"printf", "a", "b", "c", "d"}));
	EXPECT_EQ(e("printf \"${@:0:-1}\""), (fields_t{"printf", "lesh", "a", "b", "c", "d"}));
	EXPECT_EQ(e("printf \"${@: -7}\""), (fields_t{"printf", "a", "b", "c", "d", "e"}));
	EXPECT_EQ(e("printf \"${@:5:-1}\""), (fields_t{"printf"}));
	EXPECT_TRUE(refused("printf \"${@:7:-1}\""));
	EXPECT_TRUE(refused("printf \"${@:2:-9}\""));
	// Nothing selected is zero fields for "$@" and one empty one for "$*".
	EXPECT_EQ(e("printf \"${@:7}\" z"), (fields_t{"printf", "z"}));
	EXPECT_EQ(e("printf \"${@:2:0}\" z"), (fields_t{"printf", "z"}));
	EXPECT_EQ(e("printf \"${*:7}\" z"), (fields_t{"printf", "", "z"}));
	params.separators = "-";
	EXPECT_EQ(e("printf \"${*:2:2}\""), (fields_t{"printf", "b-c"}));
}

TEST_F(SubstringTest, SlicesOnePositionalParameter) {
	params.args = {"abcdef"};
	EXPECT_EQ(e("echo ${1:2:2}"), (fields_t{"echo", "cd"}));
}

TEST_F(SubstringTest, ShapesZshReadsAsModifiersAreRefused) {
	// A letter straight after the colon is a zsh modifier (#372) - `${x:h}` is a
	// dirname - so one zsh does not know is refused, as zsh refuses it, rather
	// than read as bash's arithmetic on a variable.
	params.vars["x"] = "abcdef";
	vars.values["i"] = 2;
	EXPECT_TRUE(refused("echo ${x:i}"));
	EXPECT_TRUE(refused("echo ${x:1:i}"));
	// And the shapes zsh rejects outright.
	EXPECT_TRUE(refused("echo ${x:}"));
	EXPECT_TRUE(refused("echo ${x:2:}")) << "bash reads an empty length as zero";
	EXPECT_TRUE(refused("echo ${x:1:2:3}"));
	EXPECT_TRUE(refused("echo ${x:1::}"));
}

TEST_F(SubstringTest, UnderTheShPresetEveryModifierIsRefused) {
	// dash calls `${x:h}` a bad substitution and bash reads arithmetic; lesh's
	// sh, ksh and bash presets refuse it rather than guess either way.
	install_sh();
	params.vars["x"] = "/a/b";
	EXPECT_TRUE(refused("echo ${x:h}"));
	EXPECT_TRUE(refused("echo ${x:1:h}"));
	EXPECT_EQ(e("echo $x:h"), (fields_t{"echo", "/a/b:h"})) << "unbraced, it is text";
}

// Every modifier lesh does not implement is a "bad substitution", never the
// whole value and never an empty one. Before #239 each of these substituted one
// or the other at status zero.
TEST_F(SubstringTest, AnUnsupportedModifierIsABadSubstitution) {
	params.vars["x"] = "abcdef";
	params.vars["y"] = "x";
	params.args = {"a"};
	for (const char* form :
	     {"${x^^}", "${x^}", "${x,,}", "${x,}", "${x~}",
	      "${x@Q}", "${!y}", "${x!}", "${x.y}", "${x;}", "${x }", "${ x}", "${=}",
	      "${1a}", "${}", "${x*}"}) {
		const std::string src = std::string("echo ") + form;
		EXPECT_TRUE(refused(src)) << form;
	}
}

// zsh's subscripts on a positional parameter (#347).
TEST_F(SubstringTest, APositionalParameterTakesASubscript) {
	params.args = {"abc"};
	EXPECT_EQ(e("echo ${1[1]} ${1[2,3]}"), (fields_t{"echo", "a", "bc"}));
}

// bash's case modification (#429): bash's preset only. Every expectation was
// measured against bash 5.3 under a UTF-8 locale; zsh 5.9 and dash call each
// form a bad substitution, and so do the lesh and sh presets.
TEST_F(SubstringTest, CaseModificationIsBashsAndOnlyBashs) {
	params.vars["x"] = "hello World";
	for (const char* form : {"${x^^}", "${x^}", "${x,,}", "${x,}", "${x~~}", "${x~}", "${x^^[lo]}"}) {
		const std::string src = std::string("echo ") + form;
		EXPECT_TRUE(refused(src)) << "lesh: " << form;
	}
	install_sh();
	EXPECT_TRUE(refused("echo ${x^^}")) << "sh";
	options = zsh_opt::option_flags{zsh_opt::preset_flags(emulation::bash)};
	EXPECT_EQ(e("echo ${x^^} ${x,,} ${x^} ${x,} ${x~~} ${x~}"),
	          (fields_t{"echo", "HELLO", "WORLD", "hello", "world", "Hello", "World", "hello",
	                    "World", "HELLO", "wORLD", "Hello", "World"}));
}

TEST_F(SubstringTest, CaseModificationMatchesOneCharacterAtATime) {
	options = zsh_opt::option_flags{zsh_opt::preset_flags(emulation::bash)};
	params.vars["x"] = "hello World";
	params.vars["p"] = "l";
	params.vars["y"] = "ab";
	EXPECT_EQ(e("echo \"${x^^[lo]}\" \"${x,,[W]}\" \"${x^[h]}\" \"${x^[e]}\""),
	          (fields_t{"echo", "heLLO WOrLd", "hello world", "Hello World", "hello World"}))
		<< "the single operators look at the first character only";
	EXPECT_EQ(e("echo \"${x^^?}\" \"${x^^*}\" \"${x^^ll}\" \"${x~~[a-h]}\" \"${x^^$p}\""),
	          (fields_t{"echo", "HELLO WORLD", "HELLO WORLD", "hello World", "HEllo WorlD",
	                    "heLLo WorLd"}));
	EXPECT_EQ(e("echo ${y^^\"a\"} ${y^^[!a]} ${y^^\\b}"), (fields_t{"echo", "Ab", "aB", "aB"}))
		<< "a quoted pattern character is itself";
}

TEST_F(SubstringTest, CaseModificationMapsBeyondAscii) {
	options = zsh_opt::option_flags{zsh_opt::preset_flags(emulation::bash)};
	params.vars["x"] = "ünï Δέλτα";
	params.vars["s"] = "ÿß";
	params.vars["h"] = "héllo";
	EXPECT_EQ(e("echo \"${x^^}\" \"${x~~}\" \"${x^}\" ${s^^}"),
	          (fields_t{"echo", "ÜNÏ ΔΈΛΤΑ", "ÜNÏ δΈΛΤΑ", "Ünï Δέλτα", "Ÿß"}))
		<< "Unicode's simple mapping: ß has no one-character upper case";
	EXPECT_EQ(e("echo ${h^^[é]} ${h^^[[:alpha:]]} ${h^^?}"),
	          (fields_t{"echo", "hÉllo", "HÉLLO", "HÉLLO"}))
		<< "a pattern character is a code point, not a byte";
}

TEST_F(SubstringTest, CaseModificationOnArgumentsAndAnUnsetName) {
	options = zsh_opt::option_flags{zsh_opt::preset_flags(emulation::bash)};
	params.args = {"abc", "dEf"};
	params.separators = " \t\n";
	EXPECT_EQ(e("echo \"${@^^}\" \"${*^}\" ${*~~}"),
	          (fields_t{"echo", "ABC", "DEF", "Abc DEf", "ABC", "DeF"}))
		<< "each argument on its own, then \"${*^}\" joined";
	EXPECT_EQ(e("echo \"[${unset^^}]\""), (fields_t{"echo", "[]"}));
}

TEST_F(SubstringTest, TheOperatorsAroundItAreUntouched) {
	params.vars["x"] = "abcdef";
	params.args = {"a", "b"};
	EXPECT_EQ(e("echo ${x:+2:2} ${x:-2} ${x:=q} ${x:?m}"),
	          (fields_t{"echo", "2:2", "abcdef", "abcdef", "abcdef"}));
	EXPECT_EQ(e("echo ${#:-y} ${#x} ${x#a} ${x%f} ${10-ten}"),
	          (fields_t{"echo", "2", "6", "bcdef", "abcde", "ten"}));
}

// --- pattern substitution: ${x/pat/rep} and its anchored forms (#240) --------
//
// Every expectation was measured against zsh 5.9 and bash 5.3 on macOS. Where
// they differ the test names the shell lesh follows - zsh, unless the comment
// says why not.

namespace {

// zsh's per-expansion switches (#351), in the lesh preset: `=` splits as
// shwordsplit would, `~` makes the value a pattern as globsubst would, and a
// doubled one turns its option off.
TEST_F(SubstringTest, TheEqualsSwitchSplitsOneExpansion) {
	params.vars["v"] = "a b  c";
	params.args = {"x y", "", "z"};
	EXPECT_EQ(e("echo ${=v} $=v $v"), (fields_t{"echo", "a", "b", "c", "a", "b", "c", "a b  c"}));
	EXPECT_EQ(e("echo p${=v}q"), (fields_t{"echo", "pa", "b", "cq"}));
	EXPECT_EQ(e("echo ${=u:-1 2} ${=v:+3 4}"), (fields_t{"echo", "1", "2", "3", "4"}));
	EXPECT_EQ(e("echo ${=1} $=@"), (fields_t{"echo", "x", "y", "x", "y", "z"}));
	EXPECT_EQ(e("echo ${=v#a} ${=#v}"), (fields_t{"echo", "b", "c", "6"}));
	// Inside double quotes it still splits, and a separator at either end
	// leaves an empty field there.
	params.vars["w"] = " a b ";
	EXPECT_EQ(e("echo \"${=w}\" \"x$=v\""), (fields_t{"echo", "", "a", "b", "", "xa", "b", "c"}));
	EXPECT_EQ(e("echo \"${=u}\""), (fields_t{"echo", ""}));
	// The doubled switch turns shwordsplit off for the one expansion.
	install_sh();
	EXPECT_EQ(e("echo ${==v} $v"), (fields_t{"echo", "a b  c", "a", "b", "c"}));
}

TEST_F(SubstringTest, TheTildeSwitchMakesTheValueAPattern) {
	params.vars["p"] = "x*";
	params.vars["s"] = "xyz";
	EXPECT_EQ(e("echo ${s##${~p}} ${s#$~p} ${s##$p}"), (fields_t{"echo", "yz", "xyz"}));
	EXPECT_EQ(patterns("case a in ${~p}|$~p|$p|\"$~p\") ;; esac"),
	          (fields_t{"x*", "x*", "x\\*", "x\\*"}));
	install_sh();  // globsubst off for one expansion: data again
	EXPECT_EQ(patterns("case a in ${~~p}|$p) ;; esac"), (fields_t{"x\\*", "x*"}));
}

TEST_F(SubstringTest, AnUnbracedSwitchIsTextWherePosixIdentifiersIs) {
	params.vars["v"] = "a b";
	install_sh();
	EXPECT_EQ(e("echo $=v $~v $="), (fields_t{"echo", "$=v", "$~v", "$="}));
}

class PatternSubstitutionTest : public SubstringTest {};

} // namespace

TEST_F(PatternSubstitutionTest, FirstAllAndAnchored) {
	params.vars["x"] = "hello";
	EXPECT_EQ(e("echo ${x/l/L}"), (fields_t{"echo", "heLlo"}));
	EXPECT_EQ(e("echo ${x//l/L}"), (fields_t{"echo", "heLLo"}));
	EXPECT_EQ(e("echo ${x/#h/H}"), (fields_t{"echo", "Hello"}));
	EXPECT_EQ(e("echo ${x/#e/E}"), (fields_t{"echo", "hello"}));
	EXPECT_EQ(e("echo ${x/%o/O}"), (fields_t{"echo", "hellO"}));
	EXPECT_EQ(e("echo ${x/%l/L}"), (fields_t{"echo", "hello"}));
	EXPECT_EQ(e("echo ${x//l/LL}"), (fields_t{"echo", "heLLLLo"}));
	EXPECT_EQ(e("echo ${x/z/Z}"), (fields_t{"echo", "hello"}));
	params.vars["a"] = "aaa";
	EXPECT_EQ(e("echo ${a//a/aa}"), (fields_t{"echo", "aaaaaa"})) << "no rescan of the replacement";
	EXPECT_EQ(e("echo ${a//aa/b}"), (fields_t{"echo", "ba"}));
	params.vars["c"] = "abcabc";
	EXPECT_EQ(e("echo ${c/%c/X} ${c/#abc/X}"), (fields_t{"echo", "abcabX", "Xabc"}));
}

TEST_F(PatternSubstitutionTest, AnOmittedOrEmptyReplacementDeletes) {
	params.vars["x"] = "hello";
	EXPECT_EQ(e("echo ${x/l} ${x//l} ${x/l/} ${x/lo/}"),
	          (fields_t{"echo", "helo", "heo", "helo", "hel"}));
	EXPECT_EQ(e("echo ${x/} ${x//} ${x/#} ${x/%}"),
	          (fields_t{"echo", "hello", "hello", "hello", "hello"}));
	params.vars["s"] = "x";
	EXPECT_EQ(e("echo \"${s/#x/}\""), (fields_t{"echo", ""}));
}

TEST_F(PatternSubstitutionTest, TheMatchIsTheLongestAtTheLeftmostPosition) {
	params.vars["x"] = "hello";
	EXPECT_EQ(e("echo ${x/l*/X} ${x//l*/X} ${x/e*l/X} ${x//*l/X}"),
	          (fields_t{"echo", "heX", "heX", "hXo", "Xo"}));
	EXPECT_EQ(e("echo ${x//?/.} ${x//l?/X} ${x//[el]*/X} ${x/h*o/X}"),
	          (fields_t{"echo", ".....", "heXo", "hX", "X"}));
	params.vars["c"] = "abcabc";
	EXPECT_EQ(e("echo ${c/a*b/X} ${c//a*c/X} ${c//b?/X} ${c//[ab]/.} ${c//[!a]/.}"),
	          (fields_t{"echo", "Xc", "X", "aXaX", "..c..c", "a..a.."}));
	params.vars["abab"] = "abab";
	EXPECT_EQ(e("echo ${abab/%b*/X} ${abab/#*b/X} ${abab/%a*/X}"),
	          (fields_t{"echo", "aX", "X", "X"}));
	params.vars["y"] = "abc";
	EXPECT_EQ(e("echo ${y//*/X} ${y//c*/X} ${y//*c/X} ${y//[a-b]/}"),
	          (fields_t{"echo", "X", "abX", "X", "c"}));
}

TEST_F(PatternSubstitutionTest, AnEmptyPatternMatchesBeforeEachCharacter) {
	// zsh. bash substitutes nothing for an empty pattern.
	params.vars["x"] = "abc";
	params.vars["empty"] = "";
	EXPECT_EQ(e("echo ${x///X}"), (fields_t{"echo", "XaXbXc"})) << "never at the very end";
	EXPECT_EQ(e("echo ${x/$empty/X}"), (fields_t{"echo", "Xabc"}));
	EXPECT_EQ(e("echo ${x//$empty/X}"), (fields_t{"echo", "XaXbXc"}));
	EXPECT_EQ(e("echo ${x/\"\"/X}"), (fields_t{"echo", "Xabc"}));
	EXPECT_EQ(e("echo ${x/#/X} ${x/%/X}"), (fields_t{"echo", "Xabc", "abcX"}));
	EXPECT_EQ(e("echo ${empty///X} ${empty//*/X} ${empty/#/X} ${empty/%/X}"),
	          (fields_t{"echo", "X", "X", "X", "X"}));
}

TEST_F(PatternSubstitutionTest, ZshAnchorsAfterTheDoubledSlashAndAnchorsBothEnds) {
	// zsh reads `#`, `%` and `#%` after `//` as anchors too; bash reads them as
	// part of the pattern. `#%` and `${x:/pat/rep}` match the whole value (zsh;
	// bash has neither).
	params.vars["x"] = "abab";
	EXPECT_EQ(e("echo ${x//#a/X} ${x//%b/X}"), (fields_t{"echo", "Xbab", "abaX"}));
	params.vars["h"] = "a#b";
	EXPECT_EQ(e("echo ${h//#/X}"), (fields_t{"echo", "Xa#b"}));
	params.vars["y"] = "abc";
	EXPECT_EQ(e("echo ${y/#%abc/X} ${y/#%b/X} ${y//#%abc/X} ${y/#%/X}"),
	          (fields_t{"echo", "X", "abc", "X", "abc"}));
	EXPECT_EQ(e("echo ${y:/abc/X} ${y:/b/X} ${y:/a*/X}"), (fields_t{"echo", "X", "abc", "X"}));
	params.vars["empty"] = "";
	EXPECT_EQ(e("echo ${empty/#%/X}"), (fields_t{"echo", "X"}));
	// Only the FIRST byte after the operator can be an anchor - both shells.
	params.vars["p"] = "a%c";
	EXPECT_EQ(e("echo ${p/%#c/X} ${p/'%'c/X}"), (fields_t{"echo", "a%c", "aX"}));
	params.vars["q"] = "#c";
	EXPECT_EQ(e("echo ${q/#\\#/X} ${q/'#'/X}"), (fields_t{"echo", "Xc", "Xc"}));
}

TEST_F(PatternSubstitutionTest, TheSeparatorIsTheFirstUnquotedSlash) {
	params.vars["x"] = "a/b/c";
	EXPECT_EQ(e("echo ${x//\\//X} ${x/\\//}"), (fields_t{"echo", "aXbXc", "ab/c"}));
	// bash. zsh splits at a quoted slash too, which leaves an unterminated quote
	// in the pattern - lesh's lexer has already balanced it.
	EXPECT_EQ(e("echo ${x//'/'/X} ${x//\"/\"/X}"), (fields_t{"echo", "aXbXc", "aXbXc"}));
	// A bracket does not hide a slash, in either shell: the pattern is `[`.
	params.vars["b"] = "a[/]c";
	EXPECT_EQ(e("echo ${b/[/]/X}"), (fields_t{"echo", "a]/X/]c"}));
	params.vars["y"] = "abc";
	EXPECT_EQ(e("echo ${y/b/a/b} ${y/b//} ${y/b/\\/}"), (fields_t{"echo", "aa/bc", "a/c", "a/c"}));
	EXPECT_EQ(e("echo ${y/${y:1:1}/E} ${y/${y:2}/X}"), (fields_t{"echo", "aEc", "abX"}))
		<< "a slash inside a nested expansion is the nested one's";
	params.vars["br"] = "a}c";
	EXPECT_EQ(e("echo ${br/\\}/X} ${y/b/\\}} ${y/b/\"}\"}"), (fields_t{"echo", "aXc", "a}c", "a}c"}));
}

TEST_F(PatternSubstitutionTest, QuotedPatternCharactersAreLiteral) {
	install_sh();  // POSIX's answer (#336, #337)
	params.vars["s"] = "a*b";
	EXPECT_EQ(e("echo ${s/'*'/X} ${s/\\*/X} \"${s/\"*\"/X}\""),
	          (fields_t{"echo", "aXb", "aXb", "aXb"}));
	params.vars["x"] = "abc";
	params.vars["p"] = "b*";
	// An unquoted expansion in the pattern is a pattern, as it is for ${x#pat}
	// (POSIX, bash and zsh under `emulate sh`; native zsh has GLOB_SUBST off).
	EXPECT_EQ(e("echo ${x/$p/X} ${x/\"$p\"/X}"), (fields_t{"echo", "aX", "abc"}));
	params.vars["t"] = "ab*c";
	EXPECT_EQ(e("echo ${t/\"$p\"/X}"), (fields_t{"echo", "aXc"}));
	params.vars["bs"] = "a\\b";
	EXPECT_EQ(e("echo ${bs/\\\\/X} ${bs/'\\'/X}"), (fields_t{"echo", "aXb", "aXb"}));
	params.vars["q"] = "a?c";
	EXPECT_EQ(e("echo ${q/\"?\"/X} ${x/?/X}"), (fields_t{"echo", "aXc", "Xbc"}));
	params.vars["u"] = "a[c";
	EXPECT_EQ(e("echo ${u/[/X} ${u/[c/X} ${x/[/X}"), (fields_t{"echo", "aXc", "aX", "abc"}))
		<< "an unclosed bracket is literal, as everywhere else in lesh (bash; zsh: bad pattern)";
}

TEST_F(PatternSubstitutionTest, TheReplacementIsAWordAndAmpersandIsLiteral) {
	params.vars["x"] = "abc";
	// `&` is the matched text in bash 5.2+ (patsub_replacement); zsh has no such
	// thing, and lesh follows zsh.
	EXPECT_EQ(e("echo ${x/b/&} ${x/b/\\&} ${x/b/\"&\"} ${x/b*/[&]}"),
	          (fields_t{"echo", "a&c", "a&c", "a&c", "a[&]"}));
	EXPECT_EQ(e("echo ${x//?/&&}"), (fields_t{"echo", "&&&&&&"}));
	EXPECT_EQ(e("echo ${x/b/'q'} ${x/b/\\a} ${x/b/\\\\} ${x/b/\\$}"),
	          (fields_t{"echo", "aqc", "aac", "a\\c", "a$c"}));
	EXPECT_EQ(e("echo ${x/b/${x}} ${x/b/$nothing}"), (fields_t{"echo", "aabcc", "ac"}));
	params.vars["h"] = "hello";
	EXPECT_EQ(e("echo ${h/l/${h/e/E}}"), (fields_t{"echo", "hehEllolo"}));
	params.vars["r"] = "[$r&]";
	EXPECT_EQ(e("echo \"${x/b/$r}\""), (fields_t{"echo", "a[$r&]c"}));
	// Inside double quotes the replacement reads as `${x-word}` does there: a
	// single quote is a byte and `\/` keeps its backslash (zsh; bash removes both).
	EXPECT_EQ(e("echo \"${x/b/'q'}\" \"${x/b/\\/}\" \"${x/b/\\x}\" \"${x/b/\\}}\""),
	          (fields_t{"echo", "a'q'c", "a\\/c", "a\\xc", "a}c"}));
}

TEST_F(PatternSubstitutionTest, ATildeInTheReplacementIsAHome) {
	params.vars["x"] = "abc";
	EXPECT_EQ(e("echo ${x/b/~} ${x/a/~}"), (fields_t{"echo", "a/home/testerc", "/home/testerbc"}));
	EXPECT_EQ(e("echo \"${x/b/~}\""), (fields_t{"echo", "a~c"})) << "zsh; bash expands it";
}

TEST_F(PatternSubstitutionTest, TheResultIsSplitUnquotedAndKeptWholeQuoted) {
	install_sh();  // POSIX's answer (#336, #337)
	// lesh splits an unquoted result as it does every other expansion's - bash's
	// reading; zsh does not split at all.
	params.vars["x"] = "abc";
	EXPECT_EQ(e("echo ${x/b/ }"), (fields_t{"echo", "a", "c"}));
	EXPECT_EQ(e("echo ${x/b/\"1 2\"}"), (fields_t{"echo", "a1", "2c"}));
	EXPECT_EQ(e("echo \"${x/b/1 2}\""), (fields_t{"echo", "a1 2c"}));
	params.vars["s"] = "a b c";
	EXPECT_EQ(e("echo ${s// /_}"), (fields_t{"echo", "a_b_c"}));
	EXPECT_EQ(e("echo [${s/b/}]"), (fields_t{"echo", "[a", "c]"}));
}

TEST_F(PatternSubstitutionTest, AnUnsetParameterIsEmpty) {
	// zsh substitutes into the empty string; bash substitutes nothing at all.
	EXPECT_EQ(e("echo \"${u/a/b}\""), (fields_t{"echo", ""}));
	EXPECT_EQ(e("echo ${u/a/b}"), (fields_t{"echo"}));
	EXPECT_EQ(e("echo ${u/#/b} ${u//*/b} ${u/%/b}"), (fields_t{"echo", "b", "b", "b"}));
}

TEST_F(PatternSubstitutionTest, CharactersNotBytes) {
	params.vars["m"] = "h\xC3\xA9llo";  // héllo
	EXPECT_EQ(e("echo ${m//?/.}"), (fields_t{"echo", "....."}));
	EXPECT_EQ(e("echo ${m/\xC3\xA9/e}"), (fields_t{"echo", "hello"}));
	EXPECT_EQ(e("echo ${m/h?/X}"), (fields_t{"echo", "Xllo"}));
	EXPECT_EQ(e("echo ${m//[\xC3\xA0-\xC3\xBF]/X}"), (fields_t{"echo", "hXllo"}));
	EXPECT_EQ(e("echo ${m//l/\xC5\x82}"), (fields_t{"echo", "h\xC3\xA9\xC5\x82\xC5\x82o"}));
	params.vars["j"] = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";  // 日本語
	EXPECT_EQ(e("echo ${j//\xE6\x9C\xAC/X}"), (fields_t{"echo", "\xE6\x97\xA5X\xE8\xAA\x9E"}));
	EXPECT_EQ(e("echo ${j/#?/X}"), (fields_t{"echo", "X\xE6\x9C\xAC\xE8\xAA\x9E"}));
	EXPECT_EQ(e("echo ${j/%?/X}"), (fields_t{"echo", "\xE6\x97\xA5\xE6\x9C\xAC" "X"}));
	EXPECT_EQ(e("echo ${j//[\xE6\x9C\xAC\xE8\xAA\x9E]/X}"), (fields_t{"echo", "\xE6\x97\xA5XX"}));
	EXPECT_EQ(e("echo ${j///.}"), (fields_t{"echo", ".\xE6\x97\xA5.\xE6\x9C\xAC.\xE8\xAA\x9E"}));
	params.vars["bad"] = "a\xE9" "b";
	EXPECT_EQ(e("echo ${bad//?/.} ${bad/a?/X}"), (fields_t{"echo", "...", "Xb"}));
	params.vars["tail"] = "ab\xE3\x81";
	// An unfinished sequence at the end is ONE character, #238's rule for every
	// caller of the matcher. zsh counts it as one for ${#x} but lets `?` take its
	// bytes one at a time, so it and bash print `....` here.
	EXPECT_EQ(e("echo ${tail//?/.}"), (fields_t{"echo", "..."}));
}

TEST_F(PatternSubstitutionTest, EachPositionalParameterOnItsOwn) {
	install_sh();  // POSIX's answer (#336, #337)
	params.args = {"ab", "cb", "d b"};
	EXPECT_EQ(e("printf \"${@/b/X}\""), (fields_t{"printf", "aX", "cX", "d X"}));
	EXPECT_EQ(e("printf ${@/b/X}"), (fields_t{"printf", "aX", "cX", "d", "X"}));
	EXPECT_EQ(e("printf ${*/b/X}"), (fields_t{"printf", "aX", "cX", "d", "X"}));
	EXPECT_EQ(e("printf \"${*//b/X}\""), (fields_t{"printf", "aX cX d X"}));
	EXPECT_EQ(e("printf \"x${@/b/X}y\""), (fields_t{"printf", "xaX", "cX", "d Xy"}));
	// "${*...}" is ONE value, and zsh substitutes into it after joining; bash
	// substitutes each parameter first. lesh follows zsh, as ${*#pat} already did.
	EXPECT_EQ(e("printf \"${*/b/X}\""), (fields_t{"printf", "aX cb d b"}));
	EXPECT_EQ(e("printf \"${*/%b/X}\""), (fields_t{"printf", "ab cb d X"}));
	EXPECT_EQ(e("printf \"${*/#a/X}\""), (fields_t{"printf", "Xb cb d b"}));
	params.args = {"ab", "", "cb"};
	EXPECT_EQ(e("printf \"${@/b/X}\""), (fields_t{"printf", "aX", "", "cX"}));
	EXPECT_EQ(e("printf \"${@/#/X}\""), (fields_t{"printf", "Xab", "X", "Xcb"}));
	params.args = {};
	EXPECT_EQ(e("printf \"${@/b/X}\" z"), (fields_t{"printf", "z"}));
	params.args = {"ab", "cb"};
	params.separators = "-";
	EXPECT_EQ(e("printf \"${*/b/X}\""), (fields_t{"printf", "aX-cb"}));
	params.args = {"abc"};
	params.separators = " \t\n";
	EXPECT_EQ(e("echo ${1/b/X}"), (fields_t{"echo", "aXc"}));
	EXPECT_EQ(e("printf \"${@/b/1 2}\""), (fields_t{"printf", "a1 2c"}));
	EXPECT_EQ(e("printf ${@/b/1 2}"), (fields_t{"printf", "a1", "2c"}));
}

TEST_F(PatternSubstitutionTest, AssignmentsJoinWhatTheyCannotKeepApart) {
	params.args = {"ab", "cb", "d b"};
	// zsh: `y=${*/...}` and `y="${@/...}"` substitute each parameter, while
	// `y="${*/...}"` substitutes into the joined value.
	EXPECT_EQ(value("${*/b/X}", value_context::assignment), "aX cX d X");
	EXPECT_EQ(value("${@/b/X}", value_context::assignment), "aX cX d X");
	EXPECT_EQ(value("\"${@/b/X}\"", value_context::assignment), "aX cX d X");
	EXPECT_EQ(value("\"${*/b/X}\"", value_context::assignment), "aX cb d b");
	params.vars["x"] = "abc";
	EXPECT_EQ(value("${x/b/'q'}", value_context::assignment), "aqc");
	EXPECT_EQ(value("${x/b/~}", value_context::assignment), "a/home/testerc");
}

// --- trims on the positional parameters: ${@#pat} and its kin (#244) ---------

class ExpanderTrimArgumentsTest : public SubstringTest {};

// bash 5.3 and zsh 5.9 agree: "${@#?}" trims each parameter into a field of its
// own, and unquoted ${@...} and ${*...} trim each one and then split.
TEST_F(ExpanderTrimArgumentsTest, EachPositionalParameterOnItsOwn) {
	install_sh();  // POSIX's answer (#336, #337)
	params.args = {"ab", "cb"};
	EXPECT_EQ(e("printf \"${@#?}\""), (fields_t{"printf", "b", "b"}));
	EXPECT_EQ(e("printf \"${@##*a}\""), (fields_t{"printf", "b", "cb"}));
	EXPECT_EQ(e("printf \"${@%b}\""), (fields_t{"printf", "a", "c"}));
	EXPECT_EQ(e("printf \"${@%%?*}\""), (fields_t{"printf", "", ""}));
	EXPECT_EQ(e("printf \"${@#}\""), (fields_t{"printf", "ab", "cb"}));
	EXPECT_EQ(e("printf \"x${@#?}y\""), (fields_t{"printf", "xb", "by"}));
	EXPECT_EQ(e("printf ${*#?}"), (fields_t{"printf", "b", "b"}));
	params.args = {"a.b.c", "d.e"};
	EXPECT_EQ(e("printf ${*%%.*}"), (fields_t{"printf", "a", "d"}));
	EXPECT_EQ(e("printf ${@%.*}"), (fields_t{"printf", "a.b", "d"}));
	params.args = {"a b", "c d"};
	EXPECT_EQ(e("printf ${@#?}"), (fields_t{"printf", "b", "d"}));
	EXPECT_EQ(e("printf \"${@#?}\""), (fields_t{"printf", " b", " d"}));
	params.args = {"ab", ""};
	EXPECT_EQ(e("printf \"${@#a}\""), (fields_t{"printf", "b", ""}));
	EXPECT_EQ(e("printf ${@#a}"), (fields_t{"printf", "b"}));
}

// "${*#pat}" is ONE value. zsh trims it after joining, bash trims each parameter
// first (`b b` here); lesh follows zsh, as "${*/a/b}" does (#240).
TEST_F(ExpanderTrimArgumentsTest, QuotedStarTrimsTheJoinedValue) {
	params.args = {"ab", "cb"};
	EXPECT_EQ(e("printf \"${*#?}\""), (fields_t{"printf", "b cb"}));
	EXPECT_EQ(e("printf \"${*%?}\""), (fields_t{"printf", "ab c"}));
	params.separators = "-";
	EXPECT_EQ(e("printf \"${*##*-}\""), (fields_t{"printf", "cb"}));
	params.separators = "";
	EXPECT_EQ(e("printf \"${*#?}\""), (fields_t{"printf", "bcb"}));
}

TEST_F(ExpanderTrimArgumentsTest, NoParametersAreNoFields) {
	params.args = {};
	EXPECT_EQ(e("printf \"${@#a}\" z"), (fields_t{"printf", "z"}));
	EXPECT_EQ(e("printf ${@#a} ${*%a} z"), (fields_t{"printf", "z"}));
	EXPECT_EQ(e("printf \"${*#a}\""), (fields_t{"printf", ""}));
	EXPECT_EQ(e("printf x\"${@#a}\"y"), (fields_t{"printf", "xy"}));
	EXPECT_EQ(e("printf \"${@#$u}\" z"), (fields_t{"printf", "z"}))
		<< "what the pattern expands is not content of the word";
}

TEST_F(ExpanderTrimArgumentsTest, MultibyteParametersTrimByCharacter) {
	params.args = {"\xC3\xA9" "1", "\xC3\xA9\xC3\xA9" "2"};
	EXPECT_EQ(e("printf \"${@#?}\""), (fields_t{"printf", "1", "\xC3\xA9" "2"}));
	EXPECT_EQ(e("printf \"${@%?}\""), (fields_t{"printf", "\xC3\xA9", "\xC3\xA9\xC3\xA9"}));
	EXPECT_EQ(e("printf \"${@##*\xC3\xA9}\""), (fields_t{"printf", "1", "2"}));
}

TEST_F(ExpanderTrimArgumentsTest, AssignmentsJoinEachTrimmedParameter) {
	params.args = {"ab", "ac"};
	EXPECT_EQ(value("${@#a}", value_context::assignment), "b c");
	EXPECT_EQ(value("\"${@#a}\"", value_context::assignment), "b c");
	EXPECT_EQ(value("${*#a}", value_context::assignment), "b c");
	EXPECT_EQ(value("\"${*#a}\"", value_context::assignment), "b ac");
}

// --- zsh's modifiers and nested expansion (#372) ------------------------------
//
// Every expectation was measured against `zsh -f` 5.9.

namespace {

std::string run_into(void (*f)(std::string_view, lesh::tl::arena_array<char>&),
                     std::string_view in) {
	lesh::tl::buffer_pool pool{1024};
	lesh::tl::arena_array<char> out{pool, 16};
	f(in, out);
	return std::string(out.data(), out.size());
}

} // namespace

TEST(Modifier, HeadKeepsTheComponentsZshKeeps) {
	namespace m = lesh::runtime::modifier;
	EXPECT_EQ(m::head("/one/two/three/four", 0), "/one/two/three");
	EXPECT_EQ(m::head("/one/two/three/four", 1), "/");
	EXPECT_EQ(m::head("/one/two/three/four", 2), "/one");
	EXPECT_EQ(m::head("/one/two/three/four", 5), "/one/two/three/four");
	EXPECT_EQ(m::head("trailing/slashes/are/removed///", 0), "trailing/slashes/are");
	EXPECT_EQ(m::head("trailing/slashes/are/removed///", 2), "trailing/slashes");
	EXPECT_EQ(m::head("///this//has////lots//and", 3), "///this//has");
	EXPECT_EQ(m::head("//a//b//", 0), "//a");
	EXPECT_EQ(m::head("/", 0), "/");
	EXPECT_EQ(m::head("/a", 0), "/");
	EXPECT_EQ(m::head("a", 0), ".");
	EXPECT_EQ(m::head("a/", 0), ".");
	EXPECT_EQ(m::head("", 0), ".");
}

TEST(Modifier, TailKeepsTheComponentsZshKeeps) {
	namespace m = lesh::runtime::modifier;
	EXPECT_EQ(m::tail("/one/two/three/four", 0), "four");
	EXPECT_EQ(m::tail("/one/two/three/four", 2), "three/four");
	EXPECT_EQ(m::tail("/one/two/three/four", 4), "one/two/three/four");
	EXPECT_EQ(m::tail("/one/two/three/four", 5), "/one/two/three/four");
	EXPECT_EQ(m::tail("///this//has////lots//and////lots//of////slashes", 4),
	          "and////lots//of////slashes");
	EXPECT_EQ(m::tail("trailing/slashes/are/removed///", 2), "are/removed");
	EXPECT_EQ(m::tail("/", 0), "");
	EXPECT_EQ(m::tail("a/", 0), "a");
	EXPECT_EQ(m::tail("hello", 3), "hello");
}

TEST(Modifier, RootAndExtensionLookOnlyAtTheLastComponent) {
	namespace m = lesh::runtime::modifier;
	EXPECT_EQ(m::root("a.b.c"), "a.b");
	EXPECT_EQ(m::extension("a.b.c"), "c");
	EXPECT_EQ(m::root("a/b.c/d"), "a/b.c/d");
	EXPECT_EQ(m::extension("a/b.c/d"), "");
	EXPECT_EQ(m::root(".a"), "");
	EXPECT_EQ(m::extension(".a"), "a");
	EXPECT_EQ(m::root("a.."), "a.");
}

TEST(Modifier, QuoteEscapesWhatTheShellWouldReadAndUnquoteUndoesIt) {
	namespace m = lesh::runtime::modifier;
	EXPECT_EQ(run_into(m::quote, "a b"), "a\\ b");
	EXPECT_EQ(run_into(m::quote, "*?[]"), "\\*\\?\\[\\]");
	EXPECT_EQ(run_into(m::quote, "=a=b"), "\\=a=b") << "`=` and `~` only when they lead";
	EXPECT_EQ(run_into(m::quote, "~a~"), "\\~a~");
	EXPECT_EQ(run_into(m::quote, "a\nb\x01"), "a$'\\n'b$'\\001'");
	EXPECT_EQ(run_into(m::quote, "\xc3\xa9\xff"), "\xc3\xa9$'\\377'");
	EXPECT_EQ(run_into(m::unquote, "'a b'\"c\\$\"\\d"), "a bc$d");
	EXPECT_EQ(run_into(m::unquote, "$'a\\x41'"), "aA");
	EXPECT_EQ(run_into(m::unquote, "a'b"), "a'b") << "a quote nothing closes is a byte";
	EXPECT_EQ(run_into(m::unquote, "a\\"), "a");
}

TEST(Modifier, SubstituteIsLiteralAndItsAmpersandIsTheMatch) {
	namespace m = lesh::runtime::modifier;
	lesh::tl::buffer_pool pool{1024};
	lesh::tl::arena_array<char> out{pool, 16};
	EXPECT_TRUE(m::substitute("one/two", "/", "X&Y", false, out));
	EXPECT_EQ(std::string(out.data(), out.size()), "oneX/Ytwo");
	out.truncate(0);
	EXPECT_TRUE(m::substitute("a*c*", "*", "\\&", true, out));
	EXPECT_EQ(std::string(out.data(), out.size()), "a&c&");
	out.truncate(0);
	EXPECT_FALSE(m::substitute("abc", "?", "X", false, out)) << "not a pattern";
}

TEST(Modifier, CaseCoversLatinGreekAndCyrillic) {
	namespace m = lesh::runtime::modifier;
	lesh::tl::buffer_pool pool{1024};
	lesh::tl::arena_array<char> out{pool, 16};
	m::change_case("ab\xc3\xa9\xce\xb1\xd0\xb4", true, out);
	EXPECT_EQ(std::string(out.data(), out.size()), "AB\xc3\x89\xce\x91\xd0\x94");
	out.truncate(0);
	m::change_case("AB\xc3\x89", false, out);
	EXPECT_EQ(std::string(out.data(), out.size()), "ab\xc3\xa9");
}

TEST_F(SubstringTest, ModifiersOnAScalar) {
	params.vars["p"] = "/one/two/three.txt";
	EXPECT_EQ(e("echo ${p:h} ${p:t} ${p:r} ${p:e} ${p:h2} ${p:t2} ${p:h:t}"),
	          (fields_t{"echo", "/one/two", "three.txt", "/one/two/three", "txt", "/one",
	                    "two/three.txt", "two"}));
	EXPECT_EQ(e("echo ${p:u} ${p:t:r:u}"), (fields_t{"echo", "/ONE/TWO/THREE.TXT", "THREE"}));
	EXPECT_EQ(e("echo ${p:fh} ${p:F:2:h} ${p:F(1)h}"), (fields_t{"echo", "/", "/one", "/one/two"}));
	params.vars["x"] = "abab";
	EXPECT_EQ(e("echo ${x:s/b/X/} ${x:gs/b/X/} ${x:s/b/X/:&} ${x:s/b/&&/} ${x:s/b/\\&/}"),
	          (fields_t{"echo", "aXab", "aXaX", "aXaX", "abbab", "a&ab"}));
	EXPECT_EQ(e("echo ${x:s,b,/,}"), (fields_t{"echo", "a/ab"})) << "any delimiter";
	params.vars["y"] = "Q";
	EXPECT_EQ(e("echo ${x:s/a/${y}/}"), (fields_t{"echo", "Qbab"})) << "the operands expand";
	params.vars["w"] = "a/b c/d";
	EXPECT_EQ(e("echo ${w:wt} ${w:wh}"), (fields_t{"echo", "b d", "a c"}));
	params.vars["q"] = "it's";
	EXPECT_EQ(e("echo ${q:q} ${q:q:Q}"), (fields_t{"echo", "it\\'s", "it's"}));
	EXPECT_EQ(e("echo ${p:1:4:u} ${p: -3:h}"), (fields_t{"echo", "ONE/", "."}))
		<< "a slice, then the modifiers";
	EXPECT_EQ(e("echo \"[${unset:h}]\" \"[${unset:t}]\""), (fields_t{"echo", "[.]", "[]"}));
}

TEST_F(SubstringTest, ModifiersAfterAnUnbracedName) {
	params.vars["p"] = "/a/b/c";
	EXPECT_EQ(e("echo $p:h $p:h:h $p:t:u \"$p:h\""), (fields_t{"echo", "/a/b", "/a", "C", "/a/b"}));
	EXPECT_EQ(e("echo $p:h2 $p:port ${p}:h"), (fields_t{"echo", "/a/b2", "/a/b/c:port", "/a/b/c:h"}))
		<< "no count without braces, and a letter that is no modifier ends it";
	params.vars["x"] = "abc";
	EXPECT_EQ(e("echo $x:s/b/X/y $x:gs/b/X"), (fields_t{"echo", "aXcy", "aXc"}));
	params.args = {"/a/b", "/c/d"};
	EXPECT_EQ(e("echo $1:t $@:h"), (fields_t{"echo", "b", "/a", "/c"}));
}

TEST_F(SubstringTest, AnUnknownModifierIsRefusedAsZshRefusesIt) {
	params.vars["x"] = "abc";
	EXPECT_TRUE(refused("echo ${x:z}"));
	EXPECT_TRUE(refused("echo ${x:hz}"));
	EXPECT_TRUE(refused("echo ${x:w}"));
	EXPECT_TRUE(refused("echo ${x:h:}"));
	EXPECT_TRUE(refused("echo ${x:s//b/}")) << "no previous substitution";
	EXPECT_EQ(e("echo ${x:&}"), (fields_t{"echo", "abc"})) << "nothing to repeat";
	EXPECT_TRUE(refused("echo ${x:s/b}"));
}

TEST_F(SubstringTest, NestedExpansionOperatesOnTheInnerResult) {
	params.vars["x"] = "abc";
	params.vars["p"] = "/a/b";
	EXPECT_EQ(e("echo ${${x#a}%c} ${${${x}#a}:u} ${#${x}} ${${x}[2]} ${${p:h}:t}"),
	          (fields_t{"echo", "b", "BC", "3", "b", "a"}));
	EXPECT_EQ(e("echo ${:-word} ${${:-one/two}:s,/,X&Y,} [${:h}]"),
	          (fields_t{"echo", "word", "oneX/Ytwo", "[.]"}));
	EXPECT_EQ(e("echo ${${unset}-default}x ${${unset}:-default}"),
	          (fields_t{"echo", "x", "default"}))
		<< "a nested result is always set";
	EXPECT_EQ(e("echo ${#p:h} ${#x:1}"), (fields_t{"echo", "2", "2"}))
		<< "the length of what the modifiers made";
	EXPECT_TRUE(refused("echo ${$x}"));
	EXPECT_TRUE(refused("echo ${${x}x}"));
}

// Every size on both sides of where copy_bytes hands over to memcpy, with the
// bytes around the run left alone.
TEST(ExpanderCopyBytes, CopiesTheRunAndNothingElse) {
	for (size_t size = 0; size <= 40; ++size) {
		std::string from(size, '\0');
		for (size_t i = 0; i < size; ++i)
			from[i] = static_cast<char>('A' + i);
		// On the heap at its exact size, so that a read past it is seen.
		const std::unique_ptr<char[]> exact{new char[size == 0 ? 1 : size]};
		std::memcpy(exact.get(), from.data(), size);
		std::string to(size + 2, '.');
		lesh::runtime::copy_bytes(to.data() + 1, exact.get(), size);
		EXPECT_EQ(to, "." + from + ".") << size;
	}
	lesh::runtime::copy_bytes(nullptr, nullptr, 0);
}
