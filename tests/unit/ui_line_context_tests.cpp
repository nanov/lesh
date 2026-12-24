#include "ui/line_context.h"

#include "leshper/abi.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "runtime/shell_state.h"
#include "ui/completion.h"
#include "ui/editor_host.h"
#include "ui/reactors.h"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

// The line's one parse (#455): who makes it, how long it may be read, and what
// a command stands for through its aliases (#456).

using namespace lesh;
using namespace lesh::leshper;
using namespace lesh::ui;

namespace {

state typed(std::string_view line) {
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), line);
	s.cursor = s.buffer.end_position();
	s.gen.bump();
	return s;
}

class counted_aliases final : public syntax::alias_source {
public:
	bool lookup_alias(std::string_view name, std::string_view& value) const override {
		++lookups;
		const auto found = table.find(std::string{name});
		if (found == table.end())
			return false;
		value = found->second;
		return true;
	}
	std::map<std::string, std::string> table;
	mutable int lookups = 0;
};

} // namespace

TEST(UiLineContext, ATextIsParsedOnceWhoeverAsks) {
	line_context lines;
	const line_context::handle first = lines.follow("git status", 1);
	EXPECT_EQ(lines.parses(), 1u);
	EXPECT_EQ(lines.get(first), &lines.read("git status"));
	EXPECT_EQ(&lines.at("git status", 3).tree, lines.get(first));
	EXPECT_EQ(&lines.at("git status", 8).tree, lines.get(first));
	// Another generation with the same text is the same line.
	const line_context::handle again = lines.follow("git status", 2);
	EXPECT_EQ(again.generation(), 2u);
	EXPECT_EQ(lines.get(again), lines.get(first));
	EXPECT_EQ(lines.parses(), 1u);
	(void)lines.follow("git statu", 3);
	EXPECT_EQ(lines.parses(), 2u);
}

TEST(UiLineContext, AHandlePastItsLineIsStale) {
	line_context lines;
	EXPECT_EQ(lines.get({}), nullptr);
	const line_context::handle first = lines.follow("one", 1);
	EXPECT_EQ(lines.get({}), nullptr);
	const line_context::handle second = lines.follow("two", 2);
	EXPECT_EQ(lines.get(first), nullptr);
	ASSERT_NE(lines.get(second), nullptr);
	EXPECT_EQ(lines.get(second)->source(), "two");
	(void)lines.follow("three", 3);
	(void)lines.follow("one", 4);
	EXPECT_EQ(lines.get(first), nullptr) << "the text is back, its first parse is not";
}

// A key completes a text it is still staging while the highlighter is parked in
// the middle of the line before it.
TEST(UiLineContext, AReadLeavesTheLinesTreeToWhoIsInTheMiddleOfIt) {
	line_context lines;
	const line_context::handle line = lines.follow("echo $(ls -l) | cat", 1);
	const syntax::tree* const held = lines.get(line);
	for (const char* other : {"echo a", "echo ab", "echo abc", "", "echo a"})
		EXPECT_EQ(lines.read(other).source(), other);
	EXPECT_EQ(lines.get(line), held);
	EXPECT_EQ(held->source(), "echo $(ls -l) | cat");
	EXPECT_EQ(held->sub_parse_count(), 1u);
	// And the last one read becomes the line without another parse.
	const std::size_t parses = lines.parses();
	const line_context::handle next = lines.follow("echo a", 2);
	EXPECT_EQ(lines.parses(), parses);
	EXPECT_EQ(lines.get(line), nullptr);
	EXPECT_EQ(lines.get(next)->source(), "echo a");
}

TEST(UiLineContext, TheGrammarIsPartOfTheKey) {
	line_context lines;
	lines.set_grammar(0);
	EXPECT_TRUE(lines.read("repeat 3 echo x").token_count() > 0);
	EXPECT_EQ(lines.at("repeat 3 ec", 11).facts.role, syntax::cursor_role::argument);
	lines.set_grammar(typed_grammar{}.options);
	EXPECT_EQ(lines.at("repeat 3 ec", 11).facts.role, syntax::cursor_role::command_name);
}

