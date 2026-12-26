// The zsh widgets a .zshrc binds that lesh had no action for (#374).
//
// Each action is run through the loop's own `invoke`, so what is asserted is
// the registered built-in. The expectations are zsh 5.9's widgets as its C
// reads (zle_word.c, zle_misc.c, zle_hist.c) and its contrib functions; where
// lesh differs on purpose the test says so.

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/host.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"

#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace lesh::leshper;

namespace {

// A host with a history (newest first) and a
// completer that offers `candidates` over the whole buffer.
class widget_host final : public host {
public:
	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion& what,
	                             completion_candidates& answer) override {
		if (candidates.empty())
			return false;
		answer = completion_candidates{what.computed_against, candidates.data(),
		                               candidates.size(), 0, completing_length};
		return true;
	}
	// A query walk's entries are the ones CONTAINING the query, in history
	// order: the host's real order is `UiHistoryQuery*`'s, and what is asserted
	// here is what the editor asks. The query comes with the fresh question
	// only, and is held for the rest of the walk, as `editor_host` holds it.
	[[nodiscard]] bool carry_out(const want_history& what, history_entry& answer) override {
		++history_questions;
		queries.emplace_back(what.query);
		fresh.push_back(what.fresh);
		if (what.fresh)
			held_query.assign(what.query);
		std::size_t seen = 0;
		for (const std::string& one : history) {
			if (!held_query.empty() && one.find(held_query) == std::string::npos)
				continue;
			if (++seen == what.index) {
				answer = history_entry{what.computed_against, one.data(), one.size()};
				return true;
			}
		}
		return false;
	}

	std::vector<std::string> history;
	std::vector<pager_candidate> candidates;
	std::size_t completing_length = 0;
	std::size_t history_questions = 0;
	std::vector<std::string> queries;
	std::vector<bool> fresh;
	std::string held_query;
};

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
std::size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

std::string killed(const state& s) {
	const auto* entry = s.kills.get(kill_store::unnamed);
	return entry == nullptr ? std::string{"<nothing>"} : std::string{entry->text};
}

// A state wired to `door`, holding `text` with the cursor at byte `at` (the end
// when omitted).
state with(widget_host& door, std::string_view text, std::size_t at = std::string_view::npos) {
	state s;
	context_of(s).actions().host = &door;
	if (!text.empty()) {
		apply_edit(s, s.cursor, s.cursor, text);
		s.undo.break_coalescing();
	}
	s.cursor = position::from_byte_offset(at == std::string_view::npos ? text.size() : at);
	return s;
}

action_result run(state& s, std::string_view name, std::int64_t count = 0) {
	loop_harness loop(context_of(s).actions());
	invocation how{};
	if (count > 0) {
		how.numeric_argument = count;
		how.has_numeric_argument = true;
	}
	action_result result = loop.invoke(s, name, how);
	EXPECT_EQ(result.status, LESH_OK) << name;
	return result;
}

template <typename Alternative>
std::size_t count_of(const effects& produced) {
	std::size_t found = 0;
	for (const effect& one : produced)
		if (std::holds_alternative<Alternative>(one))
			++found;
	return found;
}

} // namespace

// ===========================================================================
// Words: $WORDCHARS
// ===========================================================================

TEST(LeshperZshWords, BackwardWordUsesTheDefaultWordcharsWhenItIsUnset) {
	widget_host door;
	state s = with(door, "echo foo/bar baz");
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 13u);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 5u) << "`/` is in the default $WORDCHARS: one word";
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 0u);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST(LeshperZshWords, ThePushedWordcharsIsWhatTheNextPressUsesAndEmptyIsEmpty) {
	widget_host door;
	state s = with(door, "echo foo/bar");
	lesh_registry& reg = context_of(s).actions();
	ASSERT_EQ(lesh_word_chars_set(&reg, "", 0), LESH_OK);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 9u) << "with no $WORDCHARS a slash separates";
	ASSERT_EQ(lesh_word_chars_set(&reg, "/", 1), LESH_OK);
	s.cursor = position::from_byte_offset(12);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 5u) << "a new value is seen at the next press";
	ASSERT_EQ(lesh_word_chars_set(&reg, "", 0), LESH_OK);
	ASSERT_EQ(lesh_word_chars_set(&reg, nullptr, 0), LESH_OK);
	s.cursor = position::from_byte_offset(12);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 5u) << "null is unset: zsh's default, which has `/`";
}

