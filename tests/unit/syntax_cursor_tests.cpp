#include "syntax/cursor.h"

#include "leshtl/arena.h"
#include "syntax/parser.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Where a cursor stands in a parsed line (#455). A line is written with `|^|`
// at the cursor, and most of them are unfinished, because that is when it is
// asked.

using namespace lesh;
using namespace lesh::syntax;

namespace lesh::syntax {
std::ostream& operator<<(std::ostream& out, cursor_role role) {
	constexpr const char* kNames[] = {"none", "command_name", "argument", "redirect_target",
	                                  "assignment", "keyword", "construct_word", "here_doc"};
	return out << kNames[static_cast<std::size_t>(role)];
}
} // namespace lesh::syntax

namespace {

class zsh_grammar_source final : public alias_source {
public:
	bool lookup_alias(std::string_view name, std::string_view& value) const override {
		const auto found = regular.find(std::string{name});
		if (found == regular.end())
			return false;
		value = found->second;
		return true;
	}
	[[nodiscard]] std::uint16_t grammar_options() const noexcept override {
		return close_brace_ends_command | groups_in_words | zsh_loop_forms | short_loops | short_repeat
		       | alias_source::zsh_grammar | amp_redirects | process_substitution | equals_substitution
		       | posix_declarations_take_lists | brace_words;
	}
	std::map<std::string, std::string> regular;
};

struct located {
	explicit located(std::string_view marked) {
		const std::size_t mark = marked.find("|^|");
		EXPECT_NE(mark, std::string_view::npos) << marked;
		line.assign(marked.substr(0, mark));
		cursor = static_cast<std::uint32_t>(line.size());
		line.append(marked.substr(mark + 3));
		parsed.emplace(parse(pool, line, &grammar, parse_context::reactor));
		facts = locate(*parsed, cursor);
	}
	[[nodiscard]] std::string word() const { return line.substr(facts.word.offset, facts.word.length); }
	[[nodiscard]] std::string command() const {
		return facts.command == no_node ? "" : std::string{parsed->text_of((*parsed)[facts.command])};
	}
	[[nodiscard]] std::vector<node_kind> around() const {
		enclosing_construct held[8];
		std::vector<node_kind> out;
		const std::size_t count = enclosing_constructs(*parsed, facts, cursor, held);
		for (std::size_t i = 0; i < count; ++i)
			out.push_back(held[i].kind);
		return out;
	}

	tl::buffer_pool pool{1 << 16};
	zsh_grammar_source grammar;
	std::string line;
	std::uint32_t cursor = 0;
	std::optional<tree> parsed;
	cursor_facts facts;
};

void expect_role(cursor_role role, std::initializer_list<const char*> lines) {
	for (const char* line : lines)
		EXPECT_EQ(located{line}.facts.role, role) << line;
}

} // namespace

TEST(SyntaxCursor, ACommandsNameIsOneWhereverTheGrammarExpectsACommand) {
	expect_role(cursor_role::command_name,
	            {"|^|", "gi|^|", "|^|git", "ls | gre|^|", "ls |  |^|", "ls && |^|", "a; |^|b", "a\n|^|",
	             "a & |^|", "A=1 gi|^|", "A=1 |^|", ">out gi|^|", ">out |^|", "if tru|^|", "if |^|",
	             "if true; then l|^|", "if a; then b; elif |^|", "if a; then b; else |^|",
	             "while |^|", "while a; do |^|", "for x in a; do e|^|", "until fa|^|", "! |^|", "! l|^|",
	             "{ |^|", "{ l|^|", "(l|^|", "(|^|", "((1)); |^|", "time |^|", "time l|^|", "coproc l|^|",
	             "repeat 3 |^|", "repeat 3 e|^|", "nocorrect l|^|", "f() { l|^|", "f() l|^|",
	             "function f { l|^|", "case x in a) l|^|", "case x in a) |^|", "echo $(l|^|",
	             "echo $(|^|", "echo \"a $(l|^|", "echo `l|^|", "diff <(l|^|", "for ((;;)); do e|^|",
	             "(a) |^|", "{ a; } always { l|^|"});
}