// What `disable -r` switched off (#347) is no reserved word on the typed line,
// in a `$( )` neither, and `alias -s` changes nothing on it.
TEST(UiLineContext, AWordSwitchedOffIsOneOnTheTypedLineToo) {
	runtime::shell_state state;
	line_context lines;
	ASSERT_TRUE(state.set_disabled('r', "repeat", true));
	state.set_suffix_alias("txt", "print");
	lines.set_grammar(state.grammar_options(), &state);
	EXPECT_EQ(lines.at("repeat 3 ec", 11).facts.role, syntax::cursor_role::argument);
	EXPECT_EQ(lines.at("echo $(repeat 3 ec", 18).facts.role, syntax::cursor_role::argument);
	EXPECT_EQ(lines.at("echo $(a.txt; if ec", 19).facts.role, syntax::cursor_role::command_name);
	// The bit alone does not say which words: the same line is parsed again.
	ASSERT_TRUE(state.set_disabled('r', "if", true));
	lines.set_grammar(state.grammar_options(), &state);
	EXPECT_EQ(lines.at("echo $(a.txt; if ec", 19).facts.role, syntax::cursor_role::argument);
	ASSERT_TRUE(state.set_disabled('r', "if", false));
	ASSERT_TRUE(state.set_disabled('r', "repeat", false));
	lines.set_grammar(state.grammar_options(), &state);
	EXPECT_EQ(lines.at("echo $(repeat 3 ec", 18).facts.role, syntax::cursor_role::command_name);
}

TEST(UiLineContext, NoSubscriberNoParse) {
	line_context lines;
	registry reg;
	loop_harness loop{reg};
	lines.attach(&reg);
	(void)loop.react(typed("echo a"), LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(lines.parses(), 0u);
	EXPECT_TRUE(reg.reactors.empty());

	struct seen {
		std::vector<std::string> lines;
	} got;
	lines.subscribe(&got, [](void* self, line_context& from, line_context::handle line) {
		static_cast<seen*>(self)->lines.emplace_back(from.get(line)->source());
	});
	const std::uint64_t registered = reg.reactors_generation;
	(void)loop.react(typed("echo a"), LESH_EVENT_BUFFER_CHANGED);
	(void)loop.react(typed("echo ab"), LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(got.lines, (std::vector<std::string>{"echo a", "echo ab"}));
	EXPECT_EQ(lines.parses(), 2u);
	// A cursor that moves asks nobody.
	(void)loop.react(typed("echo ab"), LESH_EVENT_CURSOR_MOVED);
	EXPECT_EQ(lines.parses(), 2u);
	// Subscribing again replaces the function and registers nothing.
	lines.subscribe(&got, [](void*, line_context&, line_context::handle) {});
	EXPECT_EQ(reg.reactors_generation, registered);

	lines.unsubscribe(&got);
	EXPECT_TRUE(reg.reactors.empty());
	(void)loop.react(typed("echo abc"), LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(lines.parses(), 2u);
}

// One key parses once: for the highlighter, a subscriber and a Tab.
TEST(UiLineContext, TheHighlighterAndCompletionReadTheSameParse) {
	line_context lines;
	owned_highlighter painter{&lines};
	environment_knowledge environment;
	shell_completer completer{&environment, posix_directory_reader()};
	completer.set_lines(&lines);
	editor_host host{&environment, &completer};
	registry reg;
	reg.host = &host;
	loop_harness loop{reg};
	(void)register_reactors(reg, painter.get());
	lines.attach(&reg);
	std::size_t told = 0;
	lines.subscribe(&told, [](void* count, line_context&, line_context::handle) {
		++*static_cast<std::size_t*>(count);
	});

	const std::string line = "if true; then echo $(ls -l";
	tl::vector<reactor_batch> batches = loop.react(typed(line), LESH_EVENT_BUFFER_CHANGED);
	std::size_t spans = 0;
	for (const reactor_batch& one : batches)
		spans += one.spans.size();
	EXPECT_GT(spans, 3u);
	EXPECT_EQ(told, 1u);
	EXPECT_EQ(lines.parses(), 1u);
	completion_result result;
	completer.complete({line, line.size()}, result);
	completer.complete({line, 17}, result);
	EXPECT_EQ(lines.parses(), 1u);
}

TEST(UiLineContext, AWordWithNoAliasCostsOneLookup) {
	line_context lines;
	counted_aliases aliases;
	aliases.table["g"] = "git";
	syntax::cursor_role role{};
	word_list words;
	const std::string plain = "git commit -m x --am";
	EXPECT_FALSE(lines.stands_for(lines.at(plain, plain.size()), aliases, role, words));
	EXPECT_EQ(aliases.lookups, 1);
	const std::string quoted = "\\g commit";
	EXPECT_FALSE(lines.stands_for(lines.at(quoted, quoted.size()), aliases, role, words));
	const std::string none = "";
	EXPECT_FALSE(lines.stands_for(lines.at(none, 0), aliases, role, words));

	const std::string line = "A=1 >f g -v 'a b' che";
	ASSERT_TRUE(lines.stands_for(lines.at(line, line.size()), aliases, role, words));
	EXPECT_EQ(role, syntax::cursor_role::argument);
	ASSERT_EQ(words.size(), 3u);
	EXPECT_EQ(words[0], "git");
	EXPECT_EQ(words[1], "-v");
	EXPECT_EQ(words[2], "a b");
}