TEST(LeshperZshWords, TheSetterBuildsOneBitPerByte) {
	lesh_registry reg;
	EXPECT_EQ(reg.word_chars, word_chars_table(kDefaultWordChars)) << "starts as zsh's default";
	ASSERT_EQ(lesh_word_chars_set(&reg, ",", 1), LESH_OK);
	const auto has = [&reg](unsigned char c) {
		return ((reg.word_chars[c >> 6] >> (c & 63)) & 1) != 0;
	};
	EXPECT_TRUE(has(','));
	EXPECT_FALSE(has('/')) << "a value replaces the default, it does not add to it";
	EXPECT_FALSE(has(' '));
	EXPECT_TRUE(has('a') && has('Z') && has('0') && has('9'));
	EXPECT_TRUE(has(0x80) && has(0xFF)) << "non-ASCII is always a word byte";
	EXPECT_FALSE(has('_'));
	EXPECT_EQ(lesh_word_chars_set(&reg, nullptr, 1), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_word_chars_set(nullptr, ",", 1), LESH_ERR_INVAL);
	EXPECT_TRUE(has(',')) << "a refused call writes nothing";
	ASSERT_EQ(lesh_word_chars_set(&reg, nullptr, 0), LESH_OK);
	EXPECT_EQ(reg.word_chars, word_chars_table(kDefaultWordChars));
}

TEST(LeshperZshWords, ACharacterOutsideWordcharsSeparatesAndACountRepeats) {
	widget_host door;
	state s = with(door, "a,b c:d");
	run(s, "backward_word", 2);
	EXPECT_EQ(cursor_of(s), 4u) << "`:` and `,` are not in the default set";
}

TEST(LeshperZshWords, NonAsciiIsAWordCharacter) {
	widget_host door;
	state s = with(door, "x \xD0\xB4\xD0\xB0\xE2\x80\x94y");  // "x да—y"
	ASSERT_EQ(lesh_word_chars_set(&context_of(s).actions(), "", 0), LESH_OK);
	run(s, "backward_word");
	EXPECT_EQ(cursor_of(s), 2u) << "the em dash is non-ASCII and joins the word";
}

TEST(LeshperZshWords, KillWordKillsToTheEndOfTheNextWord) {
	widget_host door;
	state s = with(door, "echo foo bar", 4);
	run(s, "kill_word");
	EXPECT_EQ(text_of(s), "echo bar");
	EXPECT_EQ(cursor_of(s), 4u);
	EXPECT_EQ(killed(s), " foo");
	run(s, "kill_word");
	EXPECT_EQ(text_of(s), "echo");
	run(s, "kill_word");
	EXPECT_EQ(text_of(s), "echo") << "nothing ahead, nothing killed";
}

TEST(LeshperZshWords, KillWordInsideAWordKillsItsRest) {
	widget_host door;
	state s = with(door, "cd src/leshper now", 4);
	run(s, "kill_word");
	EXPECT_EQ(text_of(s), "cd s now");
	EXPECT_EQ(killed(s), "rc/leshper");
}

// ===========================================================================
// Lines and characters
// ===========================================================================

TEST(LeshperZshLines, KillWholeLineTakesTheLineAndItsNewline) {
	widget_host door;
	state s = with(door, "one\ntwo\nthree", 5);
	run(s, "kill_whole_line");
	EXPECT_EQ(text_of(s), "one\nthree");
	EXPECT_EQ(cursor_of(s), 4u);
	EXPECT_EQ(killed(s), "two\n");
	run(s, "kill_whole_line");
	EXPECT_EQ(text_of(s), "one\n") << "the last line keeps the newline before it";
	EXPECT_EQ(killed(s), "three");
}

TEST(LeshperZshLines, KillWholeLineAtTheVeryEndStepsBackFirst) {
	widget_host door;
	state s = with(door, "a\n");
	run(s, "kill_whole_line");
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(killed(s), "a\n");
	state one = with(door, "abc", 1);
	run(one, "kill_whole_line");
	EXPECT_EQ(text_of(one), "");
}

