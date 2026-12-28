#include "runtime/executor.h"
#include "runtime/regex_cache.h"
#include "runtime/shell_state.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace lesh::runtime;
using namespace lesh::syntax;

// `[[ ... ]]` (#320, ADR-0017). What each test prints is pinned against `zsh -f`
// and bash by tests/spec_zsh_native/conditional.spec and spec_zsh/conditional.spec;
// these pin the lexing, the tree and the state underneath.

// --- lexing -------------------------------------------------------------------

namespace {

std::string_view next_word(lexer& lx, lex_mode mode) {
	const token t = lx.next(mode);
	return lx.text(t);
}

} // namespace

TEST(ConditionalLex, AGroupInsideAWordIsPartOfIt) {
	lexer lx{"^f(o+)$ a(b c|d)e"};
	EXPECT_EQ(next_word(lx, lex_mode::conditional), "^f(o+)$");
	EXPECT_EQ(next_word(lx, lex_mode::conditional), "a(b c|d)e");
}

TEST(ConditionalLex, AParenOpeningATokenIsAnOperatorUnlessAnOperandIsExpected) {
	lexer a{"(x|y)"};
	EXPECT_EQ(a.next(lex_mode::conditional).kind, token_kind::lparen);
	lexer b{"(x|y) ]]"};
	const token t = b.next(lex_mode::conditional_operand);
	EXPECT_EQ(t.kind, token_kind::word);
	EXPECT_EQ(b.text(t), "(x|y)");
}

TEST(ConditionalLex, ALoneBarIsPartOfARegexOnly) {
	lexer a{"a|b"};
	EXPECT_EQ(next_word(a, lex_mode::conditional_operand), "a");
	EXPECT_EQ(a.next(lex_mode::conditional_operand).kind, token_kind::pipe);
	lexer b{"a|b ]]"};
	EXPECT_EQ(next_word(b, lex_mode::conditional_regex), "a|b");
	lexer c{"a||b"};
	EXPECT_EQ(next_word(c, lex_mode::conditional_regex), "a");
	EXPECT_EQ(c.next(lex_mode::conditional_regex).kind, token_kind::or_if);
	// zsh has a `|` in a group alone (#319).
	lexer d{"(a|b)c|d"};
	d.allow_zsh_operators(true);
	EXPECT_EQ(next_word(d, lex_mode::conditional_regex), "(a|b)c");
	EXPECT_EQ(d.next(lex_mode::conditional).kind, token_kind::pipe);
}

TEST(ConditionalLex, NoDigitRunIsADescriptor) {
	lexer lx{"1<2"};
	const token t = lx.next(lex_mode::conditional);
	EXPECT_EQ(t.kind, token_kind::word);
	EXPECT_EQ(lx.text(t), "1");
	EXPECT_EQ(lx.next(lex_mode::conditional).kind, token_kind::less);
}

TEST(ConditionalLex, AGroupTheInputEndsInsideIsIncomplete) {
	lexer lx{"a(b"};
	(void)lx.next(lex_mode::conditional);
	EXPECT_TRUE(lx.incomplete());
}

// --- parsing ------------------------------------------------------------------

namespace {

class ConditionalParse : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};

	// The first command of `src`.
	static node_index command(const tree& t) { return t.child_of(t[t.root()], 0); }
	static node_index expr(const tree& t) { return t.child_of(t[command(t)], 0); }
};

} // namespace

TEST_F(ConditionalParse, IsACompoundCommandInEveryPosition) {
	const tree t = parse(pool, "[[ -n $x ]]");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(t[command(t)].kind, node_kind::conditional);
	const node& u = t[expr(t)];
	EXPECT_EQ(u.kind, node_kind::cond_unary);
	EXPECT_EQ(static_cast<cond_op>(u.aux), cond_op::nonempty);
	EXPECT_EQ(static_cast<word_role>(t[t.child_of(u, 0)].aux), word_role::cond_operand);
}

TEST_F(ConditionalParse, BothBracketsAreMarkedAsKeywords) {
	const tree t = parse(pool, "[[ a ]]");
	EXPECT_NE(t.token_at(0).flags & flag_keyword, 0);
	EXPECT_EQ(t.token_at(1).flags & flag_keyword, 0);
	EXPECT_NE(t.token_at(2).flags & flag_keyword, 0);
}

TEST_F(ConditionalParse, OnlyCommandPositionMakesItAKeyword) {
	const tree t = parse(pool, "echo [[ a ]]");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(t[command(t)].kind, node_kind::simple_command);
	const tree quoted = parse(pool, "'[[' a ]]");
	EXPECT_EQ(quoted[command(quoted)].kind, node_kind::simple_command);
}

