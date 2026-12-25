#include "runtime/expander.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include <gtest/gtest.h>

#include <string>
#include <tuple>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

// zsh's parameter expansion flags, `${(flags)name}`: each answer here is what
// `zsh -f` gives for the same word. The scripts that run them end to end are
// tests/spec_zsh_native/parameter_flags.spec.

namespace {

using strings = std::vector<std::string>;

class ExpanderFlags : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	bool fatal = false;

	strings expand(std::string_view src, emulation preset = emulation::lesh,
	               uint32_t extra = 0) {
		const tree t = parse(pool, src);
		const node_index cmd = t.child_of(t[t.root()], 0);
		const zsh_opt::option_flags options{zsh_opt::preset_flags(preset) | extra};
		expander ex{pool, state, nullptr, true, &state, &state, false, options};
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
	void set(std::string_view name, std::string_view value) { ASSERT_TRUE(state.set(name, value)); }
};

}  // namespace

TEST_F(ExpanderFlags, JoinAndSplit) {
	set("a", {"x", "", "y"});
	set("s", "a::b:");
	EXPECT_EQ(expand("echo ${(j:,:)a} \"${(j.-.)a}\" ${(s.:.)s}"),
	          (strings{"echo", "x,,y", "x--y", "a", "b"}));
	// Inside double quotes a split drops its inner empty words unless `(@)`
	// keeps them; the first and the last stay.
	EXPECT_EQ(expand("echo \"${(s.:.)s}\" \"${(@s.:.)s}\""),
	          (strings{"echo", "a", "b", "", "a", "", "b", ""}));
	// `(s..)` splits into characters; `(f)` at newlines; `(F)` joins with them.
	set("n", "1\n2");
	EXPECT_EQ(expand("echo ${(s..)n} ${(f)n} ${(F)a}"),
	          (strings{"echo", "1", "\n", "2", "1", "2", "x\n\ny"}));
}

TEST_F(ExpanderFlags, ArraysJoinInDoubleQuotesWithoutAt) {
	set("a", {"b", "a", "c"});
	EXPECT_EQ(expand("echo \"${(o)a}\" \"${(@o)a}\" ${(O)a}"),
	          (strings{"echo", "b a c", "a", "b", "c", "c", "b", "a"}));
}

TEST_F(ExpanderFlags, SortingIsByteOrderAndTiesKeepTheirOrder) {
	set("LC_ALL", "C");  // elsewhere by the locale (#486)
	set("a", {"A", "b", "a", "B"});
	EXPECT_EQ(expand("echo ${(o)a} ${(i)a} ${(Oi)a} ${(Oa)a}"),
	          (strings{"echo", "A", "B", "a", "b", "A", "a", "b", "B", "b", "B", "A", "a", "B",
	                   "a", "b", "A"}));
	set("n", {"a6", "a117", "a17", "b6", "-5", "-10", "foo02", "foo2"});
	EXPECT_EQ(expand("echo ${(n)n}"),
	          (strings{"echo", "-5", "-10", "a6", "a17", "a117", "b6", "foo02", "foo2"}));
	EXPECT_EQ(expand("echo ${(-)n}"),
	          (strings{"echo", "-10", "-5", "a6", "a17", "a117", "b6", "foo02", "foo2"}));
}

TEST_F(ExpanderFlags, CaseUniqueAndCounts) {
	set("a", {"hello wORLD", "foo-bar", "hello wORLD"});
	EXPECT_EQ(expand("echo ${(C)a[1]} ${(U)a[2]} ${(L)a[1]}"),
	          (strings{"echo", "Hello World", "FOO-BAR", "hello world"}));
	EXPECT_EQ(expand("echo ${(u)a} ${(c)#a} ${(w)#a} ${#a}"),
	          (strings{"echo", "hello wORLD", "foo-bar", "31", "5", "3"}));
	set("s", "colon::bolon::solon");
	EXPECT_EQ(expand("echo ${(ws.:.)#s} ${(Ws.:.)#s}"), (strings{"echo", "3", "5"}));
}