TEST(LeshperZshLines, DeleteCharDeletesTheClusterUnderTheCursor) {
	widget_host door;
	state s = with(door, "e\xCC\x81x", 0);  // e + combining acute, then x
	run(s, "delete_char");
	EXPECT_EQ(text_of(s), "x") << "a cluster, not a byte";
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(killed(s), "<nothing>") << "Delete does not kill";
	state end = with(door, "abc");
	const action_result nothing = run(end, "delete_char");
	EXPECT_EQ(text_of(end), "abc");
	EXPECT_TRUE(nothing.produced.empty());
	state empty = with(door, "");
	run(empty, "delete_char");
	EXPECT_EQ(text_of(empty), "");
	state counted = with(door, "abcd", 0);
	run(counted, "delete_char", 3);
	EXPECT_EQ(text_of(counted), "d");
}

TEST(LeshperZshLines, DeleteCharOrListIsEndOfFileOnAnEmptyLineAndDeleteElsewhere) {
	widget_host door;
	state s = with(door, "");
	lesh_action_register(
		&context_of(s).actions(), "end_of_file",
		[](lesh_editor* editor, const lesh_invocation*, void*) -> std::int32_t {
			return lesh_exit(editor, 0);
		},
		nullptr);
	const action_result eof = run(s, "delete_char_or_list");
	EXPECT_EQ(count_of<end_of_file>(eof.produced), 1u);

	state middle = with(door, "abc", 1);
	run(middle, "delete_char_or_list");
	EXPECT_EQ(text_of(middle), "ac");

	state unbound = with(door, "");
	const action_result none = run(unbound, "delete_char_or_list");
	EXPECT_EQ(count_of<end_of_file>(none.produced), 0u)
		<< "no `end_of_file` registered: the key does nothing";
}

TEST(LeshperZshLines, DeleteCharOrListAtTheEndListsWithoutInserting) {
	widget_host door;
	door.candidates = {pager_candidate{lesh::tl::small_string{"alpha"}, pager_kind::word},
	                   pager_candidate{lesh::tl::small_string{"alps"}, pager_kind::word}};
	door.completing_length = 2;
	state s = with(door, "al");
	run(s, "delete_char_or_list");
	EXPECT_EQ(text_of(s), "al") << "listing inserts nothing, not even `alp`";
	EXPECT_TRUE(s.pager.open);
}

TEST(LeshperZshLines, ClearScreenAsksTheHostAndLeavesTheLine) {
	widget_host door;
	state s = with(door, "echo hi", 2);
	run(s, "clear_screen");
	EXPECT_TRUE(context_of(s).actions().clear_screen_pending);
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_EQ(cursor_of(s), 2u);
}

TEST(LeshperZshLines, TransposeCharsSwapsClustersAndMovesPastThem) {
	widget_host door;
	state s = with(door, "abc", 1);
	run(s, "transpose_chars");
	EXPECT_EQ(text_of(s), "bac");
	EXPECT_EQ(cursor_of(s), 2u);
	state end = with(door, "abc");
	run(end, "transpose_chars");
	EXPECT_EQ(text_of(end), "acb") << "at the end, the last two";
	state start = with(door, "abc", 0);
	run(start, "transpose_chars");
	EXPECT_EQ(text_of(start), "bac") << "at the start, the first two";
	EXPECT_EQ(cursor_of(start), 2u);
	state cluster = with(door, "xe\xCC\x81");
	run(cluster, "transpose_chars");
	EXPECT_EQ(text_of(cluster), "e\xCC\x81x") << "the accent travels with its e";
	state one = with(door, "a");
	run(one, "transpose_chars");
	EXPECT_EQ(text_of(one), "a");
}

TEST(LeshperZshLines, TransposeWordsSwapsTheWordAtOrAfterTheCursorWithTheOneBefore) {
	widget_host door;
	state s = with(door, "ls foo bar");
	run(s, "transpose_words");
	EXPECT_EQ(text_of(s), "ls bar foo") << "no word ahead: the last two";
	EXPECT_EQ(cursor_of(s), 10u);
	state ahead = with(door, "ls foo  bar baz", 6);
	run(ahead, "transpose_words");
	EXPECT_EQ(text_of(ahead), "ls bar  foo baz") << "the gap between them stays";
	EXPECT_EQ(cursor_of(ahead), 11u);
	state lone = with(door, "foo");
	run(lone, "transpose_words");
	EXPECT_EQ(text_of(lone), "foo");
}