TEST_F(ConditionalParse, TheRightSideOfEachOperatorHasItsRole) {
	const tree eq = parse(pool, "[[ $a == b* ]]");
	const node& e = eq[expr(eq)];
	EXPECT_EQ(static_cast<cond_op>(e.aux), cond_op::str_eq);
	EXPECT_EQ(static_cast<word_role>(eq[eq.child_of(e, 1)].aux), word_role::cond_pattern);
	const tree re = parse(pool, "[[ $a =~ ^(a|b)$ ]]");
	const node& r = re[expr(re)];
	EXPECT_EQ(static_cast<cond_op>(r.aux), cond_op::regex);
	EXPECT_EQ(re.text_of(re[re.child_of(r, 1)]), "^(a|b)$");
	EXPECT_EQ(static_cast<word_role>(re[re.child_of(r, 1)].aux), word_role::cond_regex);
	const tree lt = parse(pool, "[[ a < b ]]");
	EXPECT_EQ(static_cast<cond_op>(lt[expr(lt)].aux), cond_op::str_lt);
	const tree n = parse(pool, "[[ $i -lt 10 ]]");
	EXPECT_EQ(static_cast<cond_op>(n[expr(n)].aux), cond_op::int_lt);
}

TEST_F(ConditionalParse, AndBindsTighterThanOrAndARunIsOneNode) {
	const tree t = parse(pool, "[[ a || b && c && d || ! e ]]");
	ASSERT_FALSE(t.has_errors());
	const node& top = t[expr(t)];
	ASSERT_EQ(top.kind, node_kind::cond_or);
	ASSERT_EQ(top.children_count, 3u);
	EXPECT_EQ(t[t.child_of(top, 0)].kind, node_kind::cond_unary);
	EXPECT_EQ(t[t.child_of(top, 1)].kind, node_kind::cond_and);
	EXPECT_EQ(t[t.child_of(t[t.child_of(top, 1)], 0)].kind, node_kind::cond_unary);
	EXPECT_EQ(t[t.child_of(top, 1)].children_count, 3u);
	EXPECT_EQ(t[t.child_of(top, 2)].kind, node_kind::cond_not);
}

TEST_F(ConditionalParse, ParenthesesGroupAndNewlinesAreBlanks) {
	const tree t = parse(pool, "[[ ( a ||\n b ) && c\n ]]");
	ASSERT_FALSE(t.has_errors());
	const node& top = t[expr(t)];
	ASSERT_EQ(top.kind, node_kind::cond_and);
	EXPECT_EQ(t[t.child_of(top, 0)].kind, node_kind::cond_or);
}

TEST_F(ConditionalParse, ADashWordAloneIsZshsUnknownCondition) {
	const tree t = parse(pool, "[[ -f ]]");
	ASSERT_FALSE(t.has_errors());
	EXPECT_EQ(static_cast<cond_op>(t[expr(t)].aux), cond_op::unknown);
	EXPECT_EQ(t[expr(t)].children_count, 0u);
	const tree longer = parse(pool, "[[ -foo ]]");
	EXPECT_EQ(static_cast<cond_op>(longer[expr(longer)].aux), cond_op::nonempty);
	const tree unknown = parse(pool, "[[ -q x ]]");
	EXPECT_EQ(static_cast<cond_op>(unknown[expr(unknown)].aux), cond_op::unknown);
	EXPECT_EQ(unknown[expr(unknown)].children_count, 1u);
}

TEST_F(ConditionalParse, AMalformedExpressionIsOneDefectWithZshsWords) {
	for (const char* src : {"[[ ]]", "[[ a b ]]", "[[ a == ]]", "[[ a && ]]", "[[ ( a ]]",
	                        "[[ a ) ]]", "[[ ! ]]", "[[ a -q b ]]", "[[ x =~ ]]"}) {
		const tree t = parse(pool, src);
		ASSERT_TRUE(t.has_errors()) << src;
		const node_index at = t.first_error();
		EXPECT_STREQ(t.error_detail(t[at]), "condition expected") << src;
		EXPECT_FALSE(t.incomplete()) << src;
	}
}

TEST_F(ConditionalParse, AMalformedExpressionDoesNotSpillIntoCommands) {
	const tree t = parse(pool, "[[ a b c ]]; echo after");
	ASSERT_TRUE(t.has_errors());
	const node& program = t[t.root()];
	ASSERT_EQ(program.children_count, 2u);
	EXPECT_EQ(t[t.child_of(program, 1)].kind, node_kind::simple_command);
}