TEST_F(ExpanderFlags, QuotingAndUnquoting) {
	set("s", "a b'c$");
	EXPECT_EQ(expand("echo ${(q)s} ${(qq)s} ${(qqq)s} ${(qqqq)s} ${(q-)s}"),
	          (strings{"echo", "a\\ b\\'c\\$", "'a b'\\''c$'", "\"a b'c\\$\"", "$'a b\\'c$'",
	                   "'a b'\\''c$'"}));
	EXPECT_EQ(expand("echo ${(q):-} ${(q-):-foo}"), (strings{"echo", "''", "foo"}));
	set("q", "'and now' \"even\" \\a");
	EXPECT_EQ(expand("echo ${(Q)q}"), (strings{"echo", "and now even a"}));
	set("p", "a*b?");
	EXPECT_EQ(expand("echo ${(b)p}"), (strings{"echo", "a\\*b\\?"}));
}

TEST_F(ExpanderFlags, MatchFlagsOnTrims) {
	set("s", "aXbXc");
	EXPECT_EQ(expand("echo ${(S)s#X*} ${(S)s##X*} ${(S)s%X*} ${(S)s%%X*}"),
	          (strings{"echo", "abXc", "a", "aXbc", "aXb"}));
	EXPECT_EQ(expand("echo \"${(SBEMNR)s#X}\" \"${(SI:2:)s#X*}\" ${(M)s#a}"),
	          (strings{"echo", "X abXc 2 3 1", "aXbc", "a"}));
	set("a", {"apple", "banana", "cherry"});
	EXPECT_EQ(expand("echo ${(M)a:#*an*} ${(S)a/a/_} ${(I:2:)s/X/_}"),
	          (strings{"echo", "banana", "_pple", "b_nana", "cherry", "aXb_c"}));
}

TEST_F(ExpanderFlags, Padding) {
	set("w", "abc");
	EXPECT_EQ(expand("echo \"${(l:5:)w}\" \"${(r:5::.:)w}\" ${(l:2:)w} ${(r:2:)w}"),
	          (strings{"echo", "  abc", "abc..", "bc", "ab"}));
	EXPECT_EQ(expand("echo ${(l:8::ab::Z:)w} ${(r:8::ab::Z:)w} ${(l.5..X.r.5..Y.)w}"),
	          (strings{"echo", "ababZabc", "abcZabab", "XXXXabcYYY"}));
}

TEST_F(ExpanderFlags, IndirectionNestingAndSubscripts) {
	set("a", {"bar", "baz"});
	set("n", "a");
	EXPECT_EQ(expand("echo ${(P)n} \"${(@)${a}[1]}\" ${(j:-:)${(P)n}}"),
	          (strings{"echo", "bar", "baz", "b", "bar-baz"}));
	EXPECT_EQ(expand("echo ${(t)a} ${(t)n} x${(t)nosuch}x"),
	          (strings{"echo", "array", "scalar", "xx"}));
}

TEST_F(ExpanderFlags, ArrayAssignment) {
	EXPECT_EQ(expand("echo ${(A)=b=one two} ${(t)b}"), (strings{"echo", "one", "two", "array"}));
	EXPECT_TRUE(state.is_array("b"));
	EXPECT_EQ(state.array_length("b"), 2u);
}

TEST_F(ExpanderFlags, LexicalSplitting) {
	set("c", "foo=(1 2) && echo 'a b' $(x y)|wc");
	EXPECT_EQ(expand("echo ${(z)c}"),
	          (strings{"echo", "foo=(", "1", "2", ")", "&&", "echo", "'a b'", "$(x y)", "|",
	                   "wc"}));
}

TEST_F(ExpanderFlags, NoNameIsUnset) {
	EXPECT_EQ(expand("echo ${:-a b} ${(U):-x}"), (strings{"echo", "a b", "X"}));
}

TEST_F(ExpanderFlags, ShAndBashPresetsRefuseThem) {
	set("x", "a");
	for (const emulation preset : {emulation::sh, emulation::bash}) {
		testing::internal::CaptureStderr();
		(void)expand("echo ${(U)x}", preset);
		EXPECT_NE(testing::internal::GetCapturedStderr().find("bad substitution"),
		          std::string::npos);
		EXPECT_TRUE(fatal);
	}
}

TEST_F(ExpanderFlags, AnUnknownFlagIsAnErrorInFlags) {
	testing::internal::CaptureStderr();
	(void)expand("echo ${(zZ+x+):-}");
	EXPECT_NE(testing::internal::GetCapturedStderr().find(
	              "error in flags near position 7 in '${(zZ+x+):-}'"),
	          std::string::npos);
	EXPECT_TRUE(fatal);
}