TEST(LeshperZshLines, TheCaseWordsMapAsciiFromTheCursorToTheEndOfTheWord) {
	widget_host door;
	state s = with(door, "echo hello world", 4);
	run(s, "up_case_word");
	EXPECT_EQ(text_of(s), "echo HELLO world");
	EXPECT_EQ(cursor_of(s), 10u);
	run(s, "capitalize_word");
	EXPECT_EQ(text_of(s), "echo HELLO World");
	s.cursor = position::from_byte_offset(0);
	run(s, "down_case_word", 2);
	EXPECT_EQ(text_of(s), "echo hello World");
	state digits = with(door, "12abC", 0);
	run(digits, "capitalize_word");
	EXPECT_EQ(text_of(digits), "12Abc") << "the first LETTER is the one raised";
	state accented = with(door, "\xC3\xA9" "COLE", 0);  // "éCOLE"
	run(accented, "capitalize_word");
	EXPECT_EQ(text_of(accented), "\xC3\xA9" "cole")
		<< "a non-ASCII first letter keeps its case and is still the first";
}

// ===========================================================================
// History searches
// ===========================================================================

TEST(LeshperZshHistory, BeginningSearchKeepsTheCursorAndSkipsShorterAndEqualLines) {
	widget_host door;
	door.history = {"git status", "git", "ls", "git commit", "gitk"};
	state s = with(door, "git");
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "git status");
	EXPECT_EQ(cursor_of(s), 3u);
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "git commit") << "`git` is not longer than the prefix";
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "gitk");
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "gitk") << "nothing older matches: it stays";
	run(s, "history_beginning_search_forward");
	EXPECT_EQ(text_of(s), "git commit");
	run(s, "history_beginning_search_forward");
	EXPECT_EQ(text_of(s), "git status");
	run(s, "history_beginning_search_forward");
	EXPECT_EQ(text_of(s), "git") << "past the newest match, the line that was typed";
	EXPECT_EQ(cursor_of(s), 3u);
}

TEST(LeshperZshHistory, HistorySearchMatchesTheFirstWordAndLandsAtTheEnd) {
	widget_host door;
	door.history = {"gitk", "git status", "ls", "git log -p"};
	state s = with(door, "git commit", 2);
	run(s, "history_search_backward");
	EXPECT_EQ(text_of(s), "git status") << "the prefix is `git ` - `gitk` is another word";
	EXPECT_EQ(cursor_of(s), 10u);
	run(s, "history_search_backward");
	EXPECT_EQ(text_of(s), "git log -p");
	run(s, "history_search_forward");
	EXPECT_EQ(text_of(s), "git status");
}

TEST(LeshperZshHistory, ADuplicateOfTheShownLineIsOneStep) {
	widget_host door;
	door.history = {"ls x", "ls x", "ls y"};
	state s = with(door, "ls");
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "ls x");
	run(s, "history_beginning_search_backward");
	EXPECT_EQ(text_of(s), "ls y");
}