TEST_F(ConditionalParse, InputEndingInsideIsIncomplete) {
	for (const char* src : {"[[ a", "[[ a &&", "[[ a ==", "[[ (a"}) {
		const tree t = parse(pool, src);
		EXPECT_TRUE(t.incomplete()) << src;
		EXPECT_TRUE(t.has_errors()) << src;
	}
	const tree t = parse(pool, "[[ a");
	EXPECT_STREQ(t.error_detail(t[t.first_error()]), "unterminated conditional expression");
}

TEST_F(ConditionalParse, TakesTrailingRedirectionsAndJoinsLists) {
	const tree t = parse(pool, "[[ a ]] >/dev/null && [[ b ]] || echo c");
	ASSERT_FALSE(t.has_errors());
	const tree piped = parse(pool, "! [[ a ]] | cat");
	ASSERT_FALSE(piped.has_errors());
}

TEST_F(ConditionalParse, DeepNestingIsRefusedNotOverflowed) {
	std::string src = "[[ ";
	for (int i = 0; i < 5000; ++i)
		src += "( ";
	src += "a";
	for (int i = 0; i < 5000; ++i)
		src += " )";
	src += " ]]";
	const tree t = parse(pool, src);
	EXPECT_TRUE(t.has_errors());
	std::string nots = "[[ ";
	for (int i = 0; i < 5000; ++i)
		nots += "! ";
	nots += "a ]]";
	EXPECT_TRUE(parse(pool, nots).has_errors());
}

// --- running ------------------------------------------------------------------

namespace {

class Conditional : public ::testing::Test {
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
		const std::string path = scratch.file("conditional_capture.txt");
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
	std::string var(std::string_view name) {
		std::string_view value;
		return state.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}
};

} // namespace

TEST_F(Conditional, StringsCompareAndTheStatusIsTheAnswer) {
	EXPECT_EQ(run("[[ a == a ]]"), 0);
	EXPECT_EQ(run("[[ a = b ]]"), 1);
	EXPECT_EQ(run("[[ a != b ]]"), 0);
	EXPECT_EQ(run("[[ a < b ]]"), 0);
	EXPECT_EQ(run("[[ b > a ]]"), 0);
	EXPECT_EQ(run("[[ '' ]]"), 1);
	EXPECT_EQ(run("[[ -z '' && -n x ]]"), 0);
	EXPECT_EQ(run("[[ ! -z x || x ]]"), 0);
	EXPECT_EQ(run("[[ ( a == b || c == c ) && ! d == e ]]"), 0);
}

TEST_F(Conditional, OperandsAreNeitherSplitNorGlobbed) {
	EXPECT_EQ(run("x='a b'; [[ $x == 'a b' ]]"), 0);
	EXPECT_EQ(run("x='*'; [[ $x == '*' ]]"), 0);
	EXPECT_EQ(run("[[ $(echo a b) == \"a b\" ]]"), 0);
	EXPECT_EQ(run("[[ $((1+2)) == 3 ]]"), 0);
	EXPECT_EQ(run("[[ -z $unset ]]"), 0);
}

TEST_F(Conditional, TheRightSideIsAPatternAndItsQuotedPartsAreLiteral) {
	EXPECT_EQ(run("[[ foobar == foo* ]]"), 0);
	EXPECT_EQ(run("[[ foobar == 'foo*' ]]"), 1);
	EXPECT_EQ(run("[[ 'foo*' == foo\\* ]]"), 0);
	EXPECT_EQ(run("[[ abc == a?c && abc == a[b]c ]]"), 0);
	EXPECT_EQ(run("[[ abc == *'b'* ]]"), 0);
}

TEST_F(Conditional, AnExpansionInAPatternIsAPatternUnlessZshSaysOtherwise) {
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(run("p='a*'; [[ abc == $p ]]"), 0);  // bash, and zsh with globsubst
	EXPECT_EQ(run("p='a*'; [[ abc == \"$p\" ]]"), 1);
	state.install_emulation({emulation::lesh, true});
	EXPECT_EQ(run("p='a*'; [[ abc == $p ]]"), 1);  // zsh without globsubst
	EXPECT_EQ(run("p='a*'; setopt globsubst; [[ abc == $p ]]"), 0);
}