TEST(SyntaxCursor, AnArgumentKnowsItsCommand) {
	const std::pair<const char*, const char*> kCases[] = {
		{"git che|^|", "git che"},
		{"git |^|", "git"},
		{"git |^|status", "git status"},
		{"a; git x |^|; b", "git x"},
		{"a | git x|^| | b", "git x"},
		{"A=1 git x|^|", "A=1 git x"},
		{"git <in |^|", "git <in"},
		{"if true; then ls -l|^|", "ls -l"},
		{"echo $(ls -|^|", "ls -"},
		{"echo $(ls -|^|) b", "ls -"},
		{"echo $(a $(ls -|^|", "ls -"},
		{"echo \"$(a | ls |^|)\" b", "ls"},
		{"time ls -|^|", "ls -"},
		{"[[ -f a && b|^|", "[[ -f a && b"},
		{"cat <<E\nx\nE\nls f|^|", "ls f"},
	};
	for (const auto& [line, command] : kCases) {
		const located at{line};
		EXPECT_EQ(at.facts.role, cursor_role::argument) << line;
		EXPECT_EQ(at.command(), command) << line;
	}
	// After the substitution the word is the outer command's.
	EXPECT_EQ(located{"echo $(ls -) b|^|"}.command(), "echo $(ls -) b");
}

TEST(SyntaxCursor, TheOtherRoles) {
	expect_role(cursor_role::redirect_target,
	            {"ls >|^|", "ls > ou|^|", "> o|^|", "ls 2>|^|", "cat <<<|^|", "cat <<E|^|", "ls &>|^|"});
	expect_role(cursor_role::assignment, {"A=|^|", "A=b|^|", "x[1]=f|^|", "x+=f|^|", "A=1 B=|^|"});
	expect_role(cursor_role::keyword, {"i|^|f", "if|^|", "if a; then|^|", "for x i|^|n a", "while|^|"});
	expect_role(cursor_role::construct_word,
	            {"for |^|", "for x|^|", "for x in |^|", "for x in a |^|", "for x in a b|^|", "case |^|",
	             "case $x|^|", "case x in |^|", "case x in\n|^|", "case x in a|^|", "case x in a||^|",
	             "case x in a) b;; |^|", "case x in a) b;;\n|^|", "f=(|^|", "f=(a |^|", "f=(a b|^|",
	             "local f=(a|^|", "export f=(a|^|", "readonly -a f=(|^|",
	             "function |^|", "function f|^|", "select x in |^|", "for x (a |^|"});
	expect_role(cursor_role::here_doc,
	            {"cat <<E\n|^|", "cat <<E\nab|^|", "cat <<E\nab cd|^|\nE\nls", "cat <<E\nab\nE|^|"});
	expect_role(cursor_role::none, {"ls # not|^|", "ls &|^|& b", "((1 +|^| 2))"});
}

TEST(SyntaxCursor, TheWordIsWholeAndEmptyWhereOneWouldBegin) {
	EXPECT_EQ(located{"git che|^|ckout x"}.word(), "checkout");
	EXPECT_EQ(located{"git 'a b|^|"}.word(), "'a b");
	EXPECT_EQ(located{"git |^|"}.word(), "");
	EXPECT_EQ(located{"git |^|"}.facts.token, no_token);
	EXPECT_EQ(located{"cat <<E\nab cd|^|"}.word(), "cd");
	const located inner{"echo \"$(ls fo|^|)\""};
	EXPECT_EQ(inner.word(), "fo");
	EXPECT_NE(inner.facts.interior, no_interior);
	EXPECT_EQ(located{"echo a|^|"}.facts.interior, no_interior);
}