TEST(LeshperZshHistory, UpLineOrBeginningSearchKeepsTheTypedPrefixAcrossPresses) {
	widget_host door;
	door.history = {"git status", "ls", "git commit"};
	state s = with(door, "git");
	run(s, "up_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "git status");
	EXPECT_EQ(cursor_of(s), 10u) << "the contrib widget leaves the cursor at the end";
	run(s, "up_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "git commit") << "still `git`, not `git status`";
	run(s, "down_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "git status");
	run(s, "down_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "git");
}

TEST(LeshperZshHistory, UpLineOrBeginningSearchMovesBetweenLinesFirst) {
	widget_host door;
	door.history = {"echo recalled"};
	state s = with(door, "for x in a\ndo echo");
	run(s, "up_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "for x in a\ndo echo") << "the line above, not the history";
	EXPECT_LT(cursor_of(s), 11u);
	EXPECT_EQ(door.history_questions, 0u);
	s.cursor = position::from_byte_offset(0);
	run(s, "down_line_or_beginning_search");
	EXPECT_GE(cursor_of(s), 11u);
}

TEST(LeshperZshHistory, AnEditEndsTheSearchAndTheNextPressUsesTheNewPrefix) {
	widget_host door;
	door.history = {"git status", "make all", "git commit"};
	state s = with(door, "git");
	run(s, "up_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "git status");
	apply_edit(s, position{}, s.buffer.end_position(), "ma");
	run(s, "up_line_or_beginning_search");
	EXPECT_EQ(text_of(s), "make all");
}

// ===========================================================================
// The buffer stack, the suggestion, the menu
// ===========================================================================

TEST(LeshperZshStack, PushLineEmptiesTheBufferAndTheHostPutsItBack) {
	widget_host door;
	state s = with(door, "echo half done", 6);
	run(s, "push_line");
	EXPECT_EQ(text_of(s), "");
	ASSERT_EQ(context_of(s).actions().pushed.size(), 1u);
	EXPECT_TRUE(restore_pushed_line(s));
	EXPECT_EQ(text_of(s), "echo half done");
	EXPECT_EQ(cursor_of(s), 6u) << "the cursor comes back where it was";
	EXPECT_TRUE(context_of(s).actions().pushed.empty());
	EXPECT_FALSE(restore_pushed_line(s)) << "an empty stack restores nothing";
}

TEST(LeshperZshStack, PushLineOnAnEmptyLinePushesNothingAndRestoreNeedsAnEmptyBuffer) {
	widget_host door;
	state s = with(door, "");
	run(s, "push_line");
	EXPECT_TRUE(context_of(s).actions().pushed.empty());
	state t = with(door, "first");
	run(t, "push_line");
	apply_edit(t, position{}, position{}, "typed meanwhile");
	EXPECT_FALSE(restore_pushed_line(t)) << "the host clears the line first";
	EXPECT_EQ(context_of(t).actions().pushed.size(), 1u);
}

TEST(LeshperZshStack, ExecuteAutosuggestionAcceptsTheLine) {
	widget_host door;
	state s = with(door, "echo hi");
	lesh_action_register(
		&context_of(s).actions(), "accept_line",
		[](lesh_editor* editor, const lesh_invocation*, void*) -> std::int32_t {
			return lesh_accept_line(editor);
		},
		nullptr);
	const action_result ran = run(s, "execute_autosuggestion");
	EXPECT_EQ(count_of<line_accepted>(ran.produced), 1u);
	EXPECT_EQ(text_of(s), "echo hi") << "nothing suggested: the line runs as typed";
}

TEST(LeshperZshStack, ReverseMenuCompleteOpensTheMenuOnItsLastEntry) {
	widget_host door;
	door.candidates = {pager_candidate{lesh::tl::small_string{"alpha"}, pager_kind::word},
	                   pager_candidate{lesh::tl::small_string{"alps"}, pager_kind::word},
	                   pager_candidate{lesh::tl::small_string{"altar"}, pager_kind::word}};
	door.completing_length = 2;
	state s = with(door, "al");
	run(s, "reverse_menu_complete");
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.selected, 2u);
	run(s, "reverse_menu_complete");
	EXPECT_EQ(s.pager.selected, 1u) << "open, it walks back";
}

// ===========================================================================
// lesh's Up and Down (#374, owner 2026-12-20): the walk queried by the line
// ===========================================================================

TEST(LeshperUpSearch, TheArrowsAreTheQueryWalkAndControlPNIsThePlainOne) {
	state s;
	const keymap* emacs = context_of(s).keymaps().find(keymap_registry::emacs);
	const keymap* insert = context_of(s).keymaps().find(keymap_registry::vi_insert);
	ASSERT_NE(emacs, nullptr);
	ASSERT_NE(insert, nullptr);
	const auto action = [](const keymap& map, std::string_view notation) -> std::string {
		std::string keys;
		EXPECT_TRUE(parse_key_notation(notation, keys));
		const lesh::tl::small_string* bound = map.action_for(keys);
		return bound == nullptr ? std::string{"<unbound>"} : std::string{bound->view()};
	};
	EXPECT_EQ(action(*emacs, "<Up>"), "up_line_or_search");
	EXPECT_EQ(action(*emacs, "<Down>"), "down_line_or_search");
	EXPECT_EQ(action(*insert, "<Up>"), "up_line_or_search");
	EXPECT_EQ(action(*insert, "<Down>"), "down_line_or_search");
	EXPECT_EQ(action(*emacs, "<C-p>"), "up_line_or_history");
}

// #418: what oh-my-zsh's lib/key-bindings binds and lesh had no key for.
TEST(LeshperZshWidgets, TheTerminalsOwnKeysAreBoundInBothInsertingKeymaps) {
	state s;
	const auto action = [&](std::string_view map, std::string_view notation) -> std::string {
		std::string keys;
		EXPECT_TRUE(parse_key_notation(notation, keys));
		const lesh::tl::small_string* bound = context_of(s).keymaps().find(map)->action_for(keys);
		return bound == nullptr ? std::string{"<unbound>"} : std::string{bound->view()};
	};
	for (const std::string_view map : {keymap_registry::emacs, keymap_registry::vi_insert}) {
		EXPECT_EQ(action(map, "<C-Right>"), "accept_suggestion_or_forward_word");
		EXPECT_EQ(action(map, "<C-Left>"), "backward_word");
		EXPECT_EQ(action(map, "<C-Del>"), "kill_word");
		EXPECT_EQ(action(map, "<PageUp>"), "up_line_or_history");
		EXPECT_EQ(action(map, "<PageDown>"), "down_line_or_history");
	}
	EXPECT_EQ(action(keymap_registry::emacs, "<A-Left>"), "backward_word");
	EXPECT_EQ(action(keymap_registry::vi_insert, "<A-Left>"), "<unbound>");
}

TEST(LeshperUpSearch, TheTypedTextGoesOnceWithTheQuestionThatStartsTheWalk) {
	widget_host door;
	door.history = {"git status", "ls", "make git", "git commit"};
	state s = with(door, "git");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "git status");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "make git");
	run(s, "down_line_or_search");
	EXPECT_EQ(text_of(s), "git status");
	run(s, "down_line_or_search");
	EXPECT_EQ(text_of(s), "git") << "the typed text comes back below the newest match";
	EXPECT_EQ(cursor_of(s), 3u);
	ASSERT_EQ(door.queries.size(), 3u) << "the draft costs no question";
	EXPECT_EQ(door.queries, (std::vector<std::string>{"git", "", ""}))
		<< "the host keeps the query; later questions are `match N` alone";
	EXPECT_EQ(door.fresh, (std::vector<bool>{true, false, false}));
}

TEST(LeshperUpSearch, AnEmptyLineAsksWithNoQuery) {
	widget_host door;
	door.history = {"one", "two"};
	state s = with(door, "");
	run(s, "up_line_or_search");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "two");
	ASSERT_EQ(door.queries.size(), 2u);
	EXPECT_EQ(door.queries[0], "");
	EXPECT_EQ(door.queries[1], "") << "the recalled `one` did not become a query";
}

TEST(LeshperUpSearch, AnEditEndsTheWalkAndTheNextUpQueriesTheNewText) {
	widget_host door;
	door.history = {"git status", "make all", "make"};
	state s = with(door, "git");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "git status");
	apply_edit(s, position{}, s.buffer.end_position(), "mak");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "make all");
	ASSERT_EQ(door.queries.size(), 2u);
	EXPECT_EQ(door.queries[1], "mak");
	EXPECT_TRUE(door.fresh[1]) << "a new walk, a new snapshot";
	run(s, "down_line_or_search");
	EXPECT_EQ(text_of(s), "mak");
}