TEST_F(Conditional, IntegersAreArithmetic) {
	EXPECT_EQ(run("[[ 2 -lt 10 ]]"), 0);
	EXPECT_EQ(run("[[ 2 > 10 ]]"), 0);  // strings
	EXPECT_EQ(run("[[ 1+1 -eq 2 ]]"), 0);
	EXPECT_EQ(run("i=5; [[ i -ge 5 && $i -le 5 && i -ne 4 && i -gt 4 ]]"), 0);
	EXPECT_EQ(run("[[ 0x10 -eq 16 ]]"), 0);
	EXPECT_EQ(run("[[ x -eq 0 ]]"), 0);
	EXPECT_EQ(run("[[ 1 -eq 1+ ]]"), 1);
}

TEST_F(Conditional, FilesAreTested) {
	const std::string file = scratch.file("f");
	std::ofstream{file} << "x";
	const std::string dir = scratch.dir();
	EXPECT_EQ(run("[[ -e " + file + " && -f " + file + " && -s " + file + " && -r " + file + " ]]"), 0);
	EXPECT_EQ(run("[[ -d " + dir + " && ! -f " + dir + " ]]"), 0);
	EXPECT_EQ(run("[[ -e " + file + ".none ]]"), 1);
	EXPECT_EQ(run("[[ " + file + " -ef " + file + " ]]"), 0);
	EXPECT_EQ(run("[[ -L " + file + " ]]"), 1);
}

// newerthanmissing (#329, D7): one option for `[[`, `test` and `[`.
TEST_F(Conditional, NewerThanMissingDecidesAMissingOperand) {
	const std::string file = scratch.file("f");
	std::ofstream{file} << "x";
	const std::string missing = file + ".none";
	for (const char* form : {"[[ %s -nt %s ]]", "test %s -nt %s", "[ %s -nt %s ]"}) {
		char line[1024];
		std::snprintf(line, sizeof line, form, file.c_str(), missing.c_str());
		EXPECT_EQ(run(line), 1) << form;  // zsh, the lesh preset
		EXPECT_EQ(run(std::string{"setopt newerthanmissing; "} + line), 0) << form;
		EXPECT_EQ(run(std::string{"emulate lesh; "} + line), 1) << form;
		EXPECT_EQ(run(std::string{"emulate sh; "} + line), 0) << form;
		state.install_emulation({emulation::lesh, true});
	}
}

TEST_F(Conditional, AnUnknownConditionIsStatusTwo) {
	// It abandons the line in zsh, and an `eval` contains that.
	EXPECT_EQ(capture("eval '[[ -f ]]; echo no'; echo $?"), "2\n");
	EXPECT_EQ(capture("eval '[[ -q x ]]; echo no'; echo $?"), "2\n");
	EXPECT_EQ(capture("[[ -q x ]]; echo $?"), "");
	EXPECT_EQ(capture("[[ -q x ]]", "2"), "lesh:1: unknown condition: -q\n");
}

TEST_F(Conditional, OptionTestsReadLeshsTableAndZshs) {
	EXPECT_EQ(run("[[ -o errexit ]]"), 1);
	EXPECT_EQ(run("set -e; [[ -o errexit && -o err_exit && ! -o NO_ERR_EXIT ]]"), 0);
	state.mutable_opts().exit_on_error = false;
	EXPECT_EQ(run("[[ -o glob && ! -o noglob ]]"), 0);
	EXPECT_EQ(run("[[ -o extendedglob ]]"), 1);
	EXPECT_EQ(run("setopt extendedglob; [[ -o extendedglob ]]"), 0);
	EXPECT_EQ(run("[[ -o braceexpand ]]"), 0);  // an alias of noignorebraces
	EXPECT_EQ(run("emulate sh; [[ -o shwordsplit ]]"), 0);
	EXPECT_EQ(run("[[ -o interactive ]]"), 1);
	EXPECT_EQ(run("[[ -o nosuch ]]"), 3);
}

TEST_F(Conditional, VariableTestsSeeArraysAndElements) {
	EXPECT_EQ(run("x=1; [[ -v x ]]"), 0);
	EXPECT_EQ(run("[[ -v nosuch ]]"), 1);
	EXPECT_EQ(run("a=(1 2); [[ -v a && -v 'a[2]' && ! -v 'a[3]' ]]"), 0);
}