TEST(SyntaxCursor, WhatIsAroundItInnermostFirst) {
	using kinds = std::vector<node_kind>;
	EXPECT_EQ(located{"ls|^|"}.around(), kinds{});
	EXPECT_EQ(located{"if true; then ls|^|"}.around(), kinds{node_kind::if_clause});
	EXPECT_EQ(located{"if true; then ls |^|"}.around(), kinds{node_kind::if_clause});
	EXPECT_EQ(located{"if true; then for x in a; do e|^|"}.around(),
	          (kinds{node_kind::for_loop, node_kind::if_clause}));
	EXPECT_EQ(located{"{ a; }; l|^|"}.around(), kinds{});
	EXPECT_EQ(located{"while a; do echo $(b | c|^|"}.around(),
	          (kinds{node_kind::program, node_kind::while_loop}));
	EXPECT_EQ(located{"echo $( (l|^|"}.around(), (kinds{node_kind::subshell, node_kind::program}));
}

TEST(SyntaxCursor, AfterATextParsedWithItsAliases) {
	const auto after = [](std::string_view text, std::map<std::string, std::string> aliases,
	                      std::string* command = nullptr) {
		tl::buffer_pool pool{1 << 16};
		zsh_grammar_source source;
		source.regular = std::move(aliases);
		const tree parsed = parse(pool, text, &source, parse_context::reactor);
		const cursor_facts at = locate_after(parsed);
		if (command != nullptr && at.command != no_node) {
			const node& n = parsed[at.command];
			command->clear();
			for (std::uint32_t i = 0; i < n.children_count; ++i)
				command->append(parsed.text_of(parsed[parsed.child_of(n, i)])).append("/");
		}
		return at.role;
	};
	std::string command;
	EXPECT_EQ(after("g ", {{"g", "git"}}, &command), cursor_role::argument);
	EXPECT_EQ(command, "git/");
	EXPECT_EQ(after("g -v ", {{"g", "a && git x"}}, &command), cursor_role::argument);
	EXPECT_EQ(command, "git/x/-v/");
	EXPECT_EQ(after("g ", {{"g", "a;"}}), cursor_role::command_name);
	EXPECT_EQ(after("g ", {{"g", "a |"}}), cursor_role::command_name);
	EXPECT_EQ(after("g ", {{"g", "while true; do"}}), cursor_role::command_name);
	EXPECT_EQ(after("g ", {{"g", "a >"}}), cursor_role::redirect_target);
	EXPECT_EQ(after("g ", {{"g", ""}}), cursor_role::command_name);
}

// Every beginning of a line, and every place in it: there is an answer, its word
// holds the cursor, and the sanitizers have nothing to say.
TEST(SyntaxCursor, EveryPrefixAndEveryCursorHasAnAnswer) {
	for (const std::string_view line : {
			std::string_view{"if a; then b 'c d' | e >f; elif ! g; then h; else { i; } fi && j &"},
			std::string_view{"case $x in\n(a|b) c;; d) e;& *) f;; esac; for x in a b; do c $x; done"},
			std::string_view{"f=(a b) g[1]=c h+=d local i=(j k) >l; [[ -f a && ( b = c ) ]] || m"},
			std::string_view{"echo \"a $(b `c d` | e $(f <(g h) )) i\" ${j:-k} $((1+2)) # l"},
			std::string_view{"cat <<A <<-B x\n$(a) b\nA\n\tc\nB\nd e; f() { g; }; function h { i }"},
			std::string_view{"repeat 3 { a }; { b } always { c }; select d (e f) { g }; time coproc h;;"},
	     }) {
		for (std::size_t length = 0; length <= line.size(); ++length) {
			const std::string text{line.substr(0, length)};
			tl::buffer_pool pool{1 << 16};
			const zsh_grammar_source grammar;
			const tree parsed = parse(pool, text, &grammar, parse_context::reactor);
			(void)locate_after(parsed);
			for (std::uint32_t cursor = 0; cursor <= length; ++cursor) {
				const cursor_facts at = locate(parsed, cursor);
				ASSERT_LE(at.word.offset, cursor) << text;
				ASSERT_GE(at.word.end(), cursor) << text;
				enclosing_construct around[4];
				ASSERT_LE(enclosing_constructs(parsed, at, cursor, around), 4u);
			}
		}
	}
}
