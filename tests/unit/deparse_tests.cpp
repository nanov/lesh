// syntax::deparse_function: a function printed back as text re-parses to the
// same function. Each construct is parsed, printed, the text parsed again and
// printed again, and the two texts must be identical - the round trip
// `eval "$(typeset -f f)"` depends on. Behaviour after the round trip is the
// spec's (tests/spec_zsh_native/functions.spec), which runs it.

#include "syntax/deparse.h"
#include "syntax/parser.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

using namespace lesh::syntax;

namespace {

// Every grammar option on: the zsh preset's parse.
class zsh_grammar final : public alias_source {
public:
	bool lookup_alias(std::string_view, std::string_view&) const override { return false; }
	uint16_t grammar_options() const noexcept override {
		return close_brace_ends_command | groups_in_words | zsh_loop_forms | short_loops |
		       short_repeat | zsh_grammar_bit | amp_redirects | process_substitution |
		       equals_substitution | posix_declarations_take_lists | brace_words;
	}

private:
	static constexpr uint8_t zsh_grammar_bit = alias_source::zsh_grammar;
};

// The text the definition `source` (one function, named f) prints as.
std::string print_definition(std::string_view source) {
	lesh::tl::buffer_pool pool{1024 * 64};
	const zsh_grammar grammar;
	const tree t = parse(pool, source, &grammar);
	EXPECT_FALSE(t.has_errors()) << source;
	node_index at = t.root();
	while (at != no_node && t[at].kind != node_kind::function_definition)
		at = t[at].children_count == 0 ? no_node : t.child_of(t[at], 0);
	if (at == no_node || t[at].children_count == 0) {
		ADD_FAILURE() << "no definition in: " << source;
		return {};
	}
	lesh::tl::string out;
	deparse_function(out, "f", t, t.child_of(t[at], 0), {});
	return std::string{out.view()};
}

void expect_round_trip(std::string_view source, std::string_view expected = {}) {
	const std::string first = print_definition(source);
	if (!expected.empty())
		EXPECT_EQ(first, expected) << source;
	const std::string second = print_definition(first);
	EXPECT_EQ(first, second) << "printed:\n" << first;
}

TEST(Deparse, SimpleCommandsKeepTheirWordsAsWritten) {
	expect_round_trip("f() { echo hi; echo 'a b' \"c $d\" \\$e $'x\\ty'; }",
	                  "f () {\n\techo hi\n\techo 'a b' \"c $d\" \\$e $'x\\ty'\n}\n");
}

TEST(Deparse, AssignmentsAndRedirections) {
	expect_round_trip("f() { x=1 y=(a b) cmd >out 2>&1 <in; >o c a; x=2; a[2]=5; }",
	                  "f () {\n\tx=1 y=(a b) cmd > out 2>&1 < in\n\tc a > o\n\tx=2 \n\ta[2]=5 \n}\n");
	expect_round_trip("f() { a 2>/dev/null >>f 3<&0 4<>g >|h &>i &>>j; exec 3>&-; }");
	expect_round_trip("f() { typeset -a arr=(1 2); local y=3 z; typeset foo; }");
}

// #400: printed as written, the way zsh prints them, and parsed back the same.
TEST(Deparse, ProcessSubstitutions) {
	expect_round_trip("f() { cat <(echo a) =(echo b) >(cat) 2>(x) < <(echo \"(\"); diff <(ls; echo \")\") pre<(a)post; }",
	                  "f () {\n\tcat <(echo a) =(echo b) >(cat) 2>(x) < <(echo \"(\")\n"
	                  "\tdiff <(ls; echo \")\") pre<(a)post\n}\n");
	expect_round_trip("f() { while read l; do :; done < <(cmd) }");
}

TEST(Deparse, IfAndLoops) {
	expect_round_trip("f() { if a; then b; elif c; then d; else e; fi }",
	                  "f () {\n\tif a\n\tthen\n\t\tb\n\telif c\n\tthen\n\t\td\n\telse\n\t\te\n\tfi\n}\n");
	expect_round_trip("f() { while a; b; do c; done; until a; do b; done }");
	expect_round_trip("f() { for i in a b; do echo $i; done; for i; do :; done; for i in; do :; done }");
	expect_round_trip("f() { for ((i=0;i<3;i++)); do :; done; for ((;;)) { break } }");
	expect_round_trip("f() { select x in a b; do :; done; repeat 3 echo x; for k v in a b; do :; done }");
	expect_round_trip("f() { if (true) { print t } else { print f }; for x (a b) print $x; }");
}

TEST(Deparse, Case) {
	expect_round_trip("f() { case $x in a|b) echo ab;; c) ;& d) echo d;| *) x; y;; esac }",
	                  "f () {\n\tcase $x in\n\t\t(a | b) echo ab ;;\n\t\t(c)  ;&\n\t\t(d) echo d ;|\n"
	                  "\t\t(*) x\n\t\t\ty ;;\n\tesac\n}\n");
	expect_round_trip("f() { case $x in ('q'|\"r\"|s\\ t) x;; ([]x | a[b]*) y;; esac }");
}

TEST(Deparse, ListsPipelinesAndGroups) {
	expect_round_trip("f() { a | b | c; a && b || ! c; a & (a; b); { a } always { b }; }");
	expect_round_trip("f() { cmd | { a; b; } | c; a || { b; c; }; ! a | b; (b) & }");
	expect_round_trip("f() { if a; then b; fi >f; while a; do b; done 2>&1 | c; }");
	expect_round_trip("f() { : && ! ; : }");
	expect_round_trip("f() { }");
	expect_round_trip("f() ( echo sub )");
	expect_round_trip("f() { a; } >out 2>err");
}

// zsh's and bash's job keywords and operators (`functions` in zsh -f prints
// these texts): `|&` is its `2>&1 |`, `&!` is `&|`, `nocorrect` is dropped.
TEST(Deparse, JobKeywordsAndOperators) {
	expect_round_trip("f() { a |& b; { a } |& b; a >x |& b && c &!; d &| }",
	                  "f () {\n\ta 2>&1 | b\n\t{\n\t\ta\n\t} 2>&1 | b\n"
	                  "\ta > x 2>&1 | b && c &|\n\td &|\n}\n");
	expect_round_trip("f() { time ! false; time a | b; ! time a; time; }",
	                  "f () {\n\ttime ! false\n\ttime a | b\n\t! time a\n\ttime\n}\n");
	expect_round_trip("f() { nocorrect ls; x=1 nocorrect echo; }",
	                  "f () {\n\tls\n\tx=1 echo\n}\n");
	expect_round_trip("f() { coproc { cat }; coproc a | b }",
	                  "f () {\n\tcoproc {\n\t\tcat\n\t}\n\tcoproc a | b\n}\n");
	expect_round_trip("f() { cat <<-HERE |& cat\n\tFOO\n\tHERE\n}",
	                  "f () {\n\tcat <<HERE 2>&1 | cat\nFOO\nHERE\n}\n");
}

TEST(Deparse, HereDocuments) {
	expect_round_trip("f() { cat <<E\nhello $x\nE\ncat <<-'Q'\n\tlit\n\tQ\ncat <<<\"s\"; }",
	                  "f () {\n\tcat <<E\nhello $x\nE\n\tcat <<'Q'\nlit\nQ\n\tcat <<< \"s\"\n}\n");
	expect_round_trip("f() { cat <<A <<B; echo after\na\nA\nb\nB\n}");
	expect_round_trip("f() { if a; then cat <<E\nx\nE\nfi; }");
}

TEST(Deparse, ConditionalsAndArithmetic) {
	expect_round_trip("f() { [[ -f a && ( b == c || ! -n d ) ]]; [[ a || b && c ]]; [[ ! ! a ]]; }",
	                  "f () {\n\t[[ -f a && ( b == c || ! -n d ) ]]\n\t[[ -n a || ( -n b && -n c ) ]]\n"
	                  "\t[[ ! ( ! -n a ) ]]\n}\n");
	expect_round_trip("f() { [[ a < b ]]; [[ $x =~ ^re ]]; [[ a = b* ]]; (( x = 1 + 2 )); }");
}

TEST(Deparse, NestedDefinitions) {
	expect_round_trip("f() { function inner { echo in; }; g() echo x; p1 p2 () { echo; }; }");
}

TEST(Deparse, LineContinuationsComeOutOutsideSingleQuotes) {
	expect_round_trip("f() { echo a\\\nb \"c\\\nd\" 'e\\\nf' $'g\\\nh'; }",
	                  "f () {\n\techo ab \"cd\" 'e\\\nf' $'g\\\nh'\n}\n");
}

TEST(Deparse, IndentWithSpacesAndFlags) {
	lesh::tl::buffer_pool pool{1024 * 64};
	const zsh_grammar grammar;
	const tree t = parse(pool, "f() { if a; then b; fi; }", &grammar);
	const node& def = t[t.child_of(t[t.root()], 0)];
	lesh::tl::string out;
	deparse_options o;
	o.indent_spaces = 2;
	o.traced = true;
	deparse_function(out, "f", t, t.child_of(def, 0), o);
	EXPECT_EQ(out.view(), "f () {\n  # traced\n  if a\n  then\n    b\n  fi\n}\n");
	lesh::tl::string body;
	deparse_body(body, t, t.child_of(def, 0), 1);
	EXPECT_EQ(body.view(), "\tif a\n\tthen\n\t\tb\n\tfi");
}

} // namespace