TEST_F(Conditional, ARegexFillsZshsMatchVariables) {
	EXPECT_EQ(run("[[ xfoo =~ f(o+)(x)?$ ]]"), 0);
	EXPECT_EQ(var("MATCH"), "foo");
	EXPECT_EQ(var("MBEGIN"), "2");
	EXPECT_EQ(var("MEND"), "4");
	EXPECT_EQ(capture("[[ xfoo =~ f(o+)(x)?$ ]]; echo \"${match[1]}|${match[2]}|${mbegin[@]}|${mend[@]}\""),
	          "oo||3 -1|4 -1\n");
	EXPECT_EQ(run("[[ abc =~ x ]]"), 1);
	EXPECT_EQ(var("MATCH"), "foo");  // a failed match changes nothing
	EXPECT_EQ(var("BASH_REMATCH"), "<unset>");
}

TEST_F(Conditional, ARegexFillsBashRematchUnderBashRematch) {
	// Plain `emulate bash` sets it too: lesh's bash preset is its own (#346).
	EXPECT_EQ(capture("emulate -R sh; emulate bash; [[ ab =~ (a)b ]]; echo \"${BASH_REMATCH[@]}\""), "ab a\n");
	EXPECT_EQ(capture("emulate -R bash; [[ abc =~ b(c) ]]; echo \"${BASH_REMATCH[@]}\" ${MATCH-unset}"),
	          "bc c unset\n");
	// zsh's sh emulation does not turn it on, and neither does lesh's (#329).
	EXPECT_EQ(capture("emulate -R sh; unset BASH_REMATCH; [[ abc =~ b(c) ]]; "
	                  "echo ${BASH_REMATCH-unset} $MATCH"),
	          "unset bc\n");
	EXPECT_EQ(capture("setopt bashrematch; [[ abc =~ b(c) ]]; echo \"${BASH_REMATCH[@]}\""),
	          "bc c\n");
}

TEST_F(Conditional, RegexQuotingIsZshsUnlessRematchQuoteLiteral) {
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(run("[[ abc =~ \"b.\" ]]"), 1);  // bash: a quoted `.` is a dot
	EXPECT_EQ(run("[[ a.c =~ a\".\"c ]]"), 0);
	state.install_emulation({emulation::lesh, true});
	EXPECT_EQ(run("[[ abc =~ \"b.\" ]]"), 0);  // zsh: the quotes are only removed
	EXPECT_EQ(run("setopt rematchquoteliteral; [[ abc =~ \"b.\" ]]"), 1);
}

TEST_F(Conditional, CaseMatchOffMakesARegexCaseBlind) {
	EXPECT_EQ(run("[[ Ab =~ a ]]"), 1);
	EXPECT_EQ(run("setopt nocasematch; [[ Ab =~ a ]]"), 0);
}

TEST_F(Conditional, ABadRegexIsReported) {
	EXPECT_NE(capture("re='('; [[ x =~ $re ]]", "2").find("failed to compile regex: "), std::string::npos);
	EXPECT_EQ(run("re='('; [[ x =~ $re ]]"), 1);  // zsh, the lesh preset
	EXPECT_EQ(run("setopt rematcherrorstatus; re='('; [[ x =~ $re ]]"), 2);  // bash
}

TEST_F(Conditional, ErrexitSeesAFalseConditional) {
	EXPECT_EQ(capture("set -e; [[ a == b ]] || echo ok; echo reached"), "ok\nreached\n");
}

TEST(ConditionalRegexCache, APatternIsCompiledOnce) {
	regex_cache cache;
	char error[128];
	const regex_t* first = cache.get("^f(o+)", REG_EXTENDED, nullptr, error, sizeof error);
	ASSERT_NE(first, nullptr);
	for (int i = 0; i < 100; ++i)
		EXPECT_EQ(cache.get("^f(o+)", REG_EXTENDED, nullptr, error, sizeof error), first);
	EXPECT_EQ(cache.compiles(), 1u);
	(void)cache.get("^f(o+)", REG_EXTENDED | REG_ICASE, nullptr, error, sizeof error);
	EXPECT_EQ(cache.compiles(), 2u);
	EXPECT_EQ(cache.get("(", REG_EXTENDED, nullptr, error, sizeof error), nullptr);
	EXPECT_NE(error[0], '\0');
}

TEST(ConditionalRegexCache, TheLeastRecentlyUsedSlotGoes) {
	regex_cache cache;
	char error[128];
	for (int i = 0; i < 40; ++i) {
		const std::string re = "a" + std::to_string(i);
		ASSERT_NE(cache.get(re, REG_EXTENDED, nullptr, error, sizeof error), nullptr);
		// One pattern kept hot survives every eviction.
		ASSERT_NE(cache.get("hot", REG_EXTENDED, nullptr, error, sizeof error), nullptr);
	}
	EXPECT_EQ(cache.compiles(), 41u);
}