TEST(LeshperUpSearch, NoMatchLeavesTheLineAndDownBeforeAnyUpDoesNothing) {
	widget_host door;
	door.history = {"ls"};
	state s = with(door, "git");
	run(s, "down_line_or_search");
	EXPECT_EQ(door.history_questions, 0u);
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "git");
	EXPECT_EQ(cursor_of(s), 3u);
}

TEST(LeshperUpSearch, AMultiLineBufferMovesBetweenItsLinesFirst) {
	widget_host door;
	door.history = {"for x"};
	state s = with(door, "for x in a\ndo echo");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "for x in a\ndo echo");
	EXPECT_LT(cursor_of(s), 11u);
	EXPECT_EQ(door.history_questions, 0u);
}

TEST(LeshperUpSearch, ASearchWidgetAfterAQueryWalkStartsAPlainWalkOfItsOwn) {
	widget_host door;
	door.history = {"git status", "gitk", "git commit"};
	state s = with(door, "git");
	run(s, "up_line_or_search");
	EXPECT_EQ(text_of(s), "git status");
	run(s, "history_beginning_search_backward");
	// The search's first question: fresh and unqueried.
	ASSERT_GE(door.fresh.size(), 2u);
	EXPECT_TRUE(door.fresh[1]) << "match indices are not entry indices";
	EXPECT_TRUE(door.queries[1].empty());
}
