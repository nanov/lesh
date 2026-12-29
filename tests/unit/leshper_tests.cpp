#include "leshper/abi.h"
#include "leshper/blit.h"
#include "leshper/decode.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "leshper/synchronized_output.h"
#include "leshper/undo.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace lesh::leshper;

// The harness IS the deliverable (A-2, N-3).
//
// Every test below builds a state, feeds it events, and asserts on the state
// and the effects that came back. Nothing here opens a terminal, forks, reads a
// file or waits on a thread - which is the property the module was shaped
// around, not a convenience of the tests. If a future change makes any of this
// need a PTY, the change is wrong.

namespace {

// Helpers named for what a user does, so a test reads as a session.
effects type(state& s, std::string_view text) {
	effects all;
	for (const char byte : text) {
		effects one = step(s, key_event::of(static_cast<char32_t>(static_cast<unsigned char>(byte))));
		all.append(one.begin(), one.end());
	}
	return all;
}

effects press(state& s, named_key key) { return step(s, key_event::of(key)); }
effects press(state& s, char32_t codepoint) { return step(s, key_event::of(codepoint)); }

template <typename Alternative>
size_t count_of(const effects& produced) {
	size_t found = 0;
	for (const effect& one : produced)
		if (std::holds_alternative<Alternative>(one))
			++found;
	return found;
}

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

constexpr char32_t backspace_key = 0x7F;
constexpr char32_t kill_word_key = 0x17;  // Ctrl-W
constexpr char32_t undo_key = 0x1F;       // Ctrl-_
constexpr char32_t unix_line_discard_key = 0x15;  // Ctrl-U
constexpr char32_t kill_line_key = 0x0B;          // Ctrl-K
constexpr char32_t yank_key = 0x19;               // Ctrl-Y

// The unnamed register, the way `leshper_vi_tests.cpp`'s cross-paradigm test
// reads it: null means never killed, which `<nothing>` distinguishes from an
// empty kill (#99 answer 3's "killing nothing is still a write").
std::string killed(const state& s) {
	const auto* entry = s.kills.get(kill_store::unnamed);
	return entry == nullptr ? std::string{"<nothing>"} : std::string{entry->text};
}

} // namespace

// ---------------------------------------------------------------------------
// The buffer and its positions.
// ---------------------------------------------------------------------------

TEST(LeshperBuffer, StepsOverAMultiByteCharacterInOneMove) {
	// Not F-3 yet - #88 owns grapheme clusters - but the cursor must already
	// refuse to land in the middle of a character, or every edit built on top is
	// splitting UTF-8 in half.
	text_buffer buffer;
	// a, é (two bytes), 中 (three), b.
	buffer.replace(buffer.begin_position(), buffer.begin_position(),
	               "a\xC3\xA9" "\xE4\xB8\xAD" "b");

	position at = buffer.begin_position();
	std::vector<size_t> offsets{at.byte_offset()};
	while (at != buffer.end_position()) {
		at = buffer.next_position(at);
		offsets.push_back(at.byte_offset());
		EXPECT_TRUE(buffer.is_boundary(at));
	}
	EXPECT_EQ(offsets, (std::vector<size_t>{0, 1, 3, 6, 7}));

	while (at != buffer.begin_position()) {
		at = buffer.previous_position(at);
		EXPECT_TRUE(buffer.is_boundary(at));
	}
}

TEST(LeshperBuffer, ReplaceAnswersWhereTheReplacementEnds) {
	text_buffer buffer;
	buffer.replace(buffer.begin_position(), buffer.begin_position(), "echo hi");
	const position at = buffer.replace(position::from_byte_offset(5),
	                                   position::from_byte_offset(7), "there");
	EXPECT_EQ(buffer.text(), "echo there");
	EXPECT_EQ(at.byte_offset(), 10u);
}

// ---------------------------------------------------------------------------
// Typing, moving, deleting - the first editing slice.
// ---------------------------------------------------------------------------

TEST(LeshperEditor, TypingBuildsTheBuffer) {
	state s;
	type(s, "echo hi");
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_EQ(cursor_of(s), 7u);
}

TEST(LeshperEditor, TypingInsertsAtTheCursorRatherThanAtTheEnd) {
	state s;
	type(s, "echo");
	press(s, named_key::home);
	type(s, "# ");
	EXPECT_EQ(text_of(s), "# echo");
	EXPECT_EQ(cursor_of(s), 2u);
}

TEST(LeshperEditor, CursorMovesLeftRightHomeAndEnd) {
	state s;
	type(s, "abc");
	press(s, named_key::left);
	EXPECT_EQ(cursor_of(s), 2u);
	press(s, named_key::left);
	press(s, named_key::left);
	press(s, named_key::left); // already at the start: stays there
	EXPECT_EQ(cursor_of(s), 0u);
	press(s, named_key::right);
	EXPECT_EQ(cursor_of(s), 1u);
	press(s, named_key::end);
	EXPECT_EQ(cursor_of(s), 3u);
	press(s, named_key::right); // already at the end: stays there
	EXPECT_EQ(cursor_of(s), 3u);
	press(s, named_key::home);
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(text_of(s), "abc");
}

TEST(LeshperEditor, AMoveThatCannotHappenAsksForNothing) {
	state s;
	type(s, "ab");
	press(s, named_key::home);
	const effects produced = press(s, named_key::left);
	EXPECT_TRUE(produced.empty());
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST(LeshperEditor, HomeAndEndActOnTheLineNotTheBuffer) {
	// F-2: the buffer is a 2D text object, so these are line operations rather
	// than buffer operations.
	//
	// The buffer is seeded rather than typed, because no key produces a newline
	// yet and that is deliberate: F-35 makes Enter a decision the parser takes
	// part in (complete → accept, incomplete → newline and keep editing), and
	// binding it to self-insert to make this test shorter would answer that
	// question wrongly and quietly. The other producers - history recall of a
	// multiline entry (F-34), a bracketed paste (F-6) - are later tickets too.
	state s;
	s.cursor = s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                            "first\nsecond");
	press(s, named_key::home);
	EXPECT_EQ(cursor_of(s), 6u);
	press(s, named_key::end);
	EXPECT_EQ(cursor_of(s), 12u);
}

TEST(LeshperEditor, BackspaceDeletesOneCharacterIncludingMultiByteOnes) {
	state s;
	type(s, "abc");
	press(s, backspace_key);
	EXPECT_EQ(text_of(s), "ab");
	EXPECT_EQ(cursor_of(s), 2u);

	step(s, key_event::of(static_cast<char32_t>(0xE9))); // é, two bytes
	EXPECT_EQ(text_of(s), "ab\xC3\xA9");
	press(s, named_key::backspace);
	EXPECT_EQ(text_of(s), "ab");
	EXPECT_EQ(cursor_of(s), 2u);
}

TEST(LeshperEditor, BackspaceAtTheStartOfTheBufferDoesNothingAtAll) {
	state s;
	const effects produced = press(s, backspace_key);
	EXPECT_TRUE(produced.empty());
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(s.gen.value(), 0u);
}

TEST(LeshperEditor, DeleteBackwardWordEatsTrailingBlanksAndOneWord) {
	state s;
	type(s, "echo one two   ");
	press(s, kill_word_key);
	EXPECT_EQ(text_of(s), "echo one ");
	press(s, kill_word_key);
	EXPECT_EQ(text_of(s), "echo ");
	press(s, kill_word_key);
	EXPECT_EQ(text_of(s), "");
	const effects produced = press(s, kill_word_key);
	EXPECT_TRUE(produced.empty()); // nothing left to delete: no edit, no redraw
}

// ---------------------------------------------------------------------------
// `unix_line_discard` and `kill_line` (#207): readline/zsh's `C-u`/`C-k`, the
// same store `C-w` and `C-y` already reach.
// ---------------------------------------------------------------------------

TEST(LeshperEditor, UnixLineDiscardKillsFromCursorToLineStart) {
	state s;
	type(s, "echo one two");
	press(s, named_key::home);
	for (int i = 0; i < 4; ++i)
		press(s, named_key::right);  // cursor lands after "echo"
	press(s, unix_line_discard_key);
	EXPECT_EQ(text_of(s), " one two");
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(killed(s), "echo");
}

TEST(LeshperEditor, UnixLineDiscardAtLineStartDoesNothing) {
	state s;
	type(s, "abc");
	press(s, named_key::home);
	const effects produced = press(s, unix_line_discard_key);
	EXPECT_TRUE(produced.empty());  // already at the start: no edit, no redraw
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_EQ(killed(s), "<nothing>");
}

TEST(LeshperEditor, UnixLineDiscardOnAnEmptyLineDoesNothing) {
	state s;
	const effects produced = press(s, unix_line_discard_key);
	EXPECT_TRUE(produced.empty());
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(s.gen.value(), 0u);
}

TEST(LeshperEditor, KillLineKillsFromCursorToLineEnd) {
	state s;
	type(s, "echo one two");
	press(s, named_key::home);
	for (int i = 0; i < 4; ++i)
		press(s, named_key::right);  // cursor lands after "echo"
	press(s, kill_line_key);
	EXPECT_EQ(text_of(s), "echo");
	EXPECT_EQ(cursor_of(s), 4u);
	EXPECT_EQ(killed(s), " one two");
}

TEST(LeshperEditor, KillLineAtLineStartKillsTheWholeLine) {
	state s;
	type(s, "abc");
	press(s, named_key::home);
	press(s, kill_line_key);
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(killed(s), "abc");
}

TEST(LeshperEditor, KillLineAtLineEndDoesNothing) {
	state s;
	type(s, "abc");  // typing leaves the cursor at the end already
	const effects produced = press(s, kill_line_key);
	EXPECT_TRUE(produced.empty());
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_EQ(killed(s), "<nothing>");
}

TEST(LeshperEditor, KillLineOnAnEmptyLineDoesNothing) {
	state s;
	const effects produced = press(s, kill_line_key);
	EXPECT_TRUE(produced.empty());
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(s.gen.value(), 0u);
}

TEST(LeshperEditor, KillLineThenUnixLineDiscardOverwriteTheRegisterRatherThanAppending) {
	// kill_store.h's `put()`: "Writes `key`, replacing what was there." Two
	// kills in a row leave the SECOND text in the register, not both joined -
	// v1's kill store is not readline's kill RING, and this is that decision
	// read off as a test rather than assumed.
	state s;
	type(s, "echo one two");
	press(s, named_key::home);
	press(s, kill_line_key);  // kills the whole line
	EXPECT_EQ(killed(s), "echo one two");

	type(s, "abc");
	press(s, unix_line_discard_key);  // kills "abc", not "echo one twoabc"
	EXPECT_EQ(killed(s), "abc");
	EXPECT_EQ(text_of(s), "");
}

TEST(LeshperEditor, UnixLineDiscardThenYankRestoresWhatWasKilled) {
	state s;
	type(s, "echo hi");
	press(s, unix_line_discard_key);
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(killed(s), "echo hi");

	press(s, yank_key);
	EXPECT_EQ(text_of(s), "echo hi");
	// emacs's `C-y` leaves point AFTER the inserted text, not on its last byte
	// the way vi's `P` does - `leshper_vi_tests.cpp`'s cross-paradigm test
	// names the same rule for `yank` itself.
	EXPECT_EQ(cursor_of(s), 7u);
}

TEST(LeshperEditor, UnixLineDiscardCarriesAMultiByteGraphemeWholeIntoTheRegister) {
	// "café": <e9> is two bytes (0xC3 0xA9), and the killed span must carry
	// both across or the register holds a byte sequence that is not valid
	// UTF-8 - F-3's rule, exercised here rather than assumed. `LESH_MOTION_
	// LINE_START` finds the same boundary `beginning_of_line` already trusts;
	// this is that trust, checked against a span that is not all ASCII.
	state s;
	type(s, "echo caf");
	step(s, key_event::of(static_cast<char32_t>(0xE9)));  // e-acute, two bytes
	type(s, " hi");
	EXPECT_EQ(text_of(s), "echo caf\xC3\xA9 hi");
	EXPECT_EQ(cursor_of(s), 13u);

	for (int i = 0; i < 3; ++i)
		press(s, named_key::left);  // step back over "i", "h" and the space
	EXPECT_EQ(cursor_of(s), 10u);   // right after the e-acute

	press(s, unix_line_discard_key);
	EXPECT_EQ(text_of(s), " hi");
	EXPECT_EQ(killed(s), "echo caf\xC3\xA9");
}

TEST(LeshperEditor, EveryBuiltInActionHasAName) {
	// F-13: nothing unnamed, nothing unrebindable. The name is what #110's
	// registry keys on and what #118's keymaps hold - there is no enum between
	// them any more, so the name a key resolves to IS the registered name.
	state s;
	editing_context& context = context_of(s);
	const keymap* emacs = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(emacs, nullptr);

	const auto* left = emacs->action_for(encode_key(key_event::of(named_key::left)));
	ASSERT_NE(left, nullptr);
	EXPECT_EQ(*left, "backward_char");

	int32_t exists = 0;
	EXPECT_EQ(lesh_action_exists(&context.actions(), left->c_str(), &exists), LESH_OK);
	EXPECT_EQ(exists, 1);

	// A printable is bound by nothing and typed by the floor, which is the one
	// binding that is a rule rather than a row.
	EXPECT_EQ(emacs->action_for(encode_key(key_event::of(U'x'))), nullptr);
	EXPECT_TRUE(is_self_inserting(key_event::of(U'x')));
}

TEST(LeshperEditor, AnUnboundKeyChangesNothingAndEmitsNothing) {
	state s;
	type(s, "hi");
	const state before = s;
	const effects produced = press(s, static_cast<char32_t>(0x03)); // Ctrl-C: #93 binds it
	EXPECT_TRUE(produced.empty());
	EXPECT_TRUE(s == before);
}

// ---------------------------------------------------------------------------
// The generation counter (A-10, N-4).
// ---------------------------------------------------------------------------

TEST(LeshperGeneration, BumpsExactlyOncePerMutatingAction) {
	state s;
	EXPECT_EQ(s.gen.value(), 0u);
	type(s, "abc");
	EXPECT_EQ(s.gen.value(), 3u); // three insertions, three bumps

	press(s, backspace_key);
	EXPECT_EQ(s.gen.value(), 4u);
	press(s, kill_word_key);
	EXPECT_EQ(s.gen.value(), 5u);
	press(s, undo_key);
	EXPECT_EQ(s.gen.value(), 6u);
}

TEST(LeshperGeneration, NonMutatingActionsLeaveItAloneAndChangeNoText) {
	state s;
	type(s, "abc");
	const uint64_t after_typing = s.gen.value();
	const std::string typed = text_of(s);

	press(s, named_key::left);
	press(s, named_key::home);
	press(s, named_key::end);
	press(s, named_key::right);

	EXPECT_EQ(s.gen.value(), after_typing);
	EXPECT_EQ(text_of(s), typed);
}

TEST(LeshperGeneration, AMutationAsksTheReactorsToRecomputeAgainstTheNewOne) {
	// The A-10 loop's first half: the action edited, the generation bumped, and
	// the request that goes out carries it.
	state s;
	const effects produced = press(s, U'x');
	ASSERT_EQ(count_of<worker_request>(produced), 1u);
	EXPECT_EQ(count_of<render_request>(produced), 1u);
	for (const effect& one : produced)
		if (const auto* request = std::get_if<worker_request>(&one))
			EXPECT_EQ(request->computed_against, s.gen);
}

TEST(LeshperGeneration, CursorMovementAsksForARedrawButNotForRecomputation) {
	state s;
	type(s, "abc");
	const effects produced = press(s, named_key::left);
	EXPECT_EQ(count_of<render_request>(produced), 1u);
	EXPECT_EQ(count_of<worker_request>(produced), 0u);
}

// ---------------------------------------------------------------------------
// Undo (F-1, F-4).
// ---------------------------------------------------------------------------

TEST(LeshperUndo, ARunOfPlainTypingIsOneStep) {
	state s;
	type(s, "abc");
	EXPECT_EQ(s.undo.step_count(), 1u);
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "");
}

TEST(LeshperUndo, RestoresTextAndCursorTogether) {
	// F-4 names both, and the cursor is the half that gets forgotten: undoing a
	// deletion in the middle of a line must put the cursor back where the text
	// came from, not at the end.
	state s;
	type(s, "echo there");
	press(s, named_key::home);
	press(s, named_key::right);
	press(s, named_key::right);
	press(s, named_key::right);
	press(s, named_key::right); // after "echo"
	const size_t cursor_before = cursor_of(s);
	press(s, kill_word_key);
	ASSERT_EQ(text_of(s), " there");
	ASSERT_EQ(cursor_of(s), 0u);

	press(s, undo_key);
	EXPECT_EQ(text_of(s), "echo there");
	EXPECT_EQ(cursor_of(s), cursor_before);
}

TEST(LeshperUndo, ACursorMoveBreaksTheTypingRun) {
	state s;
	type(s, "ab");
	press(s, named_key::left);
	press(s, named_key::right);
	type(s, "cd");
	EXPECT_EQ(s.undo.step_count(), 2u);
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "ab");
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "");
}

TEST(LeshperUndo, DeletionsDoNotCoalesceIntoOneStep) {
	// Deliberate, and fish's behaviour: single-character insertions coalesce and
	// nothing else. Undo gives a word back one piece at a time.
	state s;
	type(s, "abc");
	press(s, backspace_key);
	press(s, backspace_key);
	ASSERT_EQ(text_of(s), "a");
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "ab");
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "abc");
}

TEST(LeshperUndo, RedoPutsBackWhatUndoTookAway) {
	state s;
	type(s, "abc");
	press(s, undo_key);
	ASSERT_EQ(text_of(s), "");
	ASSERT_TRUE(s.redo_one());
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_EQ(cursor_of(s), 3u);
}

TEST(LeshperUndo, ANewEditAfterAnUndoDiscardsTheRedoTail) {
	state s;
	type(s, "abc");
	press(s, undo_key);
	type(s, "x");
	EXPECT_FALSE(s.undo.can_redo());
	EXPECT_EQ(text_of(s), "x");
}

TEST(LeshperUndo, AnEditGroupUndoesAsOneStep) {
	// The shape F-6 (bracketed paste is one undo step) and #92's atomic
	// write-back both need. Exercised directly, because no action opens a group
	// yet - the mechanism lands before its first caller on purpose.
	state s;
	type(s, "echo ");
	s.undo.begin_group();
	type(s, "one");
	press(s, backspace_key);
	type(s, "x");
	s.undo.end_group();
	ASSERT_EQ(text_of(s), "echo onx");

	const size_t steps = s.undo.step_count();
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "echo ");
	EXPECT_EQ(s.undo.step_count(), steps - 1);
}

TEST(LeshperUndo, EditGroupsNest) {
	// F-15 lets a user action call another; both open a group, and only the
	// outermost close commits the step.
	state s;
	s.undo.begin_group();
	type(s, "a");
	s.undo.begin_group();
	type(s, "b");
	s.undo.end_group();
	EXPECT_TRUE(s.undo.group_open());
	type(s, "c");
	s.undo.end_group();
	ASSERT_EQ(text_of(s), "abc");
	EXPECT_EQ(s.undo.step_count(), 1u);
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "");
}

TEST(LeshperUndo, TypingAfterAGroupIsAStepOfItsOwn) {
	// #268: the typing run before a group must not survive it, or the first
	// keystroke after `end_group` coalesces into the group's last record and one
	// undo takes back both.
	state s;
	type(s, "ab");
	s.undo.begin_group();
	type(s, "c");
	s.undo.end_group();
	type(s, "d");
	ASSERT_EQ(text_of(s), "abcd");
	EXPECT_EQ(s.undo.step_count(), 3u);
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "abc");
	press(s, undo_key);
	EXPECT_EQ(text_of(s), "ab");
}

TEST(LeshperUndo, UndoingWithNothingToUndoIsANoOp) {
	state s;
	const state before = s;
	const effects produced = press(s, undo_key);
	EXPECT_TRUE(produced.empty());
	EXPECT_TRUE(s == before);
}

// ---------------------------------------------------------------------------
// Events: the only way in (A-9).
// ---------------------------------------------------------------------------

TEST(LeshperEvents, InjectedInputIsReadBackAsThoughTyped) {
	// F-7, zle's `zle -U`.
	state s;
	type(s, "ec");
	step(s, injected_input{"ho hi"});
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_TRUE(s.pending.empty());
}

TEST(LeshperEvents, InjectedInputGoesThroughTheKeymapRatherThanAroundIt) {
	// A control character in injected text invokes its binding, exactly as it
	// would if the user had pressed the key. Splicing text into the buffer
	// instead would be a route the user's own bindings never see (A-12).
	state s;
	type(s, "echo one");
	step(s, injected_input{"\x17two"});
	EXPECT_EQ(text_of(s), "echo two");
}

TEST(LeshperEvents, InjectedMultiByteTextSurvivesTheRoundTrip) {
	state s;
	step(s, injected_input{"caf\xC3\xA9 \xE4\xB8\xAD"});
	EXPECT_EQ(text_of(s), "caf\xC3\xA9 \xE4\xB8\xAD");
}

TEST(LeshperEvents, AStaleWorkerResultIsDropped) {
	// N-4, and the reason generation exists. The result was computed against a
	// buffer the user has since changed; it is dropped unlooked-at, and the
	// editor emits nothing at all.
	state s;
	type(s, "ec");
	const generation stale = s.gen;
	type(s, "ho");
	ASSERT_FALSE(stale == s.gen);

	const state before = s;
	const effects produced = step(s, worker_result{stale});
	EXPECT_TRUE(produced.empty());
	EXPECT_TRUE(s == before);
}

TEST(LeshperEvents, ACurrentWorkerResultIsAccepted) {
	state s;
	type(s, "echo");
	const effects produced = step(s, worker_result{s.gen});
	EXPECT_EQ(count_of<render_request>(produced), 1u);
}

TEST(LeshperEvents, ResizeIsAnEventAndAFullRepaint) {
	// A-3: SIGWINCH reaches the editor as an ordinary event, never as a handler
	// poking editor state. F-37 keeps full repaints for resize.
	state s;
	const effects produced = step(s, resize_event{80, 24});
	EXPECT_EQ(s.columns, 80);
	EXPECT_EQ(s.rows, 24);
	EXPECT_EQ(count_of<render_request>(produced), 1u);
}

TEST(LeshperEvents, AJobNoticeRepaintsAndLosesNothing) {
	// F-39: the notice prints above the prompt and the edit line survives
	// underneath it.
	state s;
	type(s, "echo hi");
	const std::string typed = text_of(s);
	const uint64_t generation_before = s.gen.value();

	const effects produced = step(s, job_notice{4242, 0});
	EXPECT_EQ(count_of<render_request>(produced), 1u);
	EXPECT_EQ(text_of(s), typed);
	EXPECT_EQ(s.gen.value(), generation_before);
}

TEST(LeshperEvents, ASignalEntersButIsBoundToNothingYet) {
	// The entrance is what A-9 asks for. #98 settled what SIGINT does; the
	// binding that expresses it is keymap data, and keymaps are #93's.
	state s;
	type(s, "echo");
	const state before = s;
	const effects produced = step(s, signal_event{2});
	EXPECT_TRUE(produced.empty());
	EXPECT_TRUE(s == before);
}

TEST(LeshperEffects, TheLoopCarriesLaneTwoOfThePortOutAsAnEffect) {
	// #92's shape, asserted so it cannot drift: only lane 2 - an external, spawned
	// exec-only - leaves the process, so only lane 2 is an effect. Nothing emits
	// one yet; the provider that will is #94's.
	const effect one = spawn_request{{"git", "status"}, generation{}};
	ASSERT_TRUE(std::holds_alternative<spawn_request>(one));
	EXPECT_EQ(std::get<spawn_request>(one).argv.size(), 2u);
}

// ---------------------------------------------------------------------------
// Deterministic replay (N-3).
// ---------------------------------------------------------------------------

TEST(LeshperReplay, TheSameEventSequenceReplaysToTheSameState) {
	// N-3's seed: a recorded event sequence - worker-result timing included -
	// reproduces an identical state. This is why `state` has an equality
	// operator over every field rather than the fields a test remembered.
	const std::vector<event> recorded{
		key_event::of(U'e'),      key_event::of(U'c'),
		key_event::of(U'h'),      key_event::of(U'o'),
		key_event::of(U' '),      resize_event{100, 30},
		key_event::of(U'o'),      key_event::of(U'n'),
		key_event::of(U'e'),      worker_result{generation{}}, // stale by now
		key_event::of(0x17),      injected_input{"two"},
		key_event::of(0x7F),      key_event::of(U'o'),
		key_event::of(0x01),      key_event::of(0x05),
		key_event::of(0x1F),      signal_event{28},
		job_notice{7, 0},
	};

	const auto play = [&recorded] {
		state s;
		size_t effect_count = 0;
		for (const event& one : recorded)
			effect_count += step(s, one).size();
		return std::pair{s, effect_count};
	};

	const auto [first, first_effects] = play();
	const auto [second, second_effects] = play();

	EXPECT_TRUE(first == second);
	EXPECT_EQ(first_effects, second_effects);
	// And the replay actually did something, so equality is not vacuous.
	EXPECT_FALSE(first.buffer.empty());
	EXPECT_GT(first.gen.value(), 0u);
}

TEST(LeshperReplay, StateEqualityNoticesEachFieldItCompares) {
	state a;
	state b;
	EXPECT_TRUE(a == b);

	type(a, "x");
	EXPECT_FALSE(a == b);
	type(b, "x");
	EXPECT_TRUE(a == b);

	press(a, named_key::home);
	EXPECT_FALSE(a == b); // cursor
	press(b, named_key::home);

	a.columns = 80;
	EXPECT_FALSE(a == b); // terminal size
	b.columns = 80;

	a.pending.injected = "x";
	EXPECT_FALSE(a == b); // pending input
	b.pending.injected = "x";
	EXPECT_TRUE(a == b);
}

// ---------------------------------------------------------------------------
// Input decoding: bytes to events (F-5, F-6, N-4, #111).
//
// The same rule as everything above, one level lower: no terminal, no clock, no
// syscall. A test hands the decoder bytes and instants and asserts on the events
// that come back, which is the whole reason the class takes both as arguments.
// ---------------------------------------------------------------------------

namespace {

using namespace std::chrono_literals;

std::string_view spelled(named_key key) noexcept {
	switch (key) {
	case named_key::backspace:
		return "backspace";
	case named_key::left:
		return "left";
	case named_key::right:
		return "right";
	case named_key::home:
		return "home";
	case named_key::end:
		return "end";
	case named_key::up:
		return "up";
	case named_key::down:
		return "down";
	case named_key::page_up:
		return "page-up";
	case named_key::page_down:
		return "page-down";
	case named_key::insert:
		return "insert";
	case named_key::delete_forward:
		return "delete";
	case named_key::f1:
		return "f1";
	case named_key::f2:
		return "f2";
	case named_key::f3:
		return "f3";
	case named_key::f4:
		return "f4";
	case named_key::f5:
		return "f5";
	case named_key::f6:
		return "f6";
	case named_key::f7:
		return "f7";
	case named_key::f8:
		return "f8";
	case named_key::f9:
		return "f9";
	case named_key::f10:
		return "f10";
	case named_key::f11:
		return "f11";
	case named_key::f12:
		return "f12";
	}
	return "?";
}

std::string hex_of(char32_t value) {
	static constexpr char digits[] = "0123456789ABCDEF";
	const unsigned raw = static_cast<unsigned>(value);
	std::string text;
	for (int shift = 20; shift >= 0; shift -= 4) {
		const unsigned nibble = (raw >> shift) & 0xF;
		if (!text.empty() || nibble != 0 || shift <= 12)
			text.push_back(digits[nibble]);
	}
	return text;
}

// One readable line per event, so a failing sequence assertion says what came
// out rather than dumping a variant's bytes.
std::string describe(const event& one) {
	if (const auto* key = std::get_if<key_event>(&one)) {
		std::string text;
		if (key->modifiers.ctrl)
			text += "C-";
		if (key->modifiers.alt)
			text += "M-";
		if (key->modifiers.shift)
			text += "S-";
		if (key->named)
			return text + std::string(spelled(key->key));
		return text + "U+" + hex_of(key->codepoint);
	}
	if (const auto* pasted = std::get_if<paste_event>(&one))
		return "paste[" + pasted->text + "]";
	return "other";
}

std::vector<std::string> described(const std::vector<event>& all) {
	std::vector<std::string> lines;
	lines.reserve(all.size());
	for (const event& one : all)
		lines.push_back(describe(one));
	return lines;
}

// The event loop's side of the contract, in three lines: feed what was read,
// let time pass, let the timeout resolve what it resolves.
struct driver {
	input_decoder decoder;
	std::vector<event> events;
	input_instant now{};

	void feed(std::string_view bytes) { decoder.feed(bytes, now, events); }

	// One byte per read, which is what a slow pty actually does.
	void feed_byte_at_a_time(std::string_view bytes) {
		for (size_t at = 0; at < bytes.size(); ++at)
			feed(bytes.substr(at, 1));
	}

	void wait(std::chrono::milliseconds elapsed) {
		now += elapsed;
		decoder.expire(now, events);
	}

	[[nodiscard]] std::vector<std::string> seen() const { return described(events); }
};

using lines = std::vector<std::string>;

} // namespace

// ---------------------------------------------------------------------------
// Incremental UTF-8 (F-5) and malformed bytes (N-4).
// ---------------------------------------------------------------------------

TEST(LeshperDecodeUtf8, AsciiIsOneKeyPerByte) {
	driver d;
	d.feed("ls -l");
	EXPECT_EQ(d.seen(), (lines{"U+006C", "U+0073", "U+0020", "U+002D", "U+006C"}));
	EXPECT_FALSE(d.decoder.holding());
	EXPECT_FALSE(d.decoder.deadline().has_value());
}

TEST(LeshperDecodeUtf8, ControlCharactersArriveAsCodepoints) {
	// event.h's rule, asserted at its producer: Ctrl-W is U+0017 and DEL is
	// U+007F, not a second spelling of a named key.
	driver d;
	d.feed("\x17\x7F\x01");
	EXPECT_EQ(d.seen(), (lines{"U+0017", "U+007F", "U+0001"}));
}

TEST(LeshperDecodeUtf8, ACodepointSplitAcrossReadsDecodesOnceAndCorrectly) {
	// The headline of F-5. U+4E2D arrives one byte per read; nothing is emitted
	// until the last byte, and then exactly one key.
	driver d;
	d.feed("\xE4");
	EXPECT_TRUE(d.events.empty());
	EXPECT_TRUE(d.decoder.holding());
	// A partial character waits on more bytes, never on the clock.
	EXPECT_FALSE(d.decoder.deadline().has_value());

	d.feed("\xB8");
	EXPECT_TRUE(d.events.empty());

	d.feed("\xAD");
	EXPECT_EQ(d.seen(), (lines{"U+4E2D"}));
	EXPECT_FALSE(d.decoder.holding());
}

TEST(LeshperDecodeUtf8, AFourByteCodepointSurvivesEverySplit) {
	// U+1F600, split at each of the three interior points.
	static constexpr std::string_view grinning = "\xF0\x9F\x98\x80";
	for (size_t at = 1; at < grinning.size(); ++at) {
		driver d;
		d.feed(grinning.substr(0, at));
		EXPECT_TRUE(d.events.empty()) << "split after " << at;
		d.feed(grinning.substr(at));
		EXPECT_EQ(d.seen(), (lines{"U+1F600"})) << "split after " << at;
	}
}

TEST(LeshperDecodeUtf8, MalformedBytesDegradeOnePerMaximalSubpart) {
	// N-4, by the Unicode-recommended rule: a truncated three-byte sequence
	// followed by an ASCII letter is ONE replacement and then the letter, not
	// two replacements, and not one that swallowed the letter.
	driver d;
	d.feed("\xE4\xB8" "a");
	EXPECT_EQ(d.seen(), (lines{"U+FFFD", "U+0061"}));
}

TEST(LeshperDecodeUtf8, AStrayContinuationByteIsOneReplacement) {
	driver d;
	d.feed("a\x80" "b");
	EXPECT_EQ(d.seen(), (lines{"U+0061", "U+FFFD", "U+0062"}));
}

TEST(LeshperDecodeUtf8, OverlongsSurrogatesAndOutOfRangeAreAllRejected) {
	// Each of these decodes to something real if the continuation bytes are
	// trusted, which is exactly why they are rejected at the lead and second
	// bytes: 0xC0 0x80 is an overlong NUL, 0xED 0xA0 0x80 is U+D800, and
	// 0xF4 0x90 0x80 0x80 is past U+10FFFF.
	driver overlong;
	overlong.feed("\xC0\x80");
	EXPECT_EQ(overlong.seen(), (lines{"U+FFFD", "U+FFFD"}));

	driver surrogate;
	surrogate.feed("\xED\xA0\x80");
	EXPECT_EQ(surrogate.seen(), (lines{"U+FFFD", "U+FFFD", "U+FFFD"}));

	driver too_high;
	too_high.feed("\xF4\x90\x80\x80");
	EXPECT_EQ(too_high.seen(), (lines{"U+FFFD", "U+FFFD", "U+FFFD", "U+FFFD"}));

	// And the boundary just below it still decodes.
	driver highest;
	highest.feed("\xF4\x8F\xBF\xBF");
	EXPECT_EQ(highest.seen(), (lines{"U+10FFFF"}));
}

TEST(LeshperDecodeUtf8, WellFormedLeavesValidTextAlone) {
	const std::string valid = "a\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80";
	EXPECT_EQ(well_formed(valid), valid);
	EXPECT_EQ(well_formed("a\xC3(b"), "a\xEF\xBF\xBD(b");
	// A sequence truncated at the very end has nothing more coming.
	EXPECT_EQ(well_formed("a\xE4\xB8"), "a\xEF\xBF\xBD");
}

// ---------------------------------------------------------------------------
// ESC-prefix disambiguation and the #97 floor's sequences (F-5).
// ---------------------------------------------------------------------------

TEST(LeshperDecodeEscape, BareEscapeResolvesOnlyWhenTheTimeoutExpires) {
	driver d;
	d.feed("\x1B");
	EXPECT_TRUE(d.events.empty());
	ASSERT_TRUE(d.decoder.deadline().has_value());

	d.wait(default_escape_timeout - 1ms);
	EXPECT_TRUE(d.events.empty()) << "resolved early: a sequence still in flight would be lost";

	d.wait(1ms);
	EXPECT_EQ(d.seen(), (lines{"U+001B"}));
	EXPECT_FALSE(d.decoder.deadline().has_value());
	EXPECT_FALSE(d.decoder.holding());
}

TEST(LeshperDecodeEscape, AnArrowArrivingBeforeTheTimeoutIsAnArrow) {
	driver d;
	d.feed("\x1B");
	d.wait(default_escape_timeout - 1ms);
	d.feed("[A");
	EXPECT_EQ(d.seen(), (lines{"up"}));
	EXPECT_FALSE(d.decoder.deadline().has_value());

	// And the timeout that would have fired finds nothing left to resolve.
	d.wait(10ms);
	EXPECT_EQ(d.seen(), (lines{"up"}));
}

TEST(LeshperDecodeEscape, ATimedOutPrefixKeepsItsTail) {
	// `ESC [` with no final byte: the ESC was the Escape key and the `[` was
	// typed. Dropping the tail would lose a keystroke.
	driver d;
	d.feed("\x1B[");
	d.wait(default_escape_timeout);
	EXPECT_EQ(d.seen(), (lines{"U+001B", "U+005B"}));
	EXPECT_FALSE(d.decoder.holding());
}

TEST(LeshperDecodeEscape, TheDeadlineIsAnchoredToTheFirstEscapeByte) {
	// Bytes trickling in one at a time must not push the deadline out forever.
	driver d;
	d.feed("\x1B");
	const input_instant first = *d.decoder.deadline();
	d.now += 10ms;
	d.feed("[");
	ASSERT_TRUE(d.decoder.deadline().has_value());
	EXPECT_EQ(*d.decoder.deadline(), first);
}

TEST(LeshperDecodeEscape, EscapeThenACharacterIsAlt) {
	driver d;
	d.feed("\x1B" "a");
	EXPECT_EQ(d.seen(), (lines{"M-U+0061"}));
	EXPECT_FALSE(d.decoder.deadline().has_value());
}

TEST(LeshperDecodeEscape, AltCarriesAMultiByteCharacterSplitAcrossReads) {
	driver d;
	d.feed("\x1B\xE4\xB8");
	EXPECT_TRUE(d.events.empty());
	d.feed("\xAD");
	EXPECT_EQ(d.seen(), (lines{"M-U+4E2D"}));
}

TEST(LeshperDecodeEscape, EscapeEscapeIsOneEscapeAndAFreshStart) {
	driver d;
	d.feed("\x1B\x1B[A");
	EXPECT_EQ(d.seen(), (lines{"U+001B", "up"}));
}

TEST(LeshperDecodeEscape, ArrowsAndHomeEndInBothCsiAndSs3) {
	// Which spelling a terminal sends depends on its keypad mode, and #97's
	// assume-first rule means both are hardcoded rather than looked up.
	driver csi;
	csi.feed("\x1B[A\x1B[B\x1B[C\x1B[D\x1B[H\x1B[F");
	EXPECT_EQ(csi.seen(), (lines{"up", "down", "right", "left", "home", "end"}));

	driver ss3;
	ss3.feed("\x1BOA\x1BOB\x1BOC\x1BOD\x1BOH\x1BOF");
	EXPECT_EQ(ss3.seen(), (lines{"up", "down", "right", "left", "home", "end"}));

	driver tilde;
	tilde.feed("\x1B[1~\x1B[4~\x1B[2~\x1B[3~\x1B[5~\x1B[6~");
	EXPECT_EQ(tilde.seen(),
	          (lines{"home", "end", "insert", "delete", "page-up", "page-down"}));
}

TEST(LeshperDecodeEscape, FunctionKeysAcrossTheFloorsThreeSpellings) {
	driver d;
	d.feed("\x1BOP\x1BOQ\x1BOR\x1BOS");
	EXPECT_EQ(d.seen(), (lines{"f1", "f2", "f3", "f4"}));

	driver numbered;
	numbered.feed("\x1B[15~\x1B[17~\x1B[21~\x1B[23~\x1B[24~");
	EXPECT_EQ(numbered.seen(), (lines{"f5", "f6", "f10", "f11", "f12"}));

	driver lettered;
	lettered.feed("\x1B[P\x1B[1;1Q");
	EXPECT_EQ(lettered.seen(), (lines{"f1", "f2"}));
}

TEST(LeshperDecodeEscape, ModifiersComeFromTheSecondCsiParameter) {
	driver d;
	d.feed("\x1B[1;5C\x1B[1;2A\x1B[1;3D\x1B[1;6B\x1B[3;5~");
	EXPECT_EQ(d.seen(),
	          (lines{"C-right", "S-up", "M-left", "C-S-down", "C-delete"}));
	// xterm's older setting leaves the first parameter out (#486).
	driver older;
	older.feed("\x1B[3D\x1B[5C\x1B[2A");
	EXPECT_EQ(older.seen(), (lines{"M-left", "C-right", "S-up"}));
}

TEST(LeshperDecodeEscape, ASequenceSplitAtEveryPointDecodesTheSameWay) {
	static constexpr std::string_view sequence = "\x1B[1;5C";
	for (size_t at = 1; at < sequence.size(); ++at) {
		driver d;
		d.feed(sequence.substr(0, at));
		EXPECT_TRUE(d.events.empty()) << "split after " << at;
		d.feed(sequence.substr(at));
		EXPECT_EQ(d.seen(), (lines{"C-right"})) << "split after " << at;
	}
}

TEST(LeshperDecodeEscape, SequencesAboveTheFloorAreConsumedNeverTyped) {
	// A mouse report, a private-mode reply, an unknown final byte. Each is
	// swallowed whole; none of it reaches the line as text. The `x` proves the
	// decoder resynchronised rather than dropping everything after.
	driver d;
	d.feed("\x1B[<0;12;34M" "x");
	EXPECT_EQ(d.seen(), (lines{"U+0078"}));

	driver unknown;
	unknown.feed("\x1B[99;99W" "y");
	EXPECT_EQ(unknown.seen(), (lines{"U+0079"}));

	driver unknown_ss3;
	unknown_ss3.feed("\x1BOZ" "z");
	EXPECT_EQ(unknown_ss3.seen(), (lines{"U+007A"}));
}

TEST(LeshperDecodeEscape, AnAbortedSequenceReleasesTheByteThatAbortedIt) {
	// A Ctrl-C that raced a half-sent sequence must still reach the editor.
	driver d;
	d.feed("\x1B[12\x03");
	EXPECT_EQ(d.seen(), (lines{"U+0003"}));
	EXPECT_FALSE(d.decoder.holding());
}

// ---------------------------------------------------------------------------
// The kitty keyboard protocol (#278): `CSI ... u` into the legacy codes.
// ---------------------------------------------------------------------------

TEST(LeshperDecodeKitty, ControlLettersAreTheirControlCodesAsBefore) {
	// Ctrl-A, Ctrl-W, Ctrl-C: exactly what the legacy bytes 0x01, 0x17, 0x03
	// decode to, with no modifier, so every binding sees the same key.
	driver kitty;
	kitty.feed("\x1B[97;5u\x1B[119;5u\x1B[99;5u");
	driver legacy;
	legacy.feed("\x01\x17\x03");
	EXPECT_EQ(kitty.seen(), legacy.seen());
	EXPECT_EQ(kitty.seen(), (lines{"U+0001", "U+0017", "U+0003"}));
}

TEST(LeshperDecodeKitty, EscapeAndTheFourKeysAreTheirLegacyCodes) {
	// Flag 1 reports Escape as `CSI 27u` always; Enter, Tab and Backspace stay
	// legacy bytes unmodified, and a terminal MAY still send the CSI form.
	driver kitty;
	kitty.feed("\x1B[27u\x1B[13u\x1B[9u\x1B[127u");
	driver legacy;
	legacy.feed("\r\t\x7F");
	const lines decoded = kitty.seen();
	EXPECT_EQ(decoded, (lines{"U+001B", "U+000D", "U+0009", "U+007F"}));
	EXPECT_EQ(lines(decoded.begin() + 1, decoded.end()), legacy.seen());
	// And no ESC prefix is held for the timeout: `CSI 27u` is unambiguous.
	EXPECT_FALSE(kitty.decoder.holding());
	EXPECT_FALSE(kitty.decoder.deadline().has_value());
}

TEST(LeshperDecodeKitty, ChordsTheLegacyEncodingFoldedStayDistinct) {
	// The point of the protocol: Ctrl-I is not Tab, Ctrl-M is not Enter,
	// Ctrl-[ is not Escape, and Ctrl-Shift-G is not Ctrl-G.
	driver d;
	d.feed("\x1B[105;5u\x1B[109;5u\x1B[91;5u\x1B[103;6u\x1B[13;2u\x1B[127;5u");
	EXPECT_EQ(d.seen(), (lines{"C-U+0009", "C-U+000D", "C-U+001B", "S-U+0007", "S-U+000D",
	                           "C-U+007F"}));
}

TEST(LeshperDecodeKitty, AltIsTheEscapePrefixSpelling) {
	// Alt-a, Alt-Shift-a, Ctrl-Alt-a, and Alt-Shift-. with flag 4's shifted key:
	// each the event `ESC <byte>` decodes to.
	driver kitty;
	kitty.feed("\x1B[97;3u\x1B[97:65;4u\x1B[97;7u\x1B[46:62;4u");
	driver legacy;
	legacy.feed("\x1B" "a" "\x1B" "A" "\x1B\x01" "\x1B>");
	EXPECT_EQ(kitty.seen(), legacy.seen());
	EXPECT_EQ(kitty.seen(), (lines{"M-U+0061", "M-U+0041", "M-U+0001", "M-U+003E"}));
}

TEST(LeshperDecodeKitty, TheEventTypeKeepsPressAndRepeatAndDropsRelease) {
	driver d;
	d.feed("\x1B[97;5:1u\x1B[97;5:2u\x1B[97;5:3u\x1B[27;1:3u");
	EXPECT_EQ(d.seen(), (lines{"U+0001", "U+0001"}));
}

TEST(LeshperDecodeKitty, TheTextFieldIsIgnored) {
	// `CSI 97;2;65u` is shift+a with its text; the key decodes, the text adds
	// nothing.
	driver d;
	d.feed("\x1B[97;2;65u\x1B[97;3;97u");
	EXPECT_EQ(d.seen(), (lines{"U+0041", "M-U+0061"}));
}

TEST(LeshperDecodeKitty, ANonLatinLayoutUsesTheBaseKeyForControl) {
	// Ctrl-С on a Russian layout: key U+0441, base-layout key `c`.
	driver d;
	d.feed("\x1B[1089::99;5u");
	EXPECT_EQ(d.seen(), (lines{"U+0003"}));
}

TEST(LeshperDecodeKitty, ControlPunctuationAndTheDigitRowFollowXterm) {
	driver d;
	d.feed("\x1B[32;5u\x1B[50;5u\x1B[92;5u\x1B[93;5u\x1B[47;5u\x1B[55;5u");
	EXPECT_EQ(d.seen(), (lines{"U+0000", "U+0000", "U+001C", "U+001D", "U+001F", "U+001F"}));
	// A chord with no control spelling keeps its ctrl.
	driver plain;
	plain.feed("\x1B[49;5u");
	EXPECT_EQ(plain.seen(), (lines{"C-U+0031"}));
}

TEST(LeshperDecodeKitty, KeypadKeysBecomeWhatTheyType) {
	driver d;
	d.feed("\x1B[57399u\x1B[57408u\x1B[57413u\x1B[57414u\x1B[57417;5u\x1B[57426u");
	EXPECT_EQ(d.seen(), (lines{"U+0030", "U+0039", "U+002B", "U+000D", "C-left", "delete"}));
}

TEST(LeshperDecodeKitty, KeysTheFloorCannotNameAreConsumedNeverTyped) {
	// F13 (57376), Left Shift (57441), KP_BEGIN (57427), a Super chord, a
	// surrogate, zero, and a codepoint past U+10FFFF. The `x` proves resync.
	driver d;
	d.feed("\x1B[57376u\x1B[57441;2u\x1B[57427u\x1B[97;9u\x1B[55296u\x1B[0u"
	       "\x1B[99999999999u" "x");
	EXPECT_EQ(d.seen(), (lines{"U+0078"}));
}

TEST(LeshperDecodeKitty, FunctionalKeysKeepTheirLegacyCsiForms) {
	// Flag 1 sends arrows and F-keys in the forms the floor already reads; F3
	// is `CSI 13~` because `CSI R` would collide with a cursor report.
	driver d;
	d.feed("\x1B[1;5D\x1B[13~\x1B[3;2~\x1B[H");
	EXPECT_EQ(d.seen(), (lines{"C-left", "f3", "S-delete", "home"}));
}

TEST(LeshperDecodeKitty, AKeySplitAtEveryPointDecodesTheSameWay) {
	static constexpr std::string_view sequence = "\x1B[103:71;6:1u";
	for (size_t at = 1; at < sequence.size(); ++at) {
		driver d;
		d.feed(sequence.substr(0, at));
		EXPECT_TRUE(d.events.empty()) << "split after " << at;
		d.feed(sequence.substr(at));
		EXPECT_EQ(d.seen(), (lines{"S-U+0007"})) << "split after " << at;
	}
}

TEST(LeshperDecodeKitty, TheQueryAnswersAreNotedAndNeverTyped) {
	driver d;
	EXPECT_EQ(d.decoder.take_reports(), 0u);
	d.feed("\x1B[?1u" "a" "\x1B[?62;22c");
	EXPECT_EQ(d.seen(), (lines{"U+0061"}));
	EXPECT_EQ(d.decoder.take_reports(),
	          terminal_report::keyboard_flags | terminal_report::primary_attributes);
	EXPECT_EQ(d.decoder.take_reports(), 0u) << "taking them clears them";

	// DA1 alone is a terminal that does not speak the protocol. DA2 is the
	// probe's (#410), not the keyboard's; `CSI > 1 u` answers nothing asked.
	driver legacy;
	legacy.feed("\x1B[?64;1;2c\x1B[>1;10;0c\x1B[>1u");
	EXPECT_EQ(legacy.decoder.take_reports(),
	          terminal_report::primary_attributes | terminal_report::probe);
	EXPECT_TRUE(legacy.events.empty());

	// Split across reads, the report survives; a `reset` does not forget it.
	driver split;
	split.feed("\x1B[?");
	split.feed("5u");
	split.decoder.reset();
	EXPECT_EQ(split.decoder.take_reports(), terminal_report::keyboard_flags);
}

// #381 follow-up: the terminal's colours, OSC 10, 11 and 4, answered before the
// DA1 that closes the keyboard query. Read only while that query is out.
TEST(LeshperDecodeColors, TheAnswersAreNotedAndNeverTyped) {
	driver d;
	d.decoder.expect_replies();
	d.feed("\x1B]10;rgb:cdcd/d6d6/f4f4\x1B\\" "a" "\x1B]11;rgb:1e/1e/2e\x07"
	       "\x1B]4;1;rgb:f3f3/8b8b/a8a8\x07" "\x1B]4;12;rgb:8/8/8\x07");
	EXPECT_EQ(d.seen(), (lines{"U+0061"}));
	EXPECT_EQ(d.decoder.take_reports(), terminal_report::colors);
	const terminal_colors& c = d.decoder.colors();
	ASSERT_TRUE(c.fg_known && c.bg_known);
	EXPECT_EQ(c.fg, (rgb{0xcd, 0xd6, 0xf4})) << "four digits are the top byte";
	EXPECT_EQ(c.bg, (rgb{0x1e, 0x1e, 0x2e})) << "two digits are the byte";
	EXPECT_EQ(c.ansi_known, (1u << 1) | (1u << 12));
	EXPECT_EQ(c.ansi[1], (rgb{0xf3, 0x8b, 0xa8}));
	EXPECT_EQ(c.ansi[12], (rgb{0x88, 0x88, 0x88})) << "one digit scales to the byte";

	// Split across reads, the answer waits and is read whole.
	driver split;
	split.decoder.expect_replies();
	split.feed("\x1B]11;rgb:00");
	split.feed("00/0000/ff");
	split.feed("ff\x07");
	EXPECT_TRUE(split.events.empty());
	EXPECT_EQ(split.decoder.colors().bg, (rgb{0, 0, 0xff}));

	// After DA1, `ESC ]` is Alt-] again: nothing was asked.
	driver after;
	after.decoder.expect_replies();
	after.feed("\x1B[?62;22c");
	after.feed("\x1B]");
	EXPECT_EQ(after.seen(), (lines{"M-U+005D"}));
	EXPECT_FALSE(after.decoder.colors().bg_known);

	// A garbled answer is consumed and changes nothing.
	driver bad;
	bad.decoder.expect_replies();
	bad.feed("\x1B]11;rgb:zz/00/00\x07" "b");
	EXPECT_EQ(bad.seen(), (lines{"U+0062"}));
	EXPECT_FALSE(bad.decoder.colors().bg_known);
	EXPECT_EQ(bad.decoder.take_reports(), 0u);
}

// #411: DECRPM for mode 2026, the answer to the startup batch's DECRQM.
TEST(LeshperDecodeSynchronizedOutput, OneOrTwoIsSupportedZeroOrFourIsNot) {
	for (const auto& [reply, supported] : {std::pair{"\x1B[?2026;1$y", true},
	                                       std::pair{"\x1B[?2026;2$y", true},
	                                       std::pair{"\x1B[?2026;0$y", false},
	                                       std::pair{"\x1B[?2026;4$y", false}}) {
		driver d;
		d.feed(std::string{"a"} + reply + "b");
		EXPECT_EQ(d.seen(), (lines{"U+0061", "U+0062"})) << reply << ": the reply was typed";
		EXPECT_EQ(d.decoder.take_reports(), terminal_report::synchronized_output) << reply;
		EXPECT_EQ(d.decoder.synchronized_output(), supported) << reply;
	}
	// Another mode's answer is the probe's (#410), and one without the `$`
	// says nothing: neither is about 2026.
	driver other;
	other.feed("\x1B[?2027;2$y\x1B[?2026;2y");
	EXPECT_EQ(other.decoder.take_reports(), terminal_report::probe);
	EXPECT_FALSE(other.decoder.synchronized_output());
	EXPECT_TRUE(other.events.empty());
}

TEST(LeshperDecodeSynchronizedOutput, ASplitAnswerIsOneAnswerAheadOfTheOthers) {
	static constexpr std::string_view batch = "\x1B[?2026;2$y\x1B[?0u\x1B[?62;22c";
	for (size_t at = 1; at < batch.size(); ++at) {
		driver d;
		d.feed(batch.substr(0, at));
		d.feed(batch.substr(at));
		EXPECT_TRUE(d.events.empty()) << "split after " << at;
		EXPECT_EQ(d.decoder.take_reports(), terminal_report::synchronized_output
		                                        | terminal_report::keyboard_flags
		                                        | terminal_report::primary_attributes)
			<< "split after " << at;
		EXPECT_TRUE(d.decoder.synchronized_output()) << "split after " << at;
	}
}

// #381, ADR-0023 B15: the answer to DECXCPR (`CSI ? 6 n`), the frame's row.
TEST(LeshperDecodePosition, TheDecPrivateAnswerIsNotedWheneverItComes) {
	driver d;
	d.feed("a" "\x1B[?24;1R" "b");
	EXPECT_EQ(d.seen(), (lines{"U+0061", "U+0062"})) << "the typeahead around it is typed";
	EXPECT_EQ(d.decoder.take_reports(), terminal_report::cursor_position);
	EXPECT_EQ(d.decoder.take_position(), 24u);
	EXPECT_EQ(d.decoder.take_position(), 0u) << "taken once";
	// With a page number, xterm's full form.
	d.feed("\x1B[?7;12;1R");
	EXPECT_EQ(d.decoder.take_position(), 7u);
}

TEST(LeshperDecodePosition, ASplitAnswerIsOneAnswer) {
	static constexpr std::string_view answer = "\x1B[?24;80R";
	for (size_t at = 1; at < answer.size(); ++at) {
		driver d;
		d.decoder.expect_position();
		d.feed(answer.substr(0, at));
		d.feed(answer.substr(at));
		EXPECT_TRUE(d.events.empty()) << "split after " << at;
		EXPECT_EQ(d.decoder.take_position(), 24u) << "split after " << at;
		EXPECT_FALSE(d.decoder.awaiting_position());
	}
}

// #396: the answer cut in two with the escape timeout passing between the
// halves - a busy machine, a slow link. `ESC [ ?` is no key, so it waits for
// `report_timeout` and is still one answer; nothing of it is typed.
TEST(LeshperDecodePosition, AnAnswerCutPastTheEscapeTimeoutIsStillOneAnswer) {
	driver d;
	d.decoder.expect_position();
	d.feed("\x1B[?2");
	d.wait(default_escape_timeout * 4);
	EXPECT_TRUE(d.events.empty()) << "the first half was typed: " << ::testing::PrintToString(d.seen());
	d.feed("4;1Rl");
	EXPECT_EQ(d.decoder.take_position(), 24u);
	ASSERT_EQ(d.events.size(), 1u) << ::testing::PrintToString(d.seen());
	EXPECT_EQ(std::get<key_event>(d.events[0]).codepoint, U'l');
}

// And one that never ends loses no key: past `report_timeout` the ordinary
// rule types it, as an unanswered Escape would be.
TEST(LeshperDecodePosition, AReportThatNeverEndsIsTypedAfterItsLongerWait) {
	driver d;
	d.feed("\x1B[?2");
	d.wait(default_escape_timeout * 4);
	EXPECT_TRUE(d.events.empty());
	d.wait(report_timeout);
	EXPECT_EQ(d.events.size(), 4u) << ::testing::PrintToString(d.seen());
	// And a lone Escape after it waits the ordinary 25 ms, not the longer one.
	d.events.clear();
	d.feed("\x1B");
	d.wait(default_escape_timeout);
	EXPECT_EQ(d.events.size(), 1u) << ::testing::PrintToString(d.seen());
}

TEST(LeshperDecodePosition, APlainAnswerIsReadOnlyWhileAwaitedAndNeverAtRowOne) {
	// Awaited, row above 1: the answer, and the wait is over.
	driver d;
	d.decoder.expect_position();
	d.feed("\x1B[12;5R");
	EXPECT_TRUE(d.events.empty());
	EXPECT_EQ(d.decoder.take_position(), 12u);
	EXPECT_FALSE(d.decoder.awaiting_position());
	// Not awaited: the same bytes are dropped, as any report the floor does
	// not read, and they name no row.
	d.feed("\x1B[12;5R");
	EXPECT_EQ(d.decoder.take_position(), 0u);
	// Row 1 is Shift-F3's spelling too: the key wins, even while awaited.
	driver f3;
	f3.decoder.expect_position();
	f3.feed("\x1B[1;2R");
	EXPECT_EQ(f3.events.size(), 1u);
	EXPECT_EQ(f3.decoder.take_position(), 0u);
	EXPECT_TRUE(f3.decoder.awaiting_position());
}

// ---------------------------------------------------------------------------
// Back to legacy bytes (#264): the keys an accept left, for the command.
// ---------------------------------------------------------------------------

namespace {

// Decodes `bytes` and spells every key back as a legacy terminal would; a key
// with no legacy form is a `?` in the answer, so a test sees the drop.
std::string legacy_of(std::string_view bytes) {
	driver d;
	d.feed(bytes);
	lesh::tl::small_string out;
	for (const event& one : d.events) {
		const auto* key = std::get_if<key_event>(&one);
		if (key == nullptr || !append_legacy_bytes(*key, out))
			out.push_back('?');
	}
	return std::string{std::string_view{out}};
}

std::string legacy_of(const key_event& key) {
	lesh::tl::small_string out;
	if (!append_legacy_bytes(key, out))
		return "?";
	return std::string{std::string_view{out}};
}

} // namespace

TEST(LeshperLegacyBytes, KittyTextAndControlsGoBackAsTheBytesTheyStandFor) {
	// Ctrl-A, Ctrl-W, Escape, Enter, Tab and Backspace in their CSI-u forms,
	// and text, which the protocol already sends as text.
	EXPECT_EQ(legacy_of("\x1B[97;5u\x1B[119;5u\x1B[27u\x1B[13u\x1B[9u\x1B[127u"),
	          "\x01\x17\x1B\r\t\x7F");
	EXPECT_EQ(legacy_of("h\xC3\xA9llo \xF0\x9F\x98\x80\r"), "h\xC3\xA9llo \xF0\x9F\x98\x80\r");
}

TEST(LeshperLegacyBytes, ChordsTheProtocolKeptApartFoldToTheirLegacyByte) {
	// Ctrl-I, Ctrl-M, Ctrl-[, Ctrl-Shift-G, Shift-Enter, Ctrl-Backspace: what a
	// legacy terminal could not tell apart goes back as the byte it would send.
	EXPECT_EQ(legacy_of("\x1B[105;5u\x1B[109;5u\x1B[91;5u\x1B[103;6u\x1B[13;2u\x1B[127;5u"),
	          "\t\r\x1B\x07\r\x7F");
	// Ctrl-1 and Ctrl-; have no control spelling: a legacy terminal sends the
	// key itself.
	EXPECT_EQ(legacy_of("\x1B[49;5u\x1B[59;5u"), "1;");
}

TEST(LeshperLegacyBytes, AltIsTheEscapePrefix) {
	// Alt-a, Ctrl-Alt-a, and Alt-Shift-. with flag 4's shifted key.
	EXPECT_EQ(legacy_of("\x1B[97;3u\x1B[97;7u\x1B[46:62;4u"), "\x1B" "a\x1B\x01\x1B>");
}

TEST(LeshperLegacyBytes, NamedKeysUseXtermsNormalCursorSpellings) {
	EXPECT_EQ(legacy_of(key_event::of(named_key::up)), "\x1B[A");
	EXPECT_EQ(legacy_of(key_event::of(named_key::right, {.ctrl = true})), "\x1B[1;5C");
	EXPECT_EQ(legacy_of(key_event::of(named_key::home, {.shift = true, .alt = true})),
	          "\x1B[1;4H");
	EXPECT_EQ(legacy_of(key_event::of(named_key::f1)), "\x1BOP");
	EXPECT_EQ(legacy_of(key_event::of(named_key::f4, {.shift = true})), "\x1B[1;2S");
	EXPECT_EQ(legacy_of(key_event::of(named_key::delete_forward)), "\x1B[3~");
	EXPECT_EQ(legacy_of(key_event::of(named_key::delete_forward, {.ctrl = true})), "\x1B[3;5~");
	EXPECT_EQ(legacy_of(key_event::of(named_key::f12)), "\x1B[24~");
	EXPECT_EQ(legacy_of(key_event::of(named_key::backspace)), "\x08");
	EXPECT_EQ(legacy_of(key_event::of(char32_t{0x09}, {.shift = true})), "\x1B[Z");
	// An application-mode arrow goes back in the mode a command starts in.
	EXPECT_EQ(legacy_of("\x1BOA"), "\x1B[A");
}

TEST(LeshperLegacyBytes, WhatALegacyTerminalSentGoesBackUnchanged) {
	// The identity, for every spelling the floor reads in its CSI form.
	constexpr std::string_view sent =
	    "ls -la\r\x01\x05\x17\x7F\x1B[A\x1B[1;5C\x1B[3~\x1B[5;2~\x1BOP\x1B[15~\x1B" "b\t\x1B[Z";
	EXPECT_EQ(legacy_of(sent), std::string{sent});
}

TEST(LeshperLegacyBytes, ANonScalarHasNoLegacyFormAndAppendsNothing) {
	lesh::tl::small_string out{"x"};
	EXPECT_FALSE(append_legacy_bytes(key_event::of(char32_t{0xD800}), out));
	EXPECT_FALSE(append_legacy_bytes(key_event::of(char32_t{0x110000}), out));
	EXPECT_EQ(std::string_view{out}, "x");
}

TEST(LeshperKeymap, ALegacySpellingDropsWhatLegacyBytesCouldNotCarry) {
	EXPECT_EQ(legacy_spelling(key_event::of(0x07, {.shift = true})), key_event::of(0x07));
	EXPECT_EQ(legacy_spelling(key_event::of(0x09, {.ctrl = true})), key_event::of(0x09));
	EXPECT_EQ(legacy_spelling(key_event::of(0x0D, {.shift = true, .alt = true})),
	          key_event::of(0x0D, {.alt = true}));
	EXPECT_EQ(legacy_spelling(key_event::of(U'1', {.ctrl = true})), key_event::of(U'1'));
	// Identity for everything a legacy terminal sends.
	EXPECT_EQ(legacy_spelling(key_event::of(U'a', {.alt = true})), key_event::of(U'a', {.alt = true}));
	EXPECT_EQ(legacy_spelling(key_event::of(named_key::left, {.ctrl = true})),
	          key_event::of(named_key::left, {.ctrl = true}));
}

TEST(LeshperKeymap, AnUnboundKittyChordReachesItsLegacyBinding) {
	// Ctrl-Shift-A under the protocol is U+0001 with shift; nothing binds that,
	// so it runs what Ctrl-A runs.
	state s;
	apply_edit(s, position{}, position{}, "echo hi");
	s.cursor = s.buffer.end_position();
	(void)step(s, key_event::of(0x01, {.shift = true}));
	EXPECT_EQ(s.cursor, position{}) << "Ctrl-Shift-A moved to the start, as Ctrl-A does";

	// Alt survives the fold, because legacy bytes spell it: M-C-a is not C-a.
	state alt;
	apply_edit(alt, position{}, position{}, "echo hi");
	alt.cursor = alt.buffer.end_position();
	(void)step(alt, key_event::of(0x01, {.alt = true}));
	EXPECT_EQ(alt.cursor, alt.buffer.end_position()) << "M-C-a is unbound and stays so";
}

TEST(LeshperKeymap, ABindingForTheChordItselfWinsOverTheFallback) {
	// #259's case: something IS bound to Ctrl-Shift-A, so the fold never runs.
	state s;
	apply_edit(s, position{}, position{}, "echo hi");
	s.cursor = s.buffer.end_position();
	keymap* emacs = context_of(s).keymaps().find("emacs");
	ASSERT_NE(emacs, nullptr);
	std::string chord;
	encode_key(key_event::of(0x01, {.shift = true}), chord);
	emacs->bind(chord, "backward_char");
	(void)step(s, key_event::of(0x01, {.shift = true}));
	EXPECT_EQ(s.cursor, position::from_byte_offset(6)) << "the chord's own binding ran, not Ctrl-A's";
}

// ---------------------------------------------------------------------------
// Bracketed paste (F-6).
// ---------------------------------------------------------------------------

TEST(LeshperDecodePaste, AWholePasteIsExactlyOneEvent) {
	driver d;
	d.feed("\x1B[200~hello world\x1B[201~");
	EXPECT_EQ(d.seen(), (lines{"paste[hello world]"}));
	EXPECT_EQ(d.events.size(), 1u) << "F-6: one mutation, one undo step, one redraw";
	EXPECT_FALSE(d.decoder.holding());
}

TEST(LeshperDecodePaste, ThePayloadIsTextEvenWhenItLooksLikeKeys) {
	// The whole point of bracketed paste: a newline in a paste is a newline in
	// the buffer, not Enter, and an escape sequence in a paste is characters.
	driver d;
	d.feed("\x1B[200~one\ntwo\x1B[A\x03\x1B[201~");
	EXPECT_EQ(d.events.size(), 1u);
	const auto* pasted = std::get_if<paste_event>(&d.events.front());
	ASSERT_NE(pasted, nullptr);
	EXPECT_EQ(pasted->text, "one\ntwo\x1B[A\x03");
}

TEST(LeshperDecodePaste, APasteSplitAcrossReadsIsStillOneEvent) {
	driver d;
	d.feed("\x1B[200~ab");
	EXPECT_TRUE(d.events.empty());
	d.feed("cd\x1B[");
	EXPECT_TRUE(d.events.empty()) << "the terminator's first bytes must be held back";
	d.feed("201~");
	EXPECT_EQ(d.seen(), (lines{"paste[abcd]"}));
}

TEST(LeshperDecodePaste, APasteArrivingOneByteAtATimeIsStillOneEvent) {
	driver d;
	// Every boundary in the payload AND in both markers falls between reads.
	d.feed_byte_at_a_time("\x1B[200~abc\x1B[201~");
	EXPECT_EQ(d.seen(), (lines{"paste[abc]"}));
}

TEST(LeshperDecodePaste, APasteInFlightNeverTimesOut) {
	// F-6's payload may take many reads; a deadline would cut it in half.
	driver d;
	d.feed("\x1B[200~half a paste");
	EXPECT_FALSE(d.decoder.deadline().has_value());
	EXPECT_TRUE(d.decoder.holding());

	d.wait(10 * default_escape_timeout);
	EXPECT_TRUE(d.events.empty());

	d.feed(" and the rest\x1B[201~");
	EXPECT_EQ(d.seen(), (lines{"paste[half a paste and the rest]"}));
}

TEST(LeshperDecodePaste, MalformedBytesInAPasteDegradeTheSameWayTypedOnesDo) {
	driver d;
	d.feed("\x1B[200~a\xC3(b\x1B[201~");
	EXPECT_EQ(d.seen(), (lines{"paste[a\xEF\xBF\xBD(b]"}));
}

TEST(LeshperDecodePaste, AnEmptyPasteIsStillOneEventAndAClosingMarkerAloneIsNone) {
	driver empty;
	empty.feed("\x1B[200~\x1B[201~");
	EXPECT_EQ(empty.seen(), (lines{"paste[]"}));

	driver stray;
	stray.feed("\x1B[201~" "x");
	EXPECT_EQ(stray.seen(), (lines{"U+0078"}));
}

TEST(LeshperDecodePaste, ResetDropsAPasteInFlight) {
	// #98 hands the terminal to a child and takes it back; bytes in flight
	// belonged to the child.
	driver d;
	d.feed("\x1B[200~abandoned");
	d.decoder.reset();
	EXPECT_FALSE(d.decoder.holding());
	d.feed("x\x1B[201~");
	EXPECT_EQ(d.seen(), (lines{"U+0078"}));
}

// ---------------------------------------------------------------------------
// Replayability (N-3): the property the whole shape was chosen for.
// ---------------------------------------------------------------------------

namespace {

// One session's worth of bytes: typing, a multi-byte character, arrows in both
// spellings, a modified key, a paste with an escape sequence inside it, a
// malformed byte, and a kill-word. Ends on a complete key, so nothing is left
// waiting on the clock.
constexpr std::string_view recorded_bytes =
    "ls \xE4\xB8\xAD\x1B[D\x1B[1;5C\x1BOP\x1B[200~pasted \x1B[A text\x1B[201~\x80\x17";

} // namespace

TEST(LeshperDecodeReplay, TheSameBytesYieldTheSameEvents) {
	driver first;
	first.feed(recorded_bytes);
	driver second;
	second.feed(recorded_bytes);
	EXPECT_EQ(first.seen(), second.seen());
	EXPECT_FALSE(first.events.empty());
}

TEST(LeshperDecodeReplay, ChunkingDoesNotChangeTheEvents) {
	// Where the read boundaries fell is not part of the input. A recorded byte
	// log replayed in one gulp must decode to what the live session decoded
	// across however many read()s it took.
	driver whole;
	whole.feed(recorded_bytes);

	driver dribbled;
	dribbled.feed_byte_at_a_time(recorded_bytes);

	driver halved;
	halved.feed(recorded_bytes.substr(0, recorded_bytes.size() / 2));
	halved.feed(recorded_bytes.substr(recorded_bytes.size() / 2));

	EXPECT_EQ(dribbled.seen(), whole.seen());
	EXPECT_EQ(halved.seen(), whole.seen());
	EXPECT_FALSE(whole.decoder.holding());
}

TEST(LeshperDecodeReplay, DecodedKeysDriveTheEditorWithNoTerminalAnywhere) {
	// The seam #111 exists to close: bytes in one end, buffer text out the
	// other, and not a file descriptor in the process. Paste is absent here
	// because leshper_paste_tests.cpp (#121) drives it end to end; this asserts
	// only what the decoder promises.
	driver d;
	d.feed("echo \xE4\xB8\xAD\x1B[D" "x");

	state s;
	for (const event& one : d.events)
		step(s, one);

	EXPECT_EQ(std::string(s.buffer.text()), "echo x\xE4\xB8\xAD");
}


// ---------------------------------------------------------------------------
// The surface, the blitter and the diff (#112, F-37, N-3).
//
// The split is the ticket's, and it is the point of the design: SURFACE tests
// assert on cell grids and never look at a byte, BLITTER tests assert on the
// byte stream and never build a grid by hand. Nothing below opens a terminal;
// the blitter returns bytes and #98's loop is what writes them.
// ---------------------------------------------------------------------------

namespace {

// The glyphs of one row, concatenated. Continuation columns contribute
// nothing - the cluster to their left already spoke for them.
std::string glyphs_of(const cluster_pool& pool, const surface& painted, uint16_t row) {
	std::string out;
	for (uint16_t column = 0; column < painted.columns(); ++column) {
		const cell& one = painted.at(row, column);
		if (!one.glyph.is_continuation())
			out.append(pool.cluster_of(one.glyph));
	}
	return out;
}

// Named so a test reads as text rather than as escaped bytes.
constexpr std::string_view CJK_MIDDLE = "\xE4\xB8\xAD";  // U+4E2D, two columns
constexpr std::string_view CJK_SUN = "\xE6\x97\xA5";     // U+65E5, two columns
constexpr std::string_view E_ACUTE = "e\xCC\x81";        // e + U+0301, one cluster
constexpr std::string_view COMBINING_ACUTE = "\xCC\x81"; // U+0301 with no base
constexpr std::string_view FAMILY =
	"\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA6";      // woman ZWJ boy
constexpr std::string_view AMBIGUOUS = "\xC2\xA1";       // U+00A1, UAX #11 Ambiguous

} // namespace

// ---------------------------------------------------------------------------
// The cell (#97 decision 4).
// ---------------------------------------------------------------------------

TEST(LeshperCell, IsTheSmallPodTheDifferCanMemcmp) {
	// #97's constraint, checked at runtime as well as by the static_asserts in
	// surface.h: two cells built independently from the same inputs have the
	// same sixteen bytes. If a padding hole ever appears, memcmp starts
	// comparing uninitialised memory and every row looks changed.
	cluster_pool pool;
	const style pen{color::of_rgb(1, 2, 3), color::of_index(4), attribute::bold};

	surface first{2, 1};
	surface second{2, 1};
	first.write(pool, 0, 0, "x", pen);
	second.write(pool, 0, 0, "x", pen);

	EXPECT_EQ(std::memcmp(&first.at(0, 0), &second.at(0, 0), sizeof(cell)), 0);
	EXPECT_TRUE(first.at(0, 0) == second.at(0, 0));
	EXPECT_EQ(sizeof(cell), 16u);
}

TEST(LeshperCell, StoresWhatTheThemeAuthoredNotWhatTheTerminalCanShow) {
	// The other half of #97 decision 4: the cell is always truecolor-valued and
	// the surface never quantizes. A theme is authored once, and the 256-colour
	// answer is computed at emit time by the one piece of code that owns it.
	cluster_pool pool;
	surface painted{2, 1};
	painted.write(pool, 0, 0, "x",
	              style{color::of_rgb(200, 100, 50), color::of_default(), attribute::none});

	const color kept = painted.at(0, 0).pen.fg;
	EXPECT_EQ(kept.kind, color_kind::truecolor);
	EXPECT_EQ(kept.r, 200);
	EXPECT_EQ(kept.g, 100);
	EXPECT_EQ(kept.b, 50);
}

// ---------------------------------------------------------------------------
// The cluster pool.
// ---------------------------------------------------------------------------

TEST(LeshperClusterPool, GivesEqualClustersEqualIdsAcrossSurfaces) {
	// The property the whole differ rests on. Two surfaces interned against one
	// pool compare cell for cell; that is why the pool is a separate object a
	// caller holds rather than a member of `surface`.
	cluster_pool pool;
	EXPECT_EQ(pool.intern(FAMILY), pool.intern(FAMILY));
	EXPECT_NE(pool.intern(FAMILY), pool.intern(CJK_MIDDLE));
	EXPECT_EQ(pool.cluster_of(pool.intern(FAMILY)), FAMILY);
}

TEST(LeshperClusterPool, SeedsTheTwoIdsTheCellFixesAtCompileTime) {
	cluster_pool pool;
	EXPECT_EQ(pool.intern(""), grapheme_ref::continuation());
	EXPECT_EQ(pool.intern(" "), grapheme_ref::blank());
	EXPECT_EQ(pool.intern("a"), grapheme_ref::of_ascii('a'));
	EXPECT_TRUE(pool.cluster_of(grapheme_ref::continuation()).empty());
	EXPECT_EQ(pool.cluster_of(grapheme_ref::blank()), " ");
	// A default cell is a blank, which is what makes a cleared surface a
	// constant rather than a pass over the pool.
	EXPECT_EQ(cell{}.glyph, grapheme_ref::blank());
	EXPECT_EQ(blank_cell.width, 1);
}

TEST(LeshperClusterPool, InterningIsIdempotentSoTheTableDoesNotGrow) {
	cluster_pool pool;
	const size_t seeded = pool.size();
	const grapheme_ref first = pool.intern(CJK_MIDDLE);
	const size_t after_first = pool.size();
	EXPECT_EQ(after_first, seeded + 1);

	EXPECT_EQ(pool.intern(CJK_MIDDLE), first);
	EXPECT_EQ(pool.intern("z"), grapheme_ref::of_ascii('z'));
	EXPECT_EQ(pool.size(), after_first);  // ASCII never allocates an entry
}

TEST(LeshperClusterPool, StaysCorrectWhenItGrowsPastItsSeededEntries) {
	// The reason the storage is a deque. The map is keyed by a VIEW of the
	// stored bytes, and a cluster short enough for the small-string buffer keeps
	// its bytes inside the stored object - so storage that relocated its
	// elements would leave every key in the map dangling, and this test running
	// under ASan is what says so.
	cluster_pool pool;
	std::vector<std::string> clusters;
	std::vector<grapheme_ref> refs;
	for (int i = 0; i < 512; ++i) {
		clusters.push_back("x" + std::to_string(i));
		refs.push_back(pool.intern(clusters.back()));
	}

	for (size_t i = 0; i < clusters.size(); ++i) {
		EXPECT_EQ(pool.intern(clusters[i]), refs[i]);
		EXPECT_EQ(pool.cluster_of(refs[i]), clusters[i]);
	}
	EXPECT_EQ(pool.size(), 129u + clusters.size());
}

// ---------------------------------------------------------------------------
// The surface: cell grids, never bytes (N-3).
// ---------------------------------------------------------------------------

TEST(LeshperSurface, StartsBlankAndResizeClears) {
	cluster_pool pool;
	surface painted{4, 2};
	EXPECT_EQ(painted.columns(), 4);
	EXPECT_EQ(painted.rows(), 2);
	EXPECT_EQ(glyphs_of(pool, painted, 0), "    ");
	EXPECT_TRUE(painted.at(1, 3) == blank_cell);

	painted.write(pool, 0, 0, "hi", style{});
	painted.resize(3, 1);
	EXPECT_EQ(painted.columns(), 3);
	EXPECT_EQ(glyphs_of(pool, painted, 0), "   ");

	painted.write(pool, 0, 0, "hi", style{});
	painted.clear();
	EXPECT_EQ(glyphs_of(pool, painted, 0), "   ");
}

// #401: a resize blanks only what was touched, so every door that changes a
// cell - `write`, a mutable `at`, `touch_run` - has to be seen by the next
// one, under any geometry the storage is read in after it.
TEST(LeshperSurface, EveryTouchedCellIsBlankAfterAResizeToAnyShape) {
	cluster_pool pool;
	style red;
	red.attrs = attribute::bold;
	const auto all_blank = [](const surface& s) {
		for (std::uint16_t r = 0; r < s.rows(); ++r)
			for (std::uint16_t c = 0; c < s.columns(); ++c)
				if (!(s.at(r, c) == blank_cell))
					return false;
		return true;
	};
	surface s{10, 4};
	const std::pair<std::uint16_t, std::uint16_t> shapes[] = {
		{0, 0}, {10, 4}, {3, 13}, {40, 1}, {7, 6}, {10, 4}, {1, 40}};
	for (const auto& [columns, rows] : shapes) {
		s.write(pool, 0, 2, "ab\xe4\xb8\x96", red);   // a wide cluster at the end
		s.write(pool, 3, 9, "z", red);
		s.at(1, 0).glyph = grapheme_ref::of_ascii('q');
		cell* run = s.touch_run(2, 4, 8);
		for (int c = 4; c < 8; ++c)
			run[c].pen = red;
		s.resize(columns, rows);
		EXPECT_TRUE(all_blank(s)) << columns << "x" << rows;
		s.resize(10, 4);
		EXPECT_TRUE(all_blank(s));
	}
	s.write(pool, 1, 1, "hello", red);
	s.clear();
	EXPECT_TRUE(all_blank(s));
	EXPECT_TRUE(s == surface(10, 4));
}

TEST(LeshperSurface, LaysAsciiOneCellPerColumnAndCarriesTheStyle) {
	cluster_pool pool;
	surface painted{6, 1};
	const style pen{color::of_index(4), color::of_rgb(9, 9, 9),
	                attribute::bold | attribute::italic};

	EXPECT_EQ(painted.write(pool, 0, 1, "abc", pen), 4);
	EXPECT_EQ(glyphs_of(pool, painted, 0), " abc  ");
	for (uint16_t column = 1; column <= 3; ++column) {
		EXPECT_EQ(painted.at(0, column).width, 1);
		EXPECT_TRUE(painted.at(0, column).pen == pen);
	}
	EXPECT_TRUE(painted.at(0, 0) == blank_cell);
	EXPECT_TRUE(painted.at(0, 4) == blank_cell);
}

TEST(LeshperSurface, AWideClusterOwnsTwoColumnsAndTheSecondIsAContinuation) {
	cluster_pool pool;
	surface painted{5, 1};
	EXPECT_EQ(painted.write(pool, 0, 0, CJK_MIDDLE, style{}), 2);

	EXPECT_EQ(pool.cluster_of(painted.at(0, 0).glyph), CJK_MIDDLE);
	EXPECT_EQ(painted.at(0, 0).width, 2);
	EXPECT_TRUE(painted.at(0, 1).glyph.is_continuation());
	EXPECT_EQ(painted.at(0, 1).width, 0);
	// The column index IS the screen column - the invariant the blitter and
	// every test below depend on.
	EXPECT_TRUE(painted.at(0, 2) == blank_cell);
}

TEST(LeshperSurface, ACombiningMarkStaysInsideItsBasesCell) {
	// N-4: a combining mark is part of its base's cluster, so it is part of its
	// base's CELL. Summing per-codepoint widths would have made this two.
	cluster_pool pool;
	surface painted{4, 1};
	EXPECT_EQ(painted.write(pool, 0, 0, E_ACUTE, style{}), 1);
	EXPECT_EQ(pool.cluster_of(painted.at(0, 0).glyph), E_ACUTE);
	EXPECT_EQ(painted.at(0, 0).width, 1);
	EXPECT_TRUE(painted.at(0, 1) == blank_cell);
}

TEST(LeshperSurface, AZwjSequenceIsOneClusterInTwoColumns) {
	// The half of the problem #108 says no surveyed library solves: summing the
	// codepoints of woman-ZWJ-boy gives four columns where a terminal draws two,
	// and the cursor ends up two cells from where the user can see it.
	cluster_pool pool;
	surface painted{6, 1};
	EXPECT_EQ(painted.write(pool, 0, 0, FAMILY, style{}), 2);
	EXPECT_EQ(pool.cluster_of(painted.at(0, 0).glyph), FAMILY);
	EXPECT_EQ(painted.at(0, 0).width, 2);
	EXPECT_TRUE(painted.at(0, 1).glyph.is_continuation());
}

TEST(LeshperSurface, WidthComesFromThePolicySeamAndNotFromAHardcodedAnswer) {
	// #108 decision 3, and all this ticket owes it: the answer is not hardcoded
	// anywhere unreachable. Pass a policy that says UAX #11 Ambiguous is two
	// columns - what a CJK locale's terminal shows - and the grid changes with
	// nothing in the renderer changing.
	cluster_pool pool;
	surface narrow{4, 1};
	surface wide{4, 1};

	lesh::grapheme::width_policy cjk;
	cjk.ambiguous = 2;

	EXPECT_EQ(narrow.write(pool, 0, 0, AMBIGUOUS, style{}), 1);
	EXPECT_EQ(wide.write(pool, 0, 0, AMBIGUOUS, style{}, cjk), 2);
	EXPECT_EQ(narrow.at(0, 0).width, 1);
	EXPECT_EQ(wide.at(0, 0).width, 2);
	EXPECT_TRUE(wide.at(0, 1).glyph.is_continuation());
}

TEST(LeshperSurface, ClipsAtTheRightEdgeAndNeverWraps) {
	// Where a line breaks is layout (F-37) and reflow is F-38. This ring leaves
	// the seam and does not build it, so text that runs off the edge stops.
	cluster_pool pool;
	surface painted{3, 2};
	EXPECT_EQ(painted.write(pool, 0, 0, "abcd", style{}), 3);
	EXPECT_EQ(glyphs_of(pool, painted, 0), "abc");
	EXPECT_EQ(glyphs_of(pool, painted, 1), "   ");  // nothing wrapped onto row 1
}

TEST(LeshperSurface, AWideClusterThatWouldStraddleTheEdgeIsNotWritten) {
	cluster_pool pool;
	surface painted{2, 1};
	EXPECT_EQ(painted.write(pool, 0, 0, std::string("a").append(CJK_MIDDLE), style{}), 1);
	EXPECT_EQ(pool.cluster_of(painted.at(0, 0).glyph), "a");
	EXPECT_TRUE(painted.at(0, 1) == blank_cell);
}

TEST(LeshperSurface, ControlCharactersAreNotPainted) {
	// HOW a control is DISPLAYED - `^C`, a tab expanded to the next stop - is an
	// editor decision. What the surface guarantees is that a control byte never
	// reaches the blitter's output, where it would corrupt the stream.
	cluster_pool pool;
	surface painted{6, 1};
	EXPECT_EQ(painted.write(pool, 0, 0, "a\tb\nc", style{}), 3);
	EXPECT_EQ(glyphs_of(pool, painted, 0), "abc   ");
}

TEST(LeshperSurface, AZeroWidthClusterJoinsTheCellBeforeItOrIsDropped) {
	// A mark with no base of its own. The terminal would attach it to whatever
	// precedes it, so the surface does too - otherwise a column index stops
	// being a screen column. With nothing to attach to, it is dropped.
	cluster_pool pool;

	surface joined{4, 1};
	// The tab breaks the cluster, so the acute arrives on its own.
	joined.write(pool, 0, 0, std::string("a\t").append(COMBINING_ACUTE).append("b"), style{});
	EXPECT_EQ(pool.cluster_of(joined.at(0, 0).glyph), std::string("a").append(COMBINING_ACUTE));
	EXPECT_EQ(joined.at(0, 0).width, 1);
	EXPECT_EQ(pool.cluster_of(joined.at(0, 1).glyph), "b");

	surface orphaned{4, 1};
	orphaned.write(pool, 0, 0, std::string(COMBINING_ACUTE).append("ab"), style{});
	EXPECT_EQ(glyphs_of(pool, orphaned, 0), "ab  ");
}

TEST(LeshperSurface, EqualityCoversTheGridTheSizeAndTheCursor) {
	cluster_pool pool;
	surface first{4, 1};
	surface second{4, 1};
	EXPECT_TRUE(first == second);

	first.write(pool, 0, 0, "a", style{});
	EXPECT_FALSE(first == second);
	second.write(pool, 0, 0, "a", style{});
	EXPECT_TRUE(first == second);

	first.write(pool, 0, 0, "a", style{color::of_index(2), color::of_default(), attribute::none});
	EXPECT_FALSE(first == second);  // same glyph, different pen
	second.write(pool, 0, 0, "a", style{color::of_index(2), color::of_default(), attribute::none});

	first.cursor().column = 2;
	EXPECT_FALSE(first == second);
	second.cursor().column = 2;
	EXPECT_TRUE(first == second);

	first.resize(5, 1);
	second.resize(4, 1);
	EXPECT_FALSE(first == second);
}

// ---------------------------------------------------------------------------
// The blitter: bytes, and only here (#97, F-37).
// ---------------------------------------------------------------------------

TEST(LeshperBlitter, NothingChangedIsNoBytes) {
	cluster_pool pool;
	surface before{10, 2};
	before.write(pool, 0, 0, "echo hi", style{});
	const surface after = before;

	EXPECT_EQ(blitter{pool}.update(before, after), "");
}

// #411: the bracket every frame is written in, around each of the blitter's
// three ways of writing one.
TEST(LeshperSynchronizedOutput, EachFrameKindIsWrappedOnlyWhenTheTerminalTakesIt) {
	cluster_pool pool;
	surface before{10, 2};
	before.write(pool, 0, 0, "echo hi", style{});
	surface after = before;
	after.write(pool, 0, 5, "yo", style{});
	const blitter blit{pool};
	const auto frame = [&](const synchronized_output& sync, int kind) {
		lesh::tl::small_string out;
		const std::size_t opened = sync.open(out);
		if (kind == 0)
			blit.update_into(before, after, out);
		else if (kind == 1)
			blit.paint_into(after, out);
		else
			blit.paint_from(cursor_placement{1, 0}, 2, after, out);
		sync.close(out, opened);
		return std::string{out.view()};
	};
	synchronized_output on;
	on.set(true);
	const synchronized_output off;
	for (int kind = 0; kind < 3; ++kind) {
		const std::string plain = frame(off, kind);
		ASSERT_FALSE(plain.empty()) << kind;
		EXPECT_EQ(plain.find("\x1b[?2026"), std::string::npos) << kind;
		EXPECT_EQ(frame(on, kind), "\x1b[?2026h" + plain + "\x1b[?2026l") << kind;
	}
}

TEST(LeshperSynchronizedOutput, AnEmptyFrameWritesNoMarkers) {
	cluster_pool pool;
	surface same{10, 1};
	same.write(pool, 0, 0, "echo", style{});
	synchronized_output sync;
	sync.set(true);
	lesh::tl::small_string out{"before"};
	const std::size_t opened = sync.open(out);
	blitter{pool}.update_into(same, same, out);
	sync.close(out, opened);
	EXPECT_EQ(out.view(), "before") << "the begin is taken back out, nothing else touched";
	// A flag that went down mid-frame still closes what it opened.
	const std::size_t again = sync.open(out);
	out.append(std::string_view{"x"});
	sync.set(false);
	sync.close(out, again);
	EXPECT_EQ(out.view(), "before\x1b[?2026hx\x1b[?2026l");
}

TEST(LeshperBlitter, OneChangedCellMovesThereAndWritesOnlyIt) {
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	after.write(pool, 0, 2, "x", style{});

	// Relative movement, never absolute: the surface is not the screen (F-39
	// scrolls shell output above it), so a row number would be a lie.
	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[2Cx\r");
}

TEST(LeshperBlitter, ARowThatGotShorterIsClearedNotSpacedOut) {
	// fish's trick: ESC[K says in three bytes what a run of spaces says in a
	// screen width. Deleting to end of line must not cost a repaint.
	cluster_pool pool;
	surface before{10, 1};
	before.write(pool, 0, 0, "hello", style{});
	surface after{10, 1};
	after.write(pool, 0, 0, "he", style{});

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[2C\x1b[K\r");
}

TEST(LeshperBlitter, EmitsOneSgrPerStyleRun) {
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	after.write(pool, 0, 0, "ab",
	            style{color::of_index(1), color::of_default(), attribute::bold});

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[1;38;5;1mab\x1b[0m\r");
}

TEST(LeshperBlitter, TurningEverythingOffIsTheResetWhichIsShortest) {
	// Bold to plain: `0` is one byte where `22` is two, so the reset wins.
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	after.write(pool, 0, 0, "a",
	            style{color::of_default(), color::of_default(), attribute::bold});
	after.write(pool, 0, 1, "b", style{});

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[1ma\x1b[0mb\r");
}

namespace {

// Two cells, `a` in `first` and `b` in `second`, painted onto a blank row: the
// bytes of the one style switch between them are what each case below pins.
std::string two_pens(style first, style second,
                     terminal_capabilities caps = terminal_capabilities::floor()) {
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	after.write(pool, 0, 0, "a", first);
	after.write(pool, 0, 1, "b", second);
	lesh::tl::small_string bytes = blitter{pool, caps}.update(before, after);
	return std::string{bytes.data(), bytes.size()};
}

constexpr color RED = color::of_index(1);
constexpr color BLUE = color::of_index(4);
constexpr color NONE = color::of_default();

} // namespace

TEST(LeshperBlitter, BoldOffUnderAColourIsTwentyTwoNotAReset) {
	// #395: `22` keeps the colour; the reset would have to restate it.
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::bold}, style{RED, NONE, attribute::none}),
	          "\x1b[1;38;5;1ma\x1b[22mb\x1b[0m\r");
}

TEST(LeshperBlitter, DimToBoldClearsIntensityThenRestatesBold) {
	// 22 is normal intensity: it clears bold AND dim, so the one that stays is
	// said again after it. Under a colour that beats the reset.
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::dim}, style{RED, NONE, attribute::bold}),
	          "\x1b[2;38;5;1ma\x1b[22;1mb\x1b[0m\r");
	// With nothing else to restate, `0;1` is a byte shorter than `22;1`.
	EXPECT_EQ(two_pens(style{NONE, NONE, attribute::dim}, style{NONE, NONE, attribute::bold}),
	          "\x1b[2ma\x1b[0;1mb\x1b[0m\r");
	// Bold and dim to dim: the same 22, and dim restated.
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::bold | attribute::dim},
	                   style{RED, NONE, attribute::dim}),
	          "\x1b[1;2;38;5;1ma\x1b[22;2mb\x1b[0m\r");
}

TEST(LeshperBlitter, ReverseItalicUnderlineAndStrikeEachHaveTheirOwnOff) {
	const style blue_bg{NONE, BLUE, attribute::none};
	const auto with = [&](attribute one) { return style{NONE, BLUE, one}; };
	EXPECT_EQ(two_pens(with(attribute::reverse), blue_bg), "\x1b[7;48;5;4ma\x1b[27mb\x1b[0m\r");
	EXPECT_EQ(two_pens(with(attribute::italic), blue_bg), "\x1b[3;48;5;4ma\x1b[23mb\x1b[0m\r");
	EXPECT_EQ(two_pens(with(attribute::underline), blue_bg), "\x1b[4;48;5;4ma\x1b[24mb\x1b[0m\r");
	EXPECT_EQ(two_pens(with(attribute::strikethrough), blue_bg),
	          "\x1b[9;48;5;4ma\x1b[29mb\x1b[0m\r");
}

TEST(LeshperBlitter, AColourBackToDefaultIsThirtyNineOrFortyNine) {
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::bold}, style{NONE, NONE, attribute::bold}),
	          "\x1b[1;38;5;1ma\x1b[39mb\x1b[0m\r");
	EXPECT_EQ(two_pens(style{NONE, BLUE, attribute::bold}, style{NONE, NONE, attribute::bold}),
	          "\x1b[1;48;5;4ma\x1b[49mb\x1b[0m\r");
}

TEST(LeshperBlitter, CombinedTransitionsPickTheShorterOfTheTwo) {
	// Reverse off and a new foreground, bold kept: `27;38;5;4` beats
	// `0;1;38;5;4`.
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::bold | attribute::reverse},
	                   style{BLUE, NONE, attribute::bold}),
	          "\x1b[1;7;38;5;1ma\x1b[27;38;5;4mb\x1b[0m\r");
	// Bold, italic and the foreground off, a background on: the specific
	// switches (`22;23;39;48;5;4`) lose to the reset (`0;48;5;4`).
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::bold | attribute::italic},
	                   style{NONE, BLUE, attribute::none}),
	          "\x1b[1;3;38;5;1ma\x1b[0;48;5;4mb\x1b[0m\r");
	// Italic off and reverse on: `23;7` against `0;7`, the reset again.
	EXPECT_EQ(two_pens(style{NONE, NONE, attribute::italic}, style{NONE, NONE, attribute::reverse}),
	          "\x1b[3ma\x1b[0;7mb\x1b[0m\r");
}

TEST(LeshperBlitter, CurlAndPlainUnderlineReplaceEachOtherWithoutAnOff) {
	// One underline state at the terminal: `4` replaces a curl, `4:3` a line.
	terminal_capabilities curly;
	curly.undercurl = true;
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::undercurl},
	                   style{RED, NONE, attribute::underline}, curly),
	          "\x1b[4:3;38;5;1ma\x1b[4mb\x1b[0m\r");
	EXPECT_EQ(two_pens(style{RED, NONE, attribute::underline},
	                   style{RED, NONE, attribute::undercurl}, curly),
	          "\x1b[4;38;5;1ma\x1b[4:3mb\x1b[0m\r");
}

namespace {

// THE EQUIVALENCE (#395): a tiny SGR interpreter, independent of `sgr.h`,
// holding the cell state a terminal holds - intensity as two flags that `22`
// clears together, the underline as one three-way state - and the colours as
// the parameter text that set them.
struct terminal_pen {
	bool bold = false, dim = false, italic = false, reverse = false, strike = false;
	int underline = 0;  // 0 none, 1 plain, 2 curl
	std::string fg, bg;
	friend bool operator==(const terminal_pen&, const terminal_pen&) = default;
};

// The pen each printable byte of `bytes` was drawn in.
std::vector<terminal_pen> drawn_pens(std::string_view bytes) {
	std::vector<terminal_pen> drawn;
	terminal_pen pen;
	for (std::size_t at = 0; at < bytes.size(); ++at) {
		const char c = bytes[at];
		if (c == '\x1b' && at + 1 < bytes.size() && bytes[at + 1] == '[') {
			std::size_t end = at + 2;
			while (end < bytes.size() && !(bytes[end] >= 0x40 && bytes[end] <= 0x7E))
				++end;
			const std::string_view body = bytes.substr(at + 2, end - at - 2);
			if (end < bytes.size() && bytes[end] == 'm') {
				std::vector<std::string_view> fields;
				std::size_t from = 0;
				while (true) {
					const std::size_t semi = body.find(';', from);
					fields.push_back(body.substr(from, semi - from));
					if (semi == std::string_view::npos)
						break;
					from = semi + 1;
				}
				for (std::size_t i = 0; i < fields.size(); ++i) {
					const std::string_view f = fields[i];
					if (f == "" || f == "0") pen = terminal_pen{};
					else if (f == "1") pen.bold = true;
					else if (f == "2") pen.dim = true;
					else if (f == "3") pen.italic = true;
					else if (f == "4") pen.underline = 1;
					else if (f == "4:3") pen.underline = 2;
					else if (f == "7") pen.reverse = true;
					else if (f == "9") pen.strike = true;
					else if (f == "22") pen.bold = pen.dim = false;
					else if (f == "23") pen.italic = false;
					else if (f == "24") pen.underline = 0;
					else if (f == "27") pen.reverse = false;
					else if (f == "29") pen.strike = false;
					else if (f == "39") pen.fg.clear();
					else if (f == "49") pen.bg.clear();
					else if (f == "38" || f == "48") {
						const std::size_t count = fields[i + 1] == "5" ? 2 : 4;
						std::string spelled;
						for (std::size_t k = 1; k <= count; ++k)
							spelled.append(fields[i + k]).push_back(';');
						(f == "38" ? pen.fg : pen.bg) = spelled;
						i += count;
					} else {
						ADD_FAILURE() << "unexpected SGR parameter " << f;
					}
				}
			}
			at = end;
			continue;
		}
		if (static_cast<unsigned char>(c) >= 0x20)
			drawn.push_back(pen);
	}
	return drawn;
}

// The SGR switch the blitter emitted before #395: anything off, reset; then
// what is on, in a second sequence. Only to replay the old byte stream.
std::string old_colour(bool fg, color which, const terminal_capabilities& caps) {
	const std::string base = fg ? "3" : "4";
	switch (which.kind) {
		case color_kind::terminal_default: return base + "9";
		case color_kind::indexed: return base + "8;5;" + std::to_string(which.index);
		case color_kind::truecolor:
			if (caps.colors == color_depth::truecolor)
				return base + "8;2;" + std::to_string(which.r) + ";" + std::to_string(which.g)
				       + ";" + std::to_string(which.b);
			return base + "8;5;" + std::to_string(quantize_to_256(which.r, which.g, which.b));
	}
	return {};
}

style resolved_for(style raw, const terminal_capabilities& caps) {
	if (caps.colors == color_depth::monochrome)
		raw.fg = raw.bg = color::of_default();
	if (!caps.undercurl && has(raw.attrs, attribute::undercurl))
		raw.attrs = (raw.attrs & ~attribute::undercurl) | attribute::underline;
	return raw;
}

std::string old_switch(style& pen, style want, const terminal_capabilities& caps) {
	std::string out;
	if (want == pen)
		return out;
	if ((pen.attrs & ~want.attrs) != attribute::none) {
		out += "\x1b[0m";
		pen = style{};
		if (want == pen)
			return out;
	}
	std::string params;
	const auto add = [&](std::string_view one) {
		if (!params.empty())
			params.push_back(';');
		params.append(one);
	};
	const attribute added = want.attrs & ~pen.attrs;
	if (has(added, attribute::bold)) add("1");
	if (has(added, attribute::dim)) add("2");
	if (has(added, attribute::italic)) add("3");
	if (has(added, attribute::undercurl)) add("4:3");
	else if (has(added, attribute::underline)) add("4");
	if (has(added, attribute::reverse)) add("7");
	if (has(added, attribute::strikethrough)) add("9");
	if (want.fg != pen.fg) add(old_colour(true, want.fg, caps));
	if (want.bg != pen.bg) add(old_colour(false, want.bg, caps));
	pen = want;
	if (!params.empty())
		out += "\x1b[" + params + "m";
	return out;
}

// The pen a glyph in a cell styled `raw` must be drawn in, spelled from the
// default pen - where the old switch has no off to get wrong. Both underline
// bits mean the curl.
terminal_pen pen_of(style raw, const terminal_capabilities& caps) {
	raw = resolved_for(raw, caps);
	if (has(raw.attrs, attribute::undercurl))
		raw.attrs = raw.attrs & ~attribute::underline;
	style from;
	return drawn_pens(old_switch(from, raw, caps) + "a").back();
}

} // namespace

TEST(LeshperBlitter, SpecificOffsDrawTheSamePensAsResetAndRestateOverRandomPairs) {
	// #395's equivalence: over many random rows of pens, every glyph the blitter
	// paints is drawn in the pen its cell asks for, and in the same terminal
	// state the reset-and-restate bytes from before drew it in - and the rows
	// cost fewer bytes in all.
	//
	// One exception turns the second comparison off: a pen flagged with BOTH
	// underline bits. The old switch added a plain `4` over a curl that stayed
	// on, which made it plain; the new one compares underline states rather
	// than bits. Those rows are checked against the cells alone.
	const color palette[] = {color::of_default(), color::of_index(1), color::of_index(200),
	                         color::of_rgb(255, 0, 0), color::of_rgb(10, 20, 30)};
	terminal_capabilities depths[3];
	depths[1].colors = color_depth::truecolor;
	depths[1].undercurl = true;
	depths[2].colors = color_depth::monochrome;

	std::uint32_t seed = 395;
	const auto next = [&] {
		seed = seed * 1664525u + 1013904223u;
		return seed >> 8;
	};
	constexpr std::uint16_t width = 48;
	constexpr attribute both_lines = attribute::underline | attribute::undercurl;
	std::size_t new_bytes = 0, old_bytes = 0, compared_rows = 0;
	for (const terminal_capabilities& caps : depths) {
		for (int round = 0; round < 600; ++round) {
			// Four pens a row, so runs repeat and switches go both ways.
			style pens[4];
			bool both = false;
			for (style& pen : pens) {
				pen = style{palette[next() % 5], palette[next() % 5],
				            static_cast<attribute>(next() % 128)};
				if ((pen.attrs & both_lines) == both_lines && round % 2 == 0)
					pen.attrs = pen.attrs & ~attribute::underline;
				both = both || (pen.attrs & both_lines) == both_lines;
			}
			cluster_pool pool;
			surface row{width, 1};
			std::vector<terminal_pen> wanted;
			std::string old_stream;
			style old_pen;
			for (std::uint16_t column = 0; column < width; ++column) {
				const style pen = pens[next() % 4];
				row.write(pool, 0, column, "a", pen);
				wanted.push_back(pen_of(pen, caps));
				old_stream += old_switch(old_pen, resolved_for(pen, caps), caps);
				old_stream += 'a';
			}
			if (old_pen != style{})
				old_stream += "\x1b[0m";

			const lesh::tl::small_string painted = blitter{pool, caps}.paint(row);
			const std::string_view now{painted.data(), painted.size()};
			const std::vector<terminal_pen> drawn_now = drawn_pens(now);
			const std::vector<terminal_pen> drawn_before = drawn_pens(old_stream);
			ASSERT_EQ(drawn_now.size(), width);
			ASSERT_EQ(drawn_before.size(), width);
			for (std::size_t at = 0; at < width; ++at) {
				ASSERT_TRUE(drawn_now[at] == wanted[at])
					<< "round " << round << ", glyph " << at << "\n  now: "
					<< testing::PrintToString(std::string{now});
				if (!both)
					ASSERT_TRUE(drawn_now[at] == drawn_before[at])
						<< "round " << round << ", glyph " << at << "\n  now:    "
						<< testing::PrintToString(std::string{now}) << "\n  before: "
						<< testing::PrintToString(old_stream);
			}
			// And the row ends on the default pen, as the contract says.
			EXPECT_EQ(drawn_pens(std::string{now} + "x").back(), terminal_pen{});
			if (!both) {
				new_bytes += now.size();
				old_bytes += old_stream.size();
				++compared_rows;
			}
		}
	}
	EXPECT_GT(compared_rows, 900u);
	EXPECT_LT(new_bytes, old_bytes);
}

TEST(LeshperBlitter, EmitsTruecolorWhenTheTerminalHasItAndQuantizesWhenItDoesNot) {
	// #97: truecolor is opportunistic, the 256-colour downmap lives here and
	// only here, and the surface is identical in both cases.
	cluster_pool pool;
	surface before{3, 1};
	surface after = before;
	after.write(pool, 0, 0, "x",
	            style{color::of_rgb(255, 0, 0), color::of_default(), attribute::none});

	terminal_capabilities rich;
	rich.colors = color_depth::truecolor;
	EXPECT_EQ((blitter{pool, rich}.update(before, after)), "\x1b[38;2;255;0;0mx\x1b[0m\r");
	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[38;5;196mx\x1b[0m\r");
}

TEST(LeshperBlitter, AnIndexedColourPassesThroughUntouchedAtEveryDepth) {
	// An indexed colour names a slot in the user's palette, which the user may
	// have redefined. Resolving it to RGB would replace their choice with ours.
	cluster_pool pool;
	surface before{3, 1};
	surface after = before;
	after.write(pool, 0, 0, "x",
	            style{color::of_default(), color::of_index(33), attribute::none});

	terminal_capabilities rich;
	rich.colors = color_depth::truecolor;
	EXPECT_EQ((blitter{pool, rich}.update(before, after)), "\x1b[48;5;33mx\x1b[0m\r");
	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[48;5;33mx\x1b[0m\r");
}

TEST(LeshperBlitter, MonochromeEmitsNoColourAtAll) {
	cluster_pool pool;
	surface before{3, 1};
	surface after = before;
	after.write(pool, 0, 0, "x",
	            style{color::of_rgb(255, 0, 0), color::of_index(4), attribute::none});

	terminal_capabilities plain;
	plain.colors = color_depth::monochrome;
	EXPECT_EQ((blitter{pool, plain}.update(before, after)), "x\r");
}

TEST(LeshperBlitter, UndercurlIsOpportunisticAndDegradesToAnUnderline) {
	cluster_pool pool;
	surface before{3, 1};
	surface after = before;
	after.write(pool, 0, 0, "x",
	            style{color::of_default(), color::of_default(), attribute::undercurl});

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[4mx\x1b[0m\r");

	terminal_capabilities rich;
	rich.undercurl = true;
	EXPECT_EQ((blitter{pool, rich}.update(before, after)), "\x1b[4:3mx\x1b[0m\r");
}

TEST(LeshperBlitter, SkipsTheContinuationColumnOfAWideCluster) {
	// The wide glyph moved the terminal's cursor across both columns already;
	// emitting anything for the second would overwrite the right half.
	cluster_pool pool;
	surface before{5, 1};
	before.write(pool, 0, 0, CJK_MIDDLE, style{});
	surface after{5, 1};
	after.write(pool, 0, 0, CJK_MIDDLE,
	            style{color::of_default(), color::of_default(), attribute::bold});

	EXPECT_EQ(blitter{pool}.update(before, after),
	          std::string("\x1b[1m").append(CJK_MIDDLE).append("\x1b[0m\r"));
}

TEST(LeshperBlitter, ChangingAWideClusterReemitsItWhole) {
	cluster_pool pool;
	surface before{6, 1};
	before.write(pool, 0, 0, std::string("a").append(CJK_MIDDLE), style{});
	surface after{6, 1};
	after.write(pool, 0, 0, std::string("a").append(CJK_SUN), style{});

	EXPECT_EQ(blitter{pool}.update(before, after),
	          std::string("\x1b[1C").append(CJK_SUN).append("\r"));
}

TEST(LeshperBlitter, ACarriageReturnFollowsAGlyphInTheLastColumn) {
	// A glyph written into the last column leaves the terminal in pending wrap,
	// and whether the cursor has already moved to the next row is not knowable
	// from here. `\r` is the one sequence that settles it.
	cluster_pool pool;
	surface before{2, 2};
	surface after = before;
	after.write(pool, 0, 0, "ab", style{});
	after.write(pool, 1, 0, "c", style{});
	after.cursor() = cursor_placement{1, 1, true};

	EXPECT_EQ(blitter{pool}.update(before, after), "ab\r\x1b[1Bc");
}

TEST(LeshperBlitter, LeavesTheCursorWhereTheSurfaceSays) {
	cluster_pool pool;
	surface before{5, 3};
	surface after = before;
	after.cursor() = cursor_placement{1, 3, true};

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[1B\x1b[3C");
}

TEST(LeshperBlitter, ChangesCursorVisibilityOnlyWhenItChanges) {
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	EXPECT_EQ(blitter{pool}.update(before, after), "");

	after.cursor().visible = false;
	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[?25l");
	EXPECT_EQ(blitter{pool}.update(after, before), "\x1b[?25h");
}

TEST(LeshperBlitter, ADifferentSizeIsAFullRepaint) {
	// F-37: full repaint only on resize or explicit request. What a resize does
	// to CONTENT is F-38's reflow; diffing two grids of different shapes would
	// be inventing half of that answer here.
	cluster_pool pool;
	surface before{5, 1};
	before.write(pool, 0, 0, "hello", style{});
	surface after{3, 1};

	EXPECT_EQ(blitter{pool}.update(before, after), "\x1b[K");
}

TEST(LeshperBlitter, PaintWritesEveryRowAndClearsTheRest) {
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "hi", style{});

	EXPECT_EQ(blitter{pool}.paint(painted), "hi\x1b[K\r\n\x1b[K\x1b[1A");
}

// ---------------------------------------------------------------------------
// The right edge (#189): a soft-wrapped row is painted by writing THROUGH the
// wrap, so the terminal joins it to the row above as one logical line and
// reflows the pair the way `frame_top_above_cursor` assumes it will. A row that
// begins after a hard newline is still positioned to.
// ---------------------------------------------------------------------------

TEST(LeshperBlitter, ASoftWrappedRowIsPaintedByWritingThroughTheWrap) {
	// No `\r`, no `ESC[B`, no positioning of any kind between the two rows: the
	// glyph that starts the second row IS the move, and emitting it while the
	// terminal holds a pending wrap is what marks the first row as continued.
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "abcd", style{});
	painted.write(pool, 1, 0, "ef", style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{1, 2, true};

	const std::string bytes = blitter{pool}.paint(painted);
	EXPECT_EQ(bytes, "abcdef\x1b[K");
	EXPECT_EQ(bytes.find("\x1b[1B"), std::string::npos) << bytes;
	EXPECT_EQ(bytes.find('\r'), std::string::npos) << bytes;
}

TEST(LeshperBlitter, ARowAfterAHardNewlineIsStillPositionedTo) {
	// The same cells, and the only difference is what kind of line row one
	// begins. A hard row is a line of its own to the terminal, and the way to
	// reach a line of its own is to move to it.
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "abcd", style{});
	painted.write(pool, 1, 0, "ef", style{});
	painted.cursor() = cursor_placement{1, 2, true};
	ASSERT_TRUE(painted.row_starts_hard_line(1)) << "hard is the default";

	EXPECT_EQ(blitter{pool}.paint(painted), "abcd\r\nef\x1b[K");
}

TEST(LeshperBlitter, AMixedFrameUsesEachWhereItIsDue) {
	// A wrapped line and then a hard newline - what a two-line buffer whose
	// first line is too long looks like. One join, one move.
	cluster_pool pool;
	surface painted{4, 3};
	painted.write(pool, 0, 0, "abcd", style{});
	painted.write(pool, 1, 0, "ef", style{});
	painted.write(pool, 2, 0, "gh", style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{2, 2, true};

	EXPECT_EQ(blitter{pool}.paint(painted), "abcdef\x1b[K\r\ngh\x1b[K");
}

TEST(LeshperBlitter, TheBlankAWideClusterLeftAtTheEdgeIsWrittenThrough) {
	// A soft row is not always FULL: the one that wrapped because a two-column
	// cluster would have straddled the edge leaves a blank column behind. That
	// blank is written as a space, because the wrap is what the last glyph in the
	// row does and there has to BE a last glyph. Half a wide cluster is not an
	// option - #97's floor cannot express one.
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "abc", style{});
	painted.write(pool, 1, 0, CJK_MIDDLE, style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{1, 2, true};

	EXPECT_EQ(blitter{pool}.paint(painted),
	          std::string("abc ").append(CJK_MIDDLE).append("\x1b[K"));
}

TEST(LeshperBlitter, TheFramesLastRowIsNeverWrittenThroughAndCannotScroll) {
	// THE BOTTOM-RIGHT CORNER. Writing a glyph while the terminal holds a
	// pending wrap on the screen's last row scrolls the screen. It cannot happen:
	// a write-through only ever reaches the row BELOW, and the frame's last row
	// has none - so it keeps the ordinary ending, the last cell and then `\r`.
	cluster_pool pool;
	surface painted{2, 2};
	painted.write(pool, 0, 0, "ab", style{});
	painted.write(pool, 1, 0, "cd", style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{1, 1, true};

	const std::string bytes = blitter{pool}.paint(painted);
	EXPECT_EQ(bytes, "abcd\r\x1b[1C");
	EXPECT_TRUE(bytes.ends_with("\r\x1b[1C"))
		<< "a glyph after the last cell of the last row would scroll the screen";
}

TEST(LeshperBlitter, NeverErasesToEndOfLineWhileAWrapIsPending) {
	// fish's screen.rs and zsh's "clearing eol would be evil": with a wrap
	// pending the cursor is still ON the last column, so `ESC[K` erases the glyph
	// just written rather than a blank tail that is not there. One column wide is
	// the shape that reaches it - the blank the write-through owes the terminal
	// is itself in the last column.
	cluster_pool pool;
	surface painted{1, 2};
	painted.write(pool, 0, 0, "a", style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{1, 0, true};

	const std::string bytes = blitter{pool}.paint(painted);
	EXPECT_EQ(bytes, "a \r");
	EXPECT_EQ(bytes.find("\x1b[K"), std::string::npos) << bytes;
}

TEST(LeshperBlitter, ADiffThatRewritesASoftRowsLastColumnWritesThroughToo) {
	// The diff path positions absolutely, EXCEPT here: this update rewrote the
	// row above right up to its last column, so the terminal is holding a pending
	// wrap that only a glyph can spend correctly. Moving instead would cancel it
	// and turn a soft row hard - a rewrite must not change what kind of line a
	// row is.
	cluster_pool pool;
	surface before{4, 2};
	before.write(pool, 0, 0, "abcd", style{});
	before.write(pool, 1, 0, "ef", style{});
	before.set_row_starts_hard_line(1, false);
	before.cursor() = cursor_placement{1, 2, true};

	surface after = before;
	after.write(pool, 0, 3, "z", style{});
	after.write(pool, 1, 0, "g", style{});

	// Up to row zero's last column, the glyph, and then `g` with NOTHING between
	// them - the leading walk and the trailing return to the cursor are the diff
	// path's ordinary absolute moves.
	const std::string bytes = blitter{pool}.update(before, after);
	EXPECT_EQ(bytes, "\r\x1b[1A\x1b[3Czg\r\x1b[2C");
}

TEST(LeshperBlitter, ADiffThatLeavesASoftRowsLastColumnAlonePositionsAsBefore) {
	// The other half of the rule, and the reason the diff path needs no forcing:
	// when the last column was not rewritten the terminal's own wrap flag was
	// never disturbed, so moving to the next row cannot break a wrap that
	// already happened.
	cluster_pool pool;
	surface before{4, 2};
	before.write(pool, 0, 0, "abcd", style{});
	before.write(pool, 1, 0, "ef", style{});
	before.set_row_starts_hard_line(1, false);
	before.cursor() = cursor_placement{1, 2, true};

	surface after = before;
	after.write(pool, 0, 2, "Z", style{});
	after.write(pool, 1, 0, "g", style{});

	EXPECT_EQ(blitter{pool}.update(before, after), "\r\x1b[1A\x1b[2CZ\r\x1b[1Bg\r\x1b[2C");
}

TEST(LeshperBlitter, PaintFromWalksUpToTheFramesTopAndErasesWhatWasBelowIt) {
	// #185: a repaint with a frame still on screen REPLACES it. The cursor is
	// wherever the last frame left it - `start.row` rows below that frame's top -
	// so the sequence is `\r`, up, erase, and only then the paint.
	//
	// THE PAINT ITSELF IS TAKEN FROM `paint` RATHER THAN SPELLED OUT: the two
	// must agree byte for byte, because after the move the emitter is in exactly
	// the state `paint` starts in - row 0, column 0, no pending wrap, pen
	// default. Writing the escapes out by hand here would let them drift apart
	// and still pass.
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "hi", style{});
	std::string body{blitter{pool}.paint(painted)};
	// But for the move to the second row: only a first paint has to make it (#516).
	const std::size_t made = body.find('\n');
	ASSERT_NE(made, std::string::npos);
	body.replace(made, 1, "\x1b[1B");

	std::string out;
	blitter{pool}.paint_from(cursor_placement{0, 0}, painted, out);
	EXPECT_EQ(out, "\r\x1b[J" + body) << "already on the top row: no cursor-up at all";

	out.clear();
	blitter{pool}.paint_from(cursor_placement{1, 3}, painted, out);
	EXPECT_EQ(out, "\r\x1b[1A\x1b[J" + body) << "one row up, and the column is \\r's business";

	out.clear();
	blitter{pool}.paint_from(cursor_placement{3, 0}, painted, out);
	EXPECT_EQ(out, "\r\x1b[3A\x1b[J" + body);
}

TEST(LeshperBlitter, PaintFromAppendsLikeEveryOtherIntoForm) {
	cluster_pool pool;
	surface painted{4, 1};
	painted.write(pool, 0, 0, "hi", style{});

	std::string out = "keep:";
	blitter{pool}.paint_from(cursor_placement{2, 0}, painted, out);
	EXPECT_TRUE(out.starts_with("keep:\r\x1b[2A\x1b[J"));
}

// ---------------------------------------------------------------------------
// Growth at the screen's last row (#231): a frame taller than the one it
// replaces has rows the screen DOES NOT SHOW YET, and ESC[B cannot create one -
// issued on the screen's last row it clamps, and the growth paints over the
// input line, which is the menu-too-high defect. `\n` is the byte that creates
// a row: on the last row it scrolls, frame and cursor together, so every
// relative move after it is still true. `frame_rows` on `paint_from` is the
// caller's answer to "how many rows is the terminal showing of the frame I am
// replacing", and it is the bound between the two kinds of down-move.
// ---------------------------------------------------------------------------

TEST(LeshperBlitter, PaintFromCreatesTheGrownRowsWithLineFeedsNotCursorDown) {
	// A menu opening: the frame on screen is ONE row (the input line), the
	// desired frame is two - the input line and a menu row under it. The menu
	// row must be reached by `\n`, never by ESC[B.
	cluster_pool pool;
	surface painted{6, 2};
	painted.write(pool, 0, 0, "hi", style{});
	painted.write(pool, 1, 0, "menu", style{});
	painted.cursor() = cursor_placement{0, 2, true};

	std::string out;
	blitter{pool}.paint_from(cursor_placement{0, 2}, /*frame_rows=*/1, painted, out);
	EXPECT_EQ(out, "\r\x1b[Jhi\x1b[K\r\nmenu\x1b[K\r\x1b[1A\x1b[2C");
	EXPECT_EQ(out.find("\x1b[1B"), std::string::npos)
		<< "a row the screen does not show was reached by ESC[B, which clamps "
		   "on the last row: "
		<< out;
}

TEST(LeshperBlitter, PaintFromMovesWithinTheReplacedFrameAndCreatesOnlyBeyondIt) {
	// Two rows on screen, three desired: the second row is reached by ESC[B -
	// it exists, and moving between existing rows is the diff path's ordinary
	// vocabulary - and only the third is brought into existence with `\n`.
	cluster_pool pool;
	surface painted{6, 3};
	painted.write(pool, 0, 0, "a", style{});
	painted.write(pool, 1, 0, "b", style{});
	painted.write(pool, 2, 0, "c", style{});
	painted.cursor() = cursor_placement{0, 1, true};

	std::string out;
	blitter{pool}.paint_from(cursor_placement{1, 0}, /*frame_rows=*/2, painted, out);
	EXPECT_EQ(out, "\r\x1b[1A\x1b[Ja\x1b[K\r\x1b[1Bb\x1b[K\r\nc\x1b[K\r\x1b[2A\x1b[1C");
}

TEST(LeshperBlitter, PaintFromWithTheFramesOwnHeightIsTheOldFormByteForByte) {
	// The two-argument form IS the four-argument form told the frame is as tall
	// as what replaces it - no growth, no `\n`, the pre-#231 bytes exactly.
	cluster_pool pool;
	surface painted{4, 2};
	painted.write(pool, 0, 0, "hi", style{});

	std::string two_arg;
	blitter{pool}.paint_from(cursor_placement{1, 3}, painted, two_arg);
	std::string four_arg;
	blitter{pool}.paint_from(cursor_placement{1, 3}, painted.rows(), painted, four_arg);
	EXPECT_EQ(two_arg, four_arg);
	EXPECT_NE(two_arg.find("\x1b[1B"), std::string::npos)
		<< "with the frame as tall as the paint, ESC[B is still the move: " << two_arg;
}

TEST(LeshperBlitter, AWriteThroughEstablishesTheRowItCreated) {
	// A soft row a write-through created is REAL - the glyph that spent the wrap
	// scrolled or moved onto it - so a later positioning move down to it is
	// ESC[B, not a second creation. The hard row after the soft pair proves it:
	// the frame on screen is one row, the soft row is written through, and the
	// hard row below is the only one `\n` has to create.
	cluster_pool pool;
	surface painted{4, 3};
	painted.write(pool, 0, 0, "abcd", style{});
	painted.write(pool, 1, 0, "ef", style{});
	painted.write(pool, 2, 0, "gh", style{});
	painted.set_row_starts_hard_line(1, false);
	painted.cursor() = cursor_placement{2, 2, true};

	std::string out;
	blitter{pool}.paint_from(cursor_placement{0, 0}, /*frame_rows=*/1, painted, out);
	EXPECT_EQ(out, "\r\x1b[Jabcdef\x1b[K\r\ngh\x1b[K");
}

TEST(LeshperBlitter, TheIntoFormAppendsSoTheLoopCanReuseOneBuffer) {
	// N-2: the hot path keeps one buffer. The returning forms are the
	// convenience, not the primitive.
	cluster_pool pool;
	surface before{5, 1};
	surface after = before;
	after.write(pool, 0, 0, "x", style{});

	std::string out = "keep:";
	blitter{pool}.update_into(before, after, out);
	EXPECT_EQ(out, "keep:x\r");
}

TEST(LeshperBlitter, EmitsNoControlByteOfTheText) {
	cluster_pool pool;
	surface painted{8, 2};
	painted.write(pool, 0, 0, std::string("a\tb\n").append(CJK_MIDDLE), style{});
	painted.write(pool, 1, 0, FAMILY,
	              style{color::of_rgb(1, 2, 3), color::of_index(9),
	                    attribute::bold | attribute::undercurl});

	// The one `\r\n` between the two rows is the blitter's own.
	std::string bytes{blitter{pool}.paint(painted)};
	const std::size_t made = bytes.find("\r\n");
	ASSERT_NE(made, std::string::npos);
	bytes.erase(made, 2);
	for (const char byte : bytes) {
		const auto value = static_cast<unsigned char>(byte);
		if (value < 0x20)
			EXPECT_TRUE(value == 0x1B || value == '\r') << "control byte " << int(value);
	}
}

// ON THE SCREEN'S LAST ROW THE SECOND ROW HAS TO BE MADE (#516): ESC[B stays there,
// and the prompt's second line would stand on its first.
TEST(LeshperBlitter, AFirstPaintMakesTheRowsBelowItsFirst) {
	cluster_pool pool;
	surface painted{4, 3};
	painted.write(pool, 0, 0, "a", style{});
	painted.write(pool, 1, 0, "b", style{});
	painted.write(pool, 2, 0, "c", style{});
	EXPECT_EQ(blitter{pool}.paint(painted), "a\x1b[K\r\nb\x1b[K\r\nc\x1b[K\r\x1b[2A");
}

// ---------------------------------------------------------------------------
// Quantization, and the capability reads that decide whether it runs.
// ---------------------------------------------------------------------------

TEST(LeshperBlitter, QuantizesIntoTheCubeAndTheGreyRampButNeverThePalette) {
	EXPECT_EQ(quantize_to_256(255, 0, 0), 196);     // 16 + 36*5
	EXPECT_EQ(quantize_to_256(255, 255, 255), 231); // the cube's white corner
	EXPECT_EQ(quantize_to_256(0, 0, 0), 16);        // never 0: that slot is the user's
	EXPECT_EQ(quantize_to_256(95, 135, 175), 67);   // an exact cube point
	EXPECT_EQ(quantize_to_256(128, 128, 128), 244); // the ramp beats the cube on greys

	// Indices 0..15 are the user's palette and are never a target.
	for (int red = 0; red <= 255; red += 17)
		for (int green = 0; green <= 255; green += 17)
			for (int blue = 0; blue <= 255; blue += 17)
				EXPECT_GE(quantize_to_256(static_cast<uint8_t>(red),
				                          static_cast<uint8_t>(green),
				                          static_cast<uint8_t>(blue)),
				          16);
}

TEST(LeshperBlitter, ReadsCapabilitiesFromTheEnvironmentAndNeverAsksTheTerminal) {
	// #97 decision 2: assume first, trivial env reads only, no startup query.
	using caps = terminal_capabilities;
	EXPECT_EQ(caps::from_env("xterm-256color", nullptr, nullptr).colors,
	          color_depth::indexed_256);
	EXPECT_EQ(caps::from_env("xterm-256color", "truecolor", nullptr).colors,
	          color_depth::truecolor);
	EXPECT_EQ(caps::from_env("xterm-256color", "24bit", nullptr).colors,
	          color_depth::truecolor);
	EXPECT_EQ(caps::from_env("dumb", "truecolor", nullptr).colors, color_depth::monochrome);
	// Unset TERM is assumed xterm-256color (#393).
	EXPECT_EQ(caps::from_env(nullptr, "truecolor", nullptr).colors, color_depth::truecolor);
	EXPECT_EQ(caps::from_env(nullptr, nullptr, nullptr).colors, color_depth::indexed_256);
	EXPECT_EQ(caps::from_env("xterm-256color", "truecolor", "1").colors,
	          color_depth::monochrome);
	// Nothing announces undercurl and #97 forbids asking, so it stays off.
	EXPECT_FALSE(caps::from_env("xterm-256color", "truecolor", nullptr).undercurl);
	EXPECT_EQ(caps::floor().colors, color_depth::indexed_256);
}

// The shell's values give the same answers (#377): null data is unset, and
// unset and set-empty agree. A blitter told the new answer emits by it.
TEST(LeshperBlitter, TheShellsValuesAnswerAsTheEnvironmentDoes) {
	using caps = terminal_capabilities;
	constexpr std::string_view unset{};
	EXPECT_EQ(caps::from_values("xterm-256color", unset, unset),
	          caps::from_env("xterm-256color", nullptr, nullptr));
	EXPECT_EQ(caps::from_values("xterm-256color", "24bit", unset).colors, color_depth::truecolor);
	EXPECT_EQ(caps::from_values("xterm-256color", "truecolor", "").colors, color_depth::truecolor);
	EXPECT_EQ(caps::from_values("xterm-256color", "truecolor", "1").colors, color_depth::monochrome);
	EXPECT_EQ(caps::from_values("dumb", unset, unset).colors, color_depth::monochrome);
	EXPECT_EQ(caps::from_values(unset, unset, unset).colors, color_depth::indexed_256);
	EXPECT_EQ(caps::from_values("", unset, unset).colors, color_depth::indexed_256);
	EXPECT_EQ(caps::from_values(unset, unset, "1").colors, color_depth::monochrome);

	cluster_pool pool;
	blitter b{pool};
	b.set_capabilities(caps::from_values("xterm-256color", unset, "1"));
	EXPECT_EQ(b.capabilities().colors, color_depth::monochrome);
}

// ===========================================================================
// The action/reactor ABI (#93, ADR-0008, architecture spec 6.1).
//
// Everything below is the LeshperAbi* suites. They exercise the C surface the
// way a binding will - through abi.h, against handles the loop minted - because
// the property under test is not "the editor edits" but "the only way to make
// it edit is this one".
// ===========================================================================

namespace {

// A registry with the built-ins in it, and a loop to run them, in one line per
// test. The registry owns everything it hands out and frees it here (ADR-0007).
struct abi_fixture {
	registry actions;
	loop_harness loop{actions};

	abi_fixture() { register_builtin_actions(actions); }

	action_result run(state& s, std::string_view name) {
		return loop.invoke(s, name, invocation{});
	}

	action_result type_one(state& s, std::string_view bytes) {
		return loop.invoke(s, "self_insert",
		                   invocation{std::string(bytes)});
	}

	action_result type_all(state& s, std::string_view text) {
		action_result last;
		for (const char byte : text)
			last = type_one(s, std::string_view(&byte, 1));
		return last;
	}
};

// Reads the whole buffer back through the ABI, the way a binding must: ask how
// long it is, then ask for the bytes. No accessor lends a pointer, so there is
// no shorter way, and that is the point rather than an inconvenience.
std::string abi_buffer(lesh_editor* editor) {
	size_t length = 0;
	EXPECT_EQ(lesh_buffer_length(editor, &length), LESH_OK);
	std::string out(length, '\0');
	size_t written = 0;
	EXPECT_EQ(lesh_buffer_get(editor, out.data(), out.size(), &written), LESH_OK);
	return out;
}

std::string token_buffer(const lesh_request* request) {
	size_t length = 0;
	EXPECT_EQ(lesh_request_buffer_length(request, &length), LESH_OK);
	std::string out(length, '\0');
	size_t written = 0;
	EXPECT_EQ(lesh_request_buffer(request, out.data(), out.size(), &written), LESH_OK);
	return out;
}

int32_t nothing_action(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }
int32_t nothing_reactor(lesh_request*, void*) { return LESH_OK; }

int32_t count_calls(lesh_editor*, const lesh_invocation*, void* userdata) {
	++*static_cast<int*>(userdata);
	return LESH_OK;
}

} // namespace

// ---------------------------------------------------------------------------
// The registries.
// ---------------------------------------------------------------------------

TEST(LeshperAbiRegistry, NamesAreSnakeCaseAndNothingElse) {
	registry reg;
	EXPECT_EQ(lesh_action_register(&reg, "smart_accept", nothing_action, nullptr), LESH_OK);
	EXPECT_EQ(lesh_action_register(&reg, "a", nothing_action, nullptr), LESH_OK);
	EXPECT_EQ(lesh_action_register(&reg, "accept_line_2", nothing_action, nullptr), LESH_OK);

	// #93 fixed snake_case. Admitting the kebab spelling as well would make
	// `accept-line` and `accept_line` two actions that look like one.
	EXPECT_EQ(lesh_action_register(&reg, "accept-line", nothing_action, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_action_register(&reg, "AcceptLine", nothing_action, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_action_register(&reg, "2fast", nothing_action, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_action_register(&reg, "", nothing_action, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_action_register(&reg, "with space", nothing_action, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_action_register(&reg, "ok", nullptr, nullptr), LESH_ERR_INVAL);
}

TEST(LeshperAbiRegistry, RegistrationReplacesSoResourcingAnRcFileIsIdempotent) {
	// #101: an rc file read twice must leave one action, not two and not an
	// error. Replacement is what makes that free.
	registry reg;
	int first = 0;
	int second = 0;
	EXPECT_EQ(lesh_action_register(&reg, "greet", count_calls, &first), LESH_OK);
	EXPECT_EQ(lesh_action_register(&reg, "greet", count_calls, &second), LESH_OK);

	state s;
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, "greet", invocation{}).status, LESH_OK);
	EXPECT_EQ(first, 0);   // the first registration is gone, not shadowed
	EXPECT_EQ(second, 1);
}

TEST(LeshperAbiRegistry, TheDotOriginalIsMintedOnceAndCannotBeShadowed) {
	registry reg;
	int original_calls = 0;
	int wrapper_calls = 0;
	ASSERT_EQ(lesh_action_register(&reg, "accept_line", count_calls, &original_calls), LESH_OK);
	ASSERT_EQ(lesh_action_register(&reg, "accept_line", count_calls, &wrapper_calls), LESH_OK);

	state s;
	loop_harness loop(reg);
	loop.invoke(s, "accept_line", invocation{});
	EXPECT_EQ(wrapper_calls, 1);
	EXPECT_EQ(original_calls, 0);

	// `.accept_line` still reaches the first definition. That is what lets a
	// wrapper delegate, and what keeps F-18's recovery path off a name the user
	// has replaced.
	loop.invoke(s, ".accept_line", invocation{});
	EXPECT_EQ(original_calls, 1);
	EXPECT_EQ(wrapper_calls, 1);

	// An original you can overwrite is not one.
	EXPECT_EQ(lesh_action_register(&reg, ".accept_line", nothing_action, nullptr),
	          LESH_ERR_REFUSED);
	EXPECT_EQ(lesh_action_register(&reg, ".brand_new", nothing_action, nullptr),
	          LESH_ERR_REFUSED);
}

TEST(LeshperAbiRegistry, AWrapperDelegatingToTheOriginalIsOneUndoEntry) {
	// F-15 through the ABI, and #92's atomicity across it: the callee stages
	// into the caller's staging area, so two edits in two actions commit as one
	// replacement, one undo entry and one generation bump.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "shout",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          size_t at = 0;
		          lesh_cursor_get(editor, &at);
		          return lesh_buffer_replace(editor, at, at, "!", 1);
	          }, nullptr), LESH_OK);
	ASSERT_EQ(lesh_action_register(&reg, "shout",
	          [](lesh_editor* editor, const lesh_invocation* how, void*) -> int32_t {
		          const int32_t status = lesh_action_invoke(editor, ".shout", how);
		          if (status != LESH_OK)
			          return status;
		          size_t at = 0;
		          lesh_cursor_get(editor, &at);
		          return lesh_buffer_replace(editor, at, at, "!", 1);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	const action_result out = loop.invoke(s, "shout", invocation{});
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_EQ(std::string(s.buffer.text()), "!!");
	EXPECT_EQ(s.undo.step_count(), 1u);
	EXPECT_EQ(s.gen.value(), 1u);
}

TEST(LeshperAbiRegistry, TheRecursionCeilingIsAnErrorAndNotAStackOverflow) {
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "spin",
	          [](lesh_editor* editor, const lesh_invocation* how, void*) -> int32_t {
		          return lesh_action_invoke(editor, "spin", how);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, "spin", invocation{}).status,
	          LESH_ERR_RECURSION);
}

TEST(LeshperAbiRegistry, DispatchThroughAnUnregisteredNameIsAMissAndNotACrash) {
	abi_fixture fixture;
	state s;
	const action_result out = fixture.run(s, "no_such_action");
	EXPECT_EQ(out.status, LESH_ERR_NOTFOUND);
	EXPECT_TRUE(out.produced.empty());
	EXPECT_TRUE(s.buffer.empty());
}

TEST(LeshperAbiRegistry, ReactorRegistrationTakesAMaskAndRejectsBitsItDoesNotKnow) {
	registry reg;
	EXPECT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                nothing_reactor, nullptr), LESH_OK);
	EXPECT_EQ(lesh_reactor_register(&reg, "todo_marker",
	                                LESH_EVENT_BUFFER_CHANGED | LESH_EVENT_CURSOR_MOVED,
	                                nothing_reactor, nullptr), LESH_OK);
	// Subscribing to nothing is a mistake, not a subscription.
	EXPECT_EQ(lesh_reactor_register(&reg, "quiet", 0, nothing_reactor, nullptr),
	          LESH_ERR_INVAL);
	// The mask is reserved for additive growth, so an unknown bit is refused
	// rather than ignored: a reactor built against a newer header must not
	// silently receive fewer events than it asked for.
	EXPECT_EQ(lesh_reactor_register(&reg, "future", 0x80u, nothing_reactor, nullptr),
	          LESH_ERR_INVAL);

	int32_t exists = 0;
	EXPECT_EQ(lesh_reactor_exists(&reg, "todo_marker", &exists), LESH_OK);
	EXPECT_EQ(exists, 1);
	EXPECT_EQ(lesh_reactor_exists(&reg, "quiet", &exists), LESH_OK);
	EXPECT_EQ(exists, 0);
}

// #262: `set +o highlight` and `set +o autosuggest` unregister, so a reactor
// can leave the table, and a host caching it learns from the generation.
TEST(LeshperAbiRegistry, AReactorCanBeUnregisteredAndRegisteredAgain) {
	registry reg;
	ASSERT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                nothing_reactor, nullptr), LESH_OK);
	const std::uint64_t before = reg.reactors_generation;
	EXPECT_EQ(lesh_reactor_unregister(&reg, "todo_marker"), LESH_OK);
	EXPECT_GT(reg.reactors_generation, before) << "a caching host would keep dispatching to it";
	int32_t exists = 1;
	EXPECT_EQ(lesh_reactor_exists(&reg, "todo_marker", &exists), LESH_OK);
	EXPECT_EQ(exists, 0);
	const std::uint64_t after = reg.reactors_generation;
	EXPECT_EQ(lesh_reactor_unregister(&reg, "todo_marker"), LESH_ERR_NOTFOUND);
	EXPECT_EQ(reg.reactors_generation, after) << "a refused unregister changed the table";
	EXPECT_EQ(lesh_reactor_unregister(&reg, nullptr), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                nothing_reactor, nullptr), LESH_OK);
	EXPECT_EQ(lesh_reactor_exists(&reg, "todo_marker", &exists), LESH_OK);
	EXPECT_EQ(exists, 1);
}

// ---------------------------------------------------------------------------
// The built-ins, through the ABI and by no other route.
// ---------------------------------------------------------------------------

TEST(LeshperAbiBuiltins, EveryEnumBehaviourHasAnAbiRegistration) {
	// The claim ADR-0008 makes: built-ins are the registry's first clients,
	// registered through the identical signatures a binding would use. If one of
	// #107's behaviours is missing here, something is still reachable only
	// natively - which is the side door the whole design is against.
	abi_fixture fixture;
	const char* every[] = {"self_insert",       "delete_backward_char",
	                       "delete_backward_word", "backward_char",
	                       "forward_char",      "beginning_of_line",
	                       "end_of_line",       "undo",
	                       "redo"};
	for (const char* name : every) {
		int32_t exists = 0;
		EXPECT_EQ(lesh_action_exists(&fixture.actions, name, &exists), LESH_OK) << name;
		EXPECT_EQ(exists, 1) << name;
		// And its unshadowable original came with it.
		EXPECT_EQ(lesh_action_exists(&fixture.actions, ("." + std::string(name)).c_str(),
		                             &exists), LESH_OK);
		EXPECT_EQ(exists, 1) << name;
	}
	// action::none is the absence of a binding, not a behaviour, so it has no
	// registration - which is why the enum has ten members and the registry nine
	// actions.
	int32_t exists = 1;
	EXPECT_EQ(lesh_action_exists(&fixture.actions, "none", &exists), LESH_OK);
	EXPECT_EQ(exists, 0);
}

TEST(LeshperAbiEquivalence, TheAbiPathAndTheKeymapPathAgreeOnEveryBuiltIn) {
	// It used to be two implementations - editor.cpp's switch over an `action`
	// enum and builtin_actions.cpp over the ABI - and this test existed to catch
	// them drifting. #118 deleted the switch, so what it asserts now is the
	// stronger statement: a key pressed through the keymap stack reaches the same
	// registered action a binding would invoke by name, over a whole session and
	// over the whole state rather than the fields somebody remembered to check.
	// It is no longer a drift alarm; it is the equivalence itself.
	struct move {
		const char* abi_name;
		const char* keys;   // the bytes self_insert inserts; null for the rest
		event replay;       // the same thing, as the key a user would press
	};
	const move script[] = {
		{"self_insert", "e", key_event::of(U'e')},
		{"self_insert", "c", key_event::of(U'c')},
		{"self_insert", "h", key_event::of(U'h')},
		{"self_insert", "o", key_event::of(U'o')},
		{"self_insert", " ", key_event::of(U' ')},
		{"self_insert", "h", key_event::of(U'h')},
		{"self_insert", "i", key_event::of(U'i')},
		{"backward_char", nullptr, key_event::of(named_key::left)},
		{"backward_char", nullptr, key_event::of(named_key::left)},
		{"beginning_of_line", nullptr, key_event::of(named_key::home)},
		{"backward_char", nullptr, key_event::of(named_key::left)},
		{"end_of_line", nullptr, key_event::of(named_key::end)},
		{"delete_backward_char", nullptr, key_event::of(backspace_key)},
		{"delete_backward_word", nullptr, key_event::of(kill_word_key)},
		{"forward_char", nullptr, key_event::of(named_key::right)},
		{"self_insert", "x", key_event::of(U'x')},
		{"undo", nullptr, key_event::of(undo_key)},
		{"undo", nullptr, key_event::of(undo_key)},
	};

	abi_fixture fixture;
	state through_abi;
	state through_keymap;

	for (const move& one : script) {
		const action_result abi =
			one.keys != nullptr ? fixture.type_one(through_abi, one.keys)
			                    : fixture.run(through_abi, one.abi_name);
		EXPECT_EQ(abi.status, LESH_OK) << one.abi_name;

		const effects keymap = step(through_keymap, one.replay);

		EXPECT_EQ(std::string(through_abi.buffer.text()),
		          std::string(through_keymap.buffer.text())) << one.abi_name;
		EXPECT_EQ(through_abi.cursor.byte_offset(), through_keymap.cursor.byte_offset())
			<< one.abi_name;
		EXPECT_EQ(through_abi.gen.value(), through_keymap.gen.value()) << one.abi_name;
		EXPECT_EQ(through_abi.undo.step_count(), through_keymap.undo.step_count())
			<< one.abi_name;
		EXPECT_EQ(abi.produced.size(), keymap.size()) << one.abi_name;
	}

	// The change record (#119) is DISPATCH's, and this test's ABI side does not
	// dispatch - it calls the action directly, which is the whole shape of the
	// comparison. So the one field a direct invocation cannot produce is aligned
	// before the whole-state compare, rather than dropped from state equality
	// where N-3's replay needs it.
	through_abi.repeat = through_keymap.repeat;
	EXPECT_TRUE(through_abi == through_keymap);
	EXPECT_FALSE(through_abi.buffer.empty());   // and the script did something

	// Redo has no default key, so it is the one built-in the keymap path cannot
	// reach. Through the ABI it is an ordinary action like the other eight.
	const action_result redone = fixture.run(through_abi, "redo");
	EXPECT_EQ(redone.status, LESH_OK);
	EXPECT_FALSE(through_abi == through_keymap);
}

// RETIRED with #118: `MotionIsGraphemeWiseWhereTheEnumPathIsStillScalarWise`.
//
// It pinned a deliberate disagreement - the ABI moved by grapheme cluster
// through #108's segmenter while editor.cpp's enum switch stepped scalar values
// through `text_buffer::next_position` - and its whole value was that neither
// side could change without somebody noticing. #118 deleted the enum switch:
// dispatch resolves a name and invokes the registered action, so the ABI path
// IS the keymap path and there is no second answer left to disagree with. Motion
// is grapheme-cluster-wise everywhere, which is what F-3 asked for.
//
// What replaced it is `LeshperKeymapDispatch.MotionOverACombiningMarkMovesByThe
// WholeCluster` in leshper_keymap_tests.cpp: the same combining-acute input,
// asserted through `step` rather than through the fixture, because `step` is now
// the path that used to be wrong. `text_buffer`'s own scalar stepping is still
// tested where it belongs, in `LeshperBuffer`, and is no longer what a cursor
// key runs.

// ---------------------------------------------------------------------------
// Staging and the atomic commit.
// ---------------------------------------------------------------------------

TEST(LeshperAbiStaging, SixWritesInOneActionAreOneUndoEntryAndOneGenerationBump) {
	// #92 decision 3, A-12: writes stage and the loop commits atomically on
	// return. An action that builds its answer in pieces must not leave the user
	// six undo steps to walk back, and must not make the reactors recompute six
	// times over.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "spell_it_out",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          for (const char* piece : {"h", "e", "l", "l", "o", "!"}) {
			          size_t at = 0;
			          lesh_cursor_get(editor, &at);
			          const int32_t status = lesh_buffer_replace(editor, at, at, piece, 1);
			          if (status != LESH_OK)
				          return status;
		          }
		          return LESH_OK;
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	const action_result out = loop.invoke(s, "spell_it_out",
	                                      invocation{});
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_EQ(std::string(s.buffer.text()), "hello!");
	EXPECT_EQ(s.gen.value(), 1u);
	EXPECT_EQ(s.undo.step_count(), 1u);
	EXPECT_EQ(count_of<worker_request>(out.produced), 1u);

	// And it undoes as one.
	EXPECT_TRUE(s.undo_one());
	EXPECT_EQ(std::string(s.buffer.text()), "");
}

TEST(LeshperAbiStaging, AnActionThatChangesItsMindChangesNothing) {
	// The other half of staging: the buffer is not touched until the action
	// returns, so writing and then unwriting leaves no undo entry, no generation
	// bump and no redraw. On the enum path there is no way to express this at
	// all - the mutation has already happened.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "second_thoughts",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          lesh_buffer_replace(editor, 0, 0, "oops", 4);
		          return lesh_buffer_replace(editor, 0, 4, nullptr, 0);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	const action_result out = loop.invoke(s, "second_thoughts",
	                                      invocation{});
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_TRUE(s.buffer.empty());
	EXPECT_EQ(s.gen.value(), 0u);
	EXPECT_EQ(s.undo.step_count(), 0u);
	EXPECT_TRUE(out.produced.empty());
}

TEST(LeshperAbiStaging, AnActionSeesItsOwnWritesBeforeAnyoneElseDoes) {
	registry reg;
	static std::string seen_inside;
	static std::string seen_outside;
	seen_inside.clear();
	seen_outside = "unset";

	state s;
	ASSERT_EQ(lesh_action_register(&reg, "look",
	          [](lesh_editor* editor, const lesh_invocation*, void* userdata) -> int32_t {
		          lesh_buffer_replace(editor, 0, 0, "staged", 6);
		          seen_inside = abi_buffer(editor);
		          seen_outside = std::string(static_cast<state*>(userdata)->buffer.text());
		          return LESH_OK;
	          }, &s), LESH_OK);

	loop_harness loop(reg);
	loop.invoke(s, "look", invocation{});
	EXPECT_EQ(seen_inside, "staged");
	EXPECT_EQ(seen_outside, "");   // the real buffer was untouched while it ran
	EXPECT_EQ(std::string(s.buffer.text()), "staged");
}

TEST(LeshperAbiStaging, PositionsClampAndWriteRangesSnapToClusterBoundaries) {
	// #93: positions are byte offsets that clamp and snap, so no binding needs
	// grapheme geometry and no binding can leave half a cluster behind. The
	// offsets here are the kind a binding really produces - a byte index a user
	// typed into a variable, or one a regex handed back.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "vandalise",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          // [1, 2) is the middle of a three-byte cluster at both ends.
		          return lesh_buffer_replace(editor, 1, 2, "-", 1);
	          }, nullptr), LESH_OK);
	ASSERT_EQ(lesh_action_register(&reg, "way_past_the_end",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_buffer_replace(editor, 9000, 9001, "!", 1);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "e\xCC\x81z");
	s.cursor = s.buffer.end_position();

	loop.invoke(s, "vandalise", invocation{});
	// The whole cluster went, and what is left is well formed - not an "e" with
	// a stray combining mark, and not half a UTF-8 sequence.
	EXPECT_EQ(std::string(s.buffer.text()), "-z");
	EXPECT_EQ(s.cursor.byte_offset(), 1u);

	loop.invoke(s, "way_past_the_end", invocation{});
	EXPECT_EQ(std::string(s.buffer.text()), "-z!");
}

TEST(LeshperAbiStaging, TheCursorClampsAndSnapsAtCommit) {
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "aim_badly",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_cursor_set(editor, 2);   // inside "e" + combining acute
	          }, nullptr), LESH_OK);
	ASSERT_EQ(lesh_action_register(&reg, "aim_into_orbit",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_cursor_set(editor, 9000);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "e\xCC\x81z");

	loop.invoke(s, "aim_badly", invocation{});
	EXPECT_EQ(s.cursor.byte_offset(), 0u);   // back to where the cluster starts
	EXPECT_EQ(s.gen.value(), 0u);            // a cursor move is not a mutation

	loop.invoke(s, "aim_into_orbit", invocation{});
	EXPECT_EQ(s.cursor.byte_offset(), 4u);   // the end of the buffer, not past it
}

TEST(LeshperAbiStaging, SettingTheWholeBufferLeavesTheCursorWhereTheUserPutIt) {
	// `$BUFFER=...` in the lesh binding (F-14), with zle's semantics: replacing
	// the text does not move `$CURSOR`, it only clamps it.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "rewrite",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_buffer_set(editor, "ab", 2);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "abcdef");
	s.cursor = position::from_byte_offset(1);
	loop.invoke(s, "rewrite", invocation{});
	EXPECT_EQ(std::string(s.buffer.text()), "ab");
	EXPECT_EQ(s.cursor.byte_offset(), 1u);
	EXPECT_EQ(s.undo.step_count(), 1u);
	EXPECT_EQ(s.gen.value(), 1u);
}

TEST(LeshperAbiStaging, ARunOfSelfInsertsThroughTheAbiStillCoalesces) {
	// F-4 survives the trip through the ABI. The loop has no action names to go
	// by, so it decides from what the commit WAS: one grapheme cluster, inserted
	// at a point, whose bytes are the key that dispatched the action. Anything
	// else ends the run.
	abi_fixture fixture;
	state s;
	fixture.type_all(s, "abc");
	EXPECT_EQ(s.undo.step_count(), 1u);
	fixture.run(s, "backward_char");
	fixture.type_all(s, "d");
	EXPECT_EQ(s.undo.step_count(), 2u);
}

TEST(LeshperAbiStaging, AnActionsBlockWriteBreaksTheTypingRunOnBothSides) {
	// #146, and #121's ruling reaching every action rather than only the paste
	// branch: a staged write that is not the keystroke that dispatched it is its
	// own undo step, however much like a plain insertion it looks. The rule is
	// asserted here on an action nobody has written - which is the point of
	// deciding it from the commit rather than from a list of names.
	abi_fixture fixture;
	ASSERT_EQ(lesh_action_register(&fixture.actions, "stamp",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          size_t at = 0;
		          lesh_cursor_get(editor, &at);
		          return lesh_buffer_replace(editor, at, at, "XY", 2);
	          }, nullptr), LESH_OK);

	state s;
	fixture.type_all(s, "ab");
	fixture.run(s, "stamp");
	fixture.type_all(s, "cd");

	EXPECT_EQ(std::string(s.buffer.text()), "abXYcd");
	// Three steps, the same three a paste produces (#121): the run before, the
	// block write, and the run after.
	EXPECT_EQ(s.undo.step_count(), 3u);
}

TEST(LeshperAbiStaging, AOneCharacterBlockWriteBreaksTheRunToo) {
	// The case length alone cannot catch, and the reason the discriminator asks
	// whether the bytes ARE the keystroke. This action writes ONE cluster at the
	// cursor - byte for byte what `self_insert` writes - and is still not typing.
	abi_fixture fixture;
	ASSERT_EQ(lesh_action_register(&fixture.actions, "bang",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          size_t at = 0;
		          lesh_cursor_get(editor, &at);
		          return lesh_buffer_replace(editor, at, at, "!", 1);
	          }, nullptr), LESH_OK);

	state s;
	fixture.type_all(s, "ab");
	fixture.run(s, "bang");
	fixture.type_all(s, "cd");

	EXPECT_EQ(std::string(s.buffer.text()), "ab!cd");
	EXPECT_EQ(s.undo.step_count(), 3u);
}

TEST(LeshperAbiStaging, SelfInsertOfAMultiByteClusterStillCoalesces) {
	// The other end of the cluster test: `e` and a combining acute arrive as two
	// keystrokes and one cluster each, and neither is a block write. A rule that
	// counted BYTES rather than clusters would have broken the run here.
	abi_fixture fixture;
	state s;
	fixture.type_one(s, "e");
	fixture.type_one(s, "\xcc\x81");   // U+0301 COMBINING ACUTE ACCENT
	fixture.type_one(s, "\xc3\xa9");   // U+00E9, two bytes, one cluster
	EXPECT_EQ(std::string(s.buffer.text()), "e\xcc\x81\xc3\xa9");
	EXPECT_EQ(s.undo.step_count(), 1u);
}

// ---------------------------------------------------------------------------
// Capabilities: outcomes, history, injected input.
// ---------------------------------------------------------------------------

TEST(LeshperAbiOutcomes, LoopOutcomesAreRequestedAndNotReturned) {
	// ADR-0008: the return value is status only, so a new outcome is a new
	// function rather than a signature change. The action goes on running after
	// asking, and the loop reads the request once the writes have committed.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "smart_accept",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          size_t length = 0;
		          lesh_buffer_length(editor, &length);
		          if (length == 0)
			          return LESH_OK;   // nothing to accept, so nothing requested
		          lesh_accept_line(editor);
		          size_t at = 0;
		          lesh_cursor_get(editor, &at);
		          return lesh_buffer_replace(editor, at, at, " # accepted", 11);
	          }, nullptr), LESH_OK);

	state empty;
	loop_harness loop(reg);
	action_result out = loop.invoke(empty, "smart_accept",
	                                invocation{});
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_EQ(out.outcome, loop_outcome::none);

	state typed;
	typed.buffer.replace(typed.buffer.begin_position(), typed.buffer.begin_position(), "ls");
	typed.cursor = typed.buffer.end_position();
	out = loop.invoke(typed, "smart_accept", invocation{});
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_EQ(out.outcome, loop_outcome::accept_line);
	// The write it made after asking still landed: asking is not returning.
	EXPECT_EQ(std::string(typed.buffer.text()), "ls # accepted");
}

TEST(LeshperAbiOutcomes, EachOutcomeIsItsOwnFunctionAndTheLastAskWins) {
	registry reg;
	int which = 0;
	ASSERT_EQ(lesh_action_register(&reg, "ask",
	          [](lesh_editor* editor, const lesh_invocation*, void* userdata) -> int32_t {
		          switch (*static_cast<int*>(userdata)) {
		          case 0: return lesh_cancel_line(editor);
		          case 1: return lesh_exit(editor, 7);
		          case 2: return lesh_recursive_edit(editor);
		          default: break;
		          }
		          lesh_cancel_line(editor);
		          return lesh_exit(editor, 3);   // two asks in one action
	          }, &which), LESH_OK);

	state s;
	loop_harness loop(reg);
	const invocation how{};

	EXPECT_EQ(loop.invoke(s, "ask", how).outcome, loop_outcome::cancel_line);
	which = 1;
	action_result out = loop.invoke(s, "ask", how);
	EXPECT_EQ(out.outcome, loop_outcome::exit);
	EXPECT_EQ(out.exit_status, 7);
	which = 2;
	EXPECT_EQ(loop.invoke(s, "ask", how).outcome, loop_outcome::recursive_edit);
	which = 3;
	out = loop.invoke(s, "ask", how);
	EXPECT_EQ(out.outcome, loop_outcome::exit);
	EXPECT_EQ(out.exit_status, 3);
}

TEST(LeshperAbiOutcomes, PositiveStatusPassesThroughAsDomainStatus) {
	// One int32_t space: negatives are the ABI's, positives are the binding's. A
	// user action's exit status crosses without the ABI knowing that shells have
	// exit statuses.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "fails_the_shell_way",
	          [](lesh_editor*, const lesh_invocation*, void*) -> int32_t { return 130; },
	          nullptr), LESH_OK);
	state s;
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, "fails_the_shell_way",
	                      invocation{}).status, 130);
}

TEST(LeshperAbiOutcomes, HistoryMovementRefusesToShareAnActionWithAnEdit) {
	// Undo restores the buffer to a state the staged edits were never applied
	// to, so the two together are not asking for anything the history can mean.
	// Refused, loudly, rather than resolved by a coin flip.
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "edit_then_undo",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          lesh_buffer_replace(editor, 0, 0, "x", 1);
		          return lesh_undo(editor);
	          }, nullptr), LESH_OK);

	abi_fixture fixture;
	state s;
	fixture.type_all(s, "hi");
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, "edit_then_undo",
	                      invocation{}).status,
	          LESH_ERR_REFUSED);
}

TEST(LeshperAbiOutcomes, UndoingWithNothingToUndoIsNotAnError) {
	abi_fixture fixture;
	state s;
	const action_result out = fixture.run(s, "undo");
	EXPECT_EQ(out.status, LESH_OK);
	EXPECT_EQ(s.gen.value(), 0u);
	EXPECT_TRUE(out.produced.empty());
}

TEST(LeshperAbiOutcomes, PushedInputLandsInPendingAndNotInTheBuffer) {
	// F-7, zle's `zle -U`: pushed bytes are read back as though typed, through
	// the keymap. Splicing them into the buffer would be quicker and would put
	// leshper on a route the user's own bindings never see (A-12).
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "suggest",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_push_input(editor, "ls\x01", 3);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	loop.invoke(s, "suggest", invocation{});
	EXPECT_TRUE(s.buffer.empty());
	EXPECT_EQ(s.pending.injected, std::string("ls\x01", 3));
}

// ---------------------------------------------------------------------------
// Handles, and the copy-out contract.
// ---------------------------------------------------------------------------

TEST(LeshperAbiHandles, TheHandleGoesDeadWhenTheCallReturns) {
	// ADR-0008: handles are valid only for the call that received them, and
	// stashing one is undefined behaviour asserted in debug builds. What this
	// checks is the assertion's predicate - dying is the enforcement, not the
	// evidence.
	abi_fixture fixture;
	state s;
	EXPECT_FALSE(handle_is_live(fixture.loop.handle()));
	fixture.type_all(s, "hi");
	EXPECT_FALSE(handle_is_live(fixture.loop.handle()));

	static const lesh_editor* stashed = nullptr;
	static bool live_during_the_call = false;
	stashed = nullptr;
	live_during_the_call = false;
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "stash",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          stashed = editor;
		          live_during_the_call = handle_is_live(editor);
		          return LESH_OK;
	          }, nullptr), LESH_OK);
	loop_harness loop(reg);
	loop.invoke(s, "stash", invocation{});
	EXPECT_TRUE(live_during_the_call);
	EXPECT_FALSE(handle_is_live(stashed));
}

TEST(LeshperAbiHandles, ReadingCopiesOutAndSaysHowMuchWouldNotFit) {
	registry reg;
	static int32_t zero_capacity = LESH_OK;
	static int32_t too_small = LESH_OK;
	static size_t needed = 0;
	static std::string slice;
	ASSERT_EQ(lesh_action_register(&reg, "measure",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          zero_capacity = lesh_buffer_get(editor, nullptr, 0, &needed);
		          char cramped[2] = {0, 0};
		          size_t length = 0;
		          too_small = lesh_buffer_get(editor, cramped, sizeof(cramped), &length);
		          char room[8] = {};
		          size_t slice_length = 0;
		          lesh_buffer_read(editor, 2, 5, room, sizeof(room), &slice_length);
		          slice.assign(room, slice_length);
		          return LESH_OK;
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "abcdef");
	loop.invoke(s, "measure", invocation{});
	// Asking with no room is how a caller learns what to allocate, not a failure
	// to answer: the length comes back either way.
	EXPECT_EQ(zero_capacity, LESH_ERR_TOOSMALL);
	EXPECT_EQ(needed, 6u);
	EXPECT_EQ(too_small, LESH_ERR_TOOSMALL);
	EXPECT_EQ(slice, "cde");
}

TEST(LeshperAbiHandles, SelectionAccessorsAnswerFromTheModel) {
	// #96 has landed, so these three are backed rather than stubbed: the getter
	// reports the derived region and the setter takes one. The suites that
	// exercise the model itself are in leshper_selection_tests.cpp; this one
	// stays here to hold the ABI's own shape - the entry points did not have to
	// grow for the model to arrive.
	registry reg;
	static int32_t get_status = LESH_OK;
	static int32_t set_status = LESH_OK;
	static int32_t active = 1;
	active = 1;
	ASSERT_EQ(lesh_action_register(&reg, "select",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          size_t from = 0;
		          size_t to = 0;
		          get_status = lesh_selection_get(editor, &from, &to, &active);
		          set_status = lesh_selection_set(editor, 0, 1);
		          return LESH_OK;
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	loop.invoke(s, "select", invocation{});
	EXPECT_EQ(get_status, LESH_OK);
	EXPECT_EQ(active, 0);  // a fresh state has an anchor and no live region
	EXPECT_EQ(set_status, LESH_OK);
}

// ---------------------------------------------------------------------------
// Reactors: the token is the only mint, and the loop is the only applier.
// ---------------------------------------------------------------------------

namespace {

// The C trampoline half of the Lua sketch on #93, written in C++ against the
// same surface: find "TODO", emit a span over it in an interned semantic style.
int32_t todo_marker(lesh_request* request, void* userdata) {
	const std::string text = token_buffer(request);
	const size_t at = text.find("TODO");
	if (at == std::string::npos)
		return LESH_OK;
	return lesh_emit_span(request, at, at + 4, *static_cast<uint32_t*>(userdata));
}

int32_t count_reactor_calls(lesh_request*, void* userdata) {
	++*static_cast<int*>(userdata);
	return LESH_OK;
}

} // namespace

TEST(LeshperAbiReactors, AReactorSeesTheSnapshotAndEmitsThroughTheToken) {
	registry reg;
	uint32_t todo_style = LESH_STYLE_NONE;
	ASSERT_EQ(lesh_style_intern(&reg, "comment.todo", &todo_style), LESH_OK);
	EXPECT_NE(todo_style, LESH_STYLE_NONE);
	ASSERT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                todo_marker, &todo_style), LESH_OK);

	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "# TODO: later");
	s.gen.bump();

	loop_harness loop(reg);
	const lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_EQ(batches[0].reactor, "todo_marker");
	EXPECT_EQ(batches[0].status, LESH_OK);
	ASSERT_EQ(batches[0].spans.size(), 1u);
	EXPECT_EQ(batches[0].spans[0].start, 2u);
	EXPECT_EQ(batches[0].spans[0].end, 6u);
	EXPECT_EQ(batches[0].spans[0].style_id, todo_style);
	EXPECT_TRUE(batches[0].computed_against == s.gen);
}

TEST(LeshperAbiReactors, OnlyTheReactorsSubscribedToTheEventRun) {
	registry reg;
	int buffer_runs = 0;
	int cursor_runs = 0;
	ASSERT_EQ(lesh_reactor_register(&reg, "on_buffer", LESH_EVENT_BUFFER_CHANGED,
	                                count_reactor_calls, &buffer_runs), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "on_cursor", LESH_EVENT_CURSOR_MOVED,
	                                count_reactor_calls, &cursor_runs), LESH_OK);

	state s;
	loop_harness loop(reg);
	(void)loop.react(s, LESH_EVENT_CURSOR_MOVED);
	EXPECT_EQ(buffer_runs, 0);
	EXPECT_EQ(cursor_runs, 1);
	(void)loop.react(s, LESH_EVENT_BUFFER_CHANGED | LESH_EVENT_CURSOR_MOVED);
	EXPECT_EQ(buffer_runs, 1);
	EXPECT_EQ(cursor_runs, 2);
}

TEST(LeshperAbiReactors, AStaleBatchIsNotAppliedBecauseThereIsNowhereToApplyIt) {
	// N-4, in the shape ADR-0008 gave it: staleness is not checked in the
	// reactor, it is UNEXPRESSIBLE. There is no apply function in abi.h, so the
	// only route a batch has is through the loop, and the loop refuses one whose
	// generation has moved on.
	registry reg;
	uint32_t style = LESH_STYLE_NONE;
	ASSERT_EQ(lesh_style_intern(&reg, "comment.todo", &style), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                todo_marker, &style), LESH_OK);

	abi_fixture fixture;
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "TODO");
	s.cursor = s.buffer.end_position();
	s.gen.bump();

	loop_harness loop(reg);
	lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);

	// The user typed while the worker was thinking.
	fixture.type_all(s, "!");
	EXPECT_FALSE(apply_batch(s, batches[0]));
	EXPECT_TRUE(s.marks.layers().empty());

	// Recomputed against the buffer as it now is, the same reactor applies.
	batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_TRUE(apply_batch(s, batches[0]));
	ASSERT_EQ(s.marks.layers().size(), 1u);
	EXPECT_EQ(s.marks.layers()[0].spans.size(), 1u);
}

TEST(LeshperAbiReactors, TheSupersededPollIsCooperativeAndTheAnswerIsDroppedAnyway) {
	registry reg;
	state s;
	loop_harness loop(reg);
	static int32_t polled_before = -1;
	static int32_t polled_after = -1;
	polled_before = -1;
	polled_after = -1;
	ASSERT_EQ(lesh_reactor_register(&reg, "slow_thinker", LESH_EVENT_BUFFER_CHANGED,
	          [](lesh_request* request, void* userdata) -> int32_t {
		          lesh_request_superseded(request, &polled_before);
		          static_cast<loop_harness*>(userdata)->supersede();
		          lesh_request_superseded(request, &polled_after);
		          return polled_after != 0 ? LESH_ERR_SUPERSEDED : LESH_OK;
	          }, &loop), LESH_OK);

	const lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_EQ(polled_before, 0);
	EXPECT_EQ(polled_after, 1);
	// Giving up early is a courtesy to the worker, not a correctness mechanism:
	// a reactor that never polled would have had its answer dropped just the
	// same.
	EXPECT_EQ(batches[0].status, LESH_ERR_SUPERSEDED);
}

TEST(LeshperAbiReactors, TheEmittingReactorIsTheDecorationNamespace) {
	registry reg;
	uint32_t style = LESH_STYLE_NONE;
	ASSERT_EQ(lesh_style_intern(&reg, "comment.todo", &style), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "todo_marker", LESH_EVENT_BUFFER_CHANGED,
	                                todo_marker, &style), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "autosuggest", LESH_EVENT_BUFFER_CHANGED,
	          [](lesh_request* request, void*) -> int32_t {
		          size_t at = 0;
		          lesh_request_cursor(request, &at);
		          lesh_emit_virtual_text(request, at, " --help", 7);
		          return lesh_propose(request, LESH_PROPOSAL_AUTOSUGGESTION, "TODO --help", 11);
	          }, nullptr), LESH_OK);

	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "TODO");
	s.cursor = s.buffer.end_position();
	loop_harness loop(reg);

	for (reactor_batch& one : loop.react(s, LESH_EVENT_BUFFER_CHANGED))
		EXPECT_TRUE(apply_batch(s, one));
	ASSERT_EQ(s.marks.layers().size(), 2u);

	// A new batch from one reactor replaces that reactor's and touches nobody
	// else's, which is the whole of what a namespace has to do here. Both halves
	// of a batch are namespaced the same way (#144), so the proposal count is
	// asserted beside the span and text counts rather than separately.
	for (reactor_batch& one : loop.react(s, LESH_EVENT_BUFFER_CHANGED))
		EXPECT_TRUE(apply_batch(s, one));
	EXPECT_EQ(s.marks.layers().size(), 2u);

	size_t proposals = 0;
	size_t texts = 0;
	size_t spans = 0;
	for (const decorations::layer& one : s.marks.layers()) {
		texts += one.texts.size();
		spans += one.spans.size();
	}
	for (const applied_proposals::layer& one : s.proposals.layers())
		proposals += one.items.size();
	EXPECT_EQ(proposals, 1u);
	EXPECT_EQ(texts, 1u);
	EXPECT_EQ(spans, 1u);
}

TEST(LeshperAbiReactors, StylesAreInternedSemanticIdsAndInterningIsIdempotent) {
	// F-21: a span carries "comment.todo" and the theme decides what that looks
	// like at render. The reactor never names a colour.
	registry reg;
	uint32_t first = LESH_STYLE_NONE;
	uint32_t again = LESH_STYLE_NONE;
	uint32_t other = LESH_STYLE_NONE;
	EXPECT_EQ(lesh_style_intern(&reg, "comment.todo", &first), LESH_OK);
	EXPECT_EQ(lesh_style_intern(&reg, "comment.todo", &again), LESH_OK);
	EXPECT_EQ(lesh_style_intern(&reg, "command.unknown", &other), LESH_OK);
	EXPECT_EQ(first, again);
	EXPECT_NE(first, other);
	EXPECT_NE(first, LESH_STYLE_NONE);

	char name[32] = {};
	size_t length = 0;
	EXPECT_EQ(lesh_style_name(&reg, first, name, sizeof(name), &length), LESH_OK);
	EXPECT_EQ(std::string(name, length), "comment.todo");
	EXPECT_EQ(lesh_style_name(&reg, 9999, name, sizeof(name), &length), LESH_ERR_NOTFOUND);
	EXPECT_EQ(lesh_style_name(&reg, LESH_STYLE_NONE, name, sizeof(name), &length),
	          LESH_ERR_NOTFOUND);
}

TEST(LeshperAbiReactors, EmittedPositionsClampIntoTheSnapshot) {
	registry reg;
	ASSERT_EQ(lesh_reactor_register(&reg, "wild", LESH_EVENT_BUFFER_CHANGED,
	          [](lesh_request* request, void*) -> int32_t {
		          lesh_emit_span(request, 9000, 9001, LESH_STYLE_NONE);
		          return lesh_emit_span(request, 3, 1, LESH_STYLE_NONE);
	          }, nullptr), LESH_OK);

	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), "abcd");
	loop_harness loop(reg);
	const lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	ASSERT_EQ(batches[0].spans.size(), 2u);
	EXPECT_EQ(batches[0].spans[0].start, 4u);
	EXPECT_EQ(batches[0].spans[0].end, 4u);
	EXPECT_EQ(batches[0].spans[1].start, 1u);
	EXPECT_EQ(batches[0].spans[1].end, 3u);
}

// ---------------------------------------------------------------------------
// Overlays (#270): a decoration like any other, one on screen at a time.
// ---------------------------------------------------------------------------

namespace {

// Emits the C string it was registered with as an overlay anchored at 0.
int32_t overlay_saying(lesh_request* request, void* userdata) {
	const char* const text = static_cast<const char*>(userdata);
	return lesh_emit_overlay(request, 0, text, std::strlen(text), LESH_STYLE_NONE);
}

// The same, only while the whole buffer is `lesh`.
int32_t overlay_on_lesh(lesh_request* request, void* userdata) {
	if (token_buffer(request) != "lesh")
		return LESH_OK;
	return overlay_saying(request, userdata);
}

std::string_view shown_text(const state& s) {
	const overlay_decoration* const shown = visible_overlay(s);
	return shown == nullptr ? std::string_view{} : std::string_view{shown->text};
}

bool asks_for_repaint(const effects& produced) {
	for (const effect& one : produced) {
		if (std::holds_alternative<render_request>(one))
			return true;
	}
	return false;
}

void react_and_apply(loop_harness& loop, state& s, std::uint32_t kinds) {
	for (reactor_batch& one : loop.react(s, kinds))
		(void)apply_batch(s, one);
}

} // namespace

TEST(LeshperAbiOverlay, AnOverlayIsCopiedClampedAndStampedWithItsRequest) {
	registry reg;
	static uint32_t style = LESH_STYLE_NONE;
	ASSERT_EQ(lesh_style_intern(&reg, "overlay", &style), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "boxed", LESH_EVENT_BUFFER_CHANGED,
	          [](lesh_request* request, void*) -> int32_t {
		          std::string text = "hi\nthere";
		          const int32_t status =
			          lesh_emit_overlay(request, 9000, text.data(), text.size(), style);
		          text.assign("XXXXXXXX");  // the emit copied: this changes nothing
		          return status;
	          }, nullptr), LESH_OK);

	state s;
	apply_edit(s, position{}, position{}, "lesh");
	loop_harness loop(reg);
	const lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_EQ(batches[0].status, LESH_OK);
	EXPECT_EQ(batches[0].overlay.text, "hi\nthere");
	EXPECT_EQ(batches[0].overlay.anchor, 4u) << "the anchor clamps into the snapshot";
	EXPECT_EQ(batches[0].overlay.style_id, style);
	EXPECT_EQ(batches[0].overlay.generation, s.gen.value());
	EXPECT_EQ(batches[0].overlay.cursor, s.cursor.byte_offset());
}

TEST(LeshperAbiOverlay, OnePerRequestTheLastEmitWinsAndEmptyIsNone) {
	registry reg;
	static int32_t null_text = LESH_OK;
	static int32_t empty = LESH_ERR_INVAL;
	ASSERT_EQ(lesh_reactor_register(&reg, "twice", LESH_EVENT_BUFFER_CHANGED,
	          [](lesh_request* request, void*) -> int32_t {
		          null_text = lesh_emit_overlay(request, 0, nullptr, 3, LESH_STYLE_NONE);
		          empty = lesh_emit_overlay(request, 0, nullptr, 0, LESH_STYLE_NONE);
		          (void)lesh_emit_overlay(request, 0, "first", 5, LESH_STYLE_NONE);
		          return lesh_emit_overlay(request, 0, "second", 6, LESH_STYLE_NONE);
	          }, nullptr), LESH_OK);

	state s;
	loop_harness loop(reg);
	const lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_EQ(null_text, LESH_ERR_INVAL);
	EXPECT_EQ(empty, LESH_OK);
	EXPECT_EQ(batches[0].overlay.text, "second");
}

TEST(LeshperAbiOverlay, AStaleGenerationsOverlayNeverPaints) {
	// SUPERSESSION, the property the verb exists to have. The reactor computes
	// a box for `lesh`; the user types before it lands; the batch is dropped by
	// the one applier, so the box for a line the user has left is never shown.
	abi_fixture fixture;
	static const char box[] = "logo";
	ASSERT_EQ(lesh_reactor_register(&fixture.actions, "logo", LESH_EVENT_BUFFER_CHANGED,
	                                overlay_on_lesh, const_cast<char*>(box)), LESH_OK);
	state s;
	fixture.type_all(s, "lesh");

	lesh::tl::vector<reactor_batch> batches = fixture.loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	ASSERT_EQ(batches[0].overlay.text, "logo");

	fixture.type_all(s, "x");
	EXPECT_FALSE(apply_batch(s, batches[0]));
	EXPECT_EQ(visible_overlay(s), nullptr);

	// Back to `lesh` is a NEW generation: the old batch still never applies,
	// and the reactor's fresh answer is the one that paints.
	fixture.run(s, "delete_backward_char");
	ASSERT_EQ(s.buffer.text(), "lesh");
	batches = fixture.loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 1u);
	EXPECT_TRUE(apply_batch(s, batches[0]));
	EXPECT_EQ(shown_text(s), "logo");
}

TEST(LeshperAbiOverlay, ABoxComputedForAnotherCursorIsNotShown) {
	// The cursor half of the rule. A cursor move bumps no generation, so a batch
	// computed before it still APPLIES - and its box is still not shown, because
	// it was computed for a cursor the editor has left.
	abi_fixture fixture;
	static const char box[] = "logo";
	ASSERT_EQ(lesh_reactor_register(&fixture.actions, "logo", LESH_EVENT_BUFFER_CHANGED,
	                                overlay_on_lesh, const_cast<char*>(box)), LESH_OK);
	state s;
	fixture.type_all(s, "lesh");
	lesh::tl::vector<reactor_batch> batches = fixture.loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	fixture.run(s, "backward_char");
	EXPECT_TRUE(apply_batch(s, batches[0]));
	EXPECT_EQ(visible_overlay(s), nullptr);
}

TEST(LeshperAbiOverlay, TheReactorRegisteredLastWinsWhateverOrderTheBatchesLandIn) {
	registry reg;
	static const char first[] = "first";
	static const char second[] = "second";
	ASSERT_EQ(lesh_reactor_register(&reg, "early", LESH_EVENT_BUFFER_CHANGED, overlay_saying,
	                                const_cast<char*>(first)), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&reg, "late", LESH_EVENT_BUFFER_CHANGED, overlay_saying,
	                                const_cast<char*>(second)), LESH_OK);

	state s;
	apply_edit(s, position{}, position{}, "lesh");
	loop_harness loop(reg);
	lesh::tl::vector<reactor_batch> batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(batches.size(), 2u);
	// Landed in the OTHER order from registration - as two fibers may finish -
	// and the late registration still wins: priority, not arrival.
	for (std::size_t at = batches.size(); at-- > 0;)
		ASSERT_TRUE(apply_batch(s, batches[at]));
	EXPECT_EQ(shown_text(s), "second");
	// And in registration order, from a fresh computation (an applied batch
	// went home carrying the layer's old storage, so it cannot be applied twice).
	batches = loop.react(s, LESH_EVENT_BUFFER_CHANGED);
	for (reactor_batch& one : batches)
		ASSERT_TRUE(apply_batch(s, one));
	EXPECT_EQ(shown_text(s), "second");

	// Registration replaces, and a re-registration is a NEW registration: the
	// early reactor registered again now outranks the late one.
	ASSERT_EQ(lesh_reactor_register(&reg, "early", LESH_EVENT_BUFFER_CHANGED, overlay_saying,
	                                const_cast<char*>(first)), LESH_OK);
	react_and_apply(loop, s, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(shown_text(s), "first");
}

TEST(LeshperAbiOverlay, AWinnerThatStopsAnsweringUncoversTheNextOne) {
	// One on screen, never merged: while both hold a box only the higher one
	// shows, and when it stops emitting, the lower one's box is what is left.
	abi_fixture fixture;
	static const char low[] = "low";
	static const char high[] = "high";
	ASSERT_EQ(lesh_reactor_register(&fixture.actions, "low", LESH_EVENT_BUFFER_CHANGED,
	                                overlay_saying, const_cast<char*>(low)), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&fixture.actions, "high", LESH_EVENT_BUFFER_CHANGED,
	                                overlay_on_lesh, const_cast<char*>(high)), LESH_OK);
	state s;
	fixture.type_all(s, "lesh");
	react_and_apply(fixture.loop, s, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(shown_text(s), "high");

	fixture.type_all(s, "!");
	react_and_apply(fixture.loop, s, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(shown_text(s), "low");
}

TEST(LeshperAbiOverlay, EscapeDismissesForThisGenerationAndAsksForARepaint) {
	abi_fixture fixture;
	static const char box[] = "logo";
	ASSERT_EQ(lesh_reactor_register(&fixture.actions, "logo",
	                                LESH_EVENT_BUFFER_CHANGED | LESH_EVENT_CURSOR_MOVED,
	                                overlay_on_lesh, const_cast<char*>(box)), LESH_OK);
	state s;
	fixture.type_all(s, "lesh");
	react_and_apply(fixture.loop, s, LESH_EVENT_BUFFER_CHANGED);
	ASSERT_EQ(shown_text(s), "logo");

	// `dismiss_overlay` is what emacs binds to Escape.
	const action_result dismissed = fixture.run(s, "dismiss_overlay");
	EXPECT_EQ(dismissed.status, LESH_OK);
	EXPECT_EQ(visible_overlay(s), nullptr);
	EXPECT_TRUE(asks_for_repaint(dismissed.produced)) << "the box must leave the screen";
	EXPECT_FALSE(dismissed.buffer_changed);

	// The reactor answering a cursor move at the same generation does not
	// bring it back: dismissed means "not for this text".
	fixture.run(s, "backward_char");
	fixture.run(s, "forward_char");
	react_and_apply(fixture.loop, s, LESH_EVENT_CURSOR_MOVED);
	EXPECT_EQ(visible_overlay(s), nullptr);

	// Escape with nothing showing changes nothing and asks for nothing.
	const action_result idle = fixture.run(s, "dismiss_overlay");
	EXPECT_EQ(idle.status, LESH_OK);
	EXPECT_FALSE(asks_for_repaint(idle.produced));

	// The text changing and coming back is a new generation, and it shows.
	fixture.type_all(s, "x");
	fixture.run(s, "delete_backward_char");
	react_and_apply(fixture.loop, s, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(shown_text(s), "logo");
}

TEST(LeshperAbiOverlay, AnEmptyAnswerOnAnEmptyLayerChangesNothingOnScreen) {
	// The applier's `changed`, which is what lets the host skip the repaint
	// for the logo's answer on every line but one.
	state s;
	reactor_batch quiet;
	quiet.reactor = "quiet";
	quiet.computed_against = s.gen;
	bool changed = true;
	EXPECT_TRUE(apply_batch(s, quiet, changed));
	EXPECT_FALSE(changed);

	reactor_batch boxed;
	boxed.reactor = "quiet";
	boxed.computed_against = s.gen;
	boxed.overlay.text = "hi";
	EXPECT_TRUE(apply_batch(s, boxed, changed));
	EXPECT_TRUE(changed);

	// And the box going away is a change too.
	reactor_batch gone;
	gone.reactor = "quiet";
	gone.computed_against = s.gen;
	EXPECT_TRUE(apply_batch(s, gone, changed));
	EXPECT_TRUE(changed);
	EXPECT_EQ(s.marks.overlay(), nullptr);
}

// ===========================================================================
// `bind -x`, from the editor's side (#186)
// ===========================================================================
//
// The editor's half of a key bound to a shell function is two things: an action
// that asks the host to run one (`lesh_run_shell_function`, an effect after the
// commit), and the answer coming back (`set_buffer`, one mutation). Neither
// knows what a shell function is.

TEST(LeshperShellFunction, TheRequestLeavesAsAnEffectAfterTheActionsWrites) {
	registry reg;
	ASSERT_EQ(lesh_action_register(&reg, "edit_then_ask",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          (void)lesh_buffer_set(editor, "staged", 6);
		          return lesh_run_shell_function(editor, "atuin-search");
	          }, nullptr), LESH_OK);
	state s;
	loop_harness loop(reg);
	const action_result out = loop.invoke(s, "edit_then_ask", invocation{});
	EXPECT_EQ(out.outcome, loop_outcome::run_shell_function);
	ASSERT_EQ(count_of<run_shell_function>(out.produced), 1u);
	for (const effect& one : out.produced) {
		if (const auto* asked = std::get_if<run_shell_function>(&one)) {
			EXPECT_EQ(asked->name, "atuin-search");
			// The generation the COMMIT produced: the host answers against the
			// buffer the user can see, the staged write included.
			EXPECT_TRUE(asked->computed_against == s.gen);
		}
	}
	EXPECT_EQ(text_of(s), "staged");
}

TEST(LeshperShellFunction, ANullOrEmptyNameIsRefusedAndAsksForNothing) {
	registry reg;
	static const char* name = nullptr;
	ASSERT_EQ(lesh_action_register(&reg, "ask",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_run_shell_function(editor, name);
	          }, nullptr), LESH_OK);
	state s;
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, "ask", invocation{}).status, LESH_ERR_INVAL);
	name = "";
	const action_result empty = loop.invoke(s, "ask", invocation{});
	EXPECT_EQ(empty.status, LESH_ERR_INVAL);
	EXPECT_EQ(count_of<run_shell_function>(empty.produced), 0u);
	name = nullptr;
}

TEST(LeshperShellFunction, AnAnswerLandsAsOneMutationAndOneUndoStep) {
	state s;
	(void)type(s, "git sta");
	const generation asked = s.gen;
	const effects produced = step(s, set_buffer{asked, "git status --short", 10});
	EXPECT_EQ(text_of(s), "git status --short");
	EXPECT_EQ(cursor_of(s), 10u);
	EXPECT_EQ(count_of<render_request>(produced), 1u);
	EXPECT_EQ(count_of<worker_request>(produced), 1u);
	EXPECT_FALSE(s.gen == asked);

	// One undo takes the whole answer back, however many writes made it.
	(void)press(s, undo_key);
	EXPECT_EQ(text_of(s), "git sta");
}

TEST(LeshperShellFunction, AnAnswerForABufferThatHasMovedIsDropped) {
	state s;
	(void)type(s, "ab");
	const generation asked = s.gen;
	(void)type(s, "c");
	const effects produced = step(s, set_buffer{asked, "replaced", 0});
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_TRUE(produced.empty());
}

TEST(LeshperShellFunction, ACursorOnlyAnswerMovesTheCursorWithoutABump) {
	state s;
	(void)type(s, "hello");
	const generation asked = s.gen;
	const effects produced = step(s, set_buffer{asked, "hello", 2});
	EXPECT_EQ(cursor_of(s), 2u);
	EXPECT_TRUE(s.gen == asked);
	EXPECT_EQ(count_of<render_request>(produced), 1u);
	EXPECT_EQ(count_of<worker_request>(produced), 0u);
}

// `leshper VERB` from the function (#186 step 2): what it asked for rides on the
// answer and runs AFTER the writes land, by name through the registry.

TEST(LeshperShellFunction, AnAnswersActionsRunAfterItsWritesLand) {
	state s;
	(void)type(s, "draft");
	const generation asked = s.gen;
	// `beginning_of_line` sees the NEW text: it moves the cursor from the end
	// of `echo hi`, where the answer put it, to 0.
	const effects produced =
		step(s, set_buffer{asked, "echo hi", 7, {"beginning_of_line"}});
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_GE(count_of<render_request>(produced), 1u);
}

TEST(LeshperShellFunction, AnActionWithNoWritesRunsOnTheBufferAsItWas) {
	state s;
	(void)type(s, "hello");
	const generation asked = s.gen;
	(void)step(s, set_buffer{asked, "hello", 5, {"beginning_of_line"}});
	EXPECT_EQ(text_of(s), "hello");
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_TRUE(s.gen == asked) << "nothing was written, so nothing was bumped";
}

TEST(LeshperShellFunction, AStaleAnswerDropsItsActionsWithItsText) {
	state s;
	(void)type(s, "ab");
	const generation asked = s.gen;
	(void)type(s, "c");
	const effects produced = step(s, set_buffer{asked, "replaced", 0, {"beginning_of_line"}});
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_EQ(cursor_of(s), 3u) << "an accept meant for another line is not run";
	EXPECT_TRUE(produced.empty());
}

TEST(LeshperShellFunction, AnAcceptLineActionAcceptsTheFinalBuffer) {
	// The host's `accept_line` is registered by the session; here a stand-in
	// that does what it does when the line is complete.
	state s;
	ASSERT_EQ(lesh_action_register(&context_of(s).actions(), "accept_line",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_accept_line(editor);
	          }, nullptr), LESH_OK);
	(void)type(s, "draft");
	const generation asked = s.gen;
	const effects produced = step(s, set_buffer{asked, "echo final", 10, {"accept_line"}});
	EXPECT_EQ(text_of(s), "echo final") << "the host reads the line it accepts off the state";
	EXPECT_EQ(count_of<line_accepted>(produced), 1u);
}

TEST(LeshperShellFunction, TheCursorClampsAndNeverSplitsACluster) {
	state s;
	const generation asked = s.gen;
	// `e` + U+0301: one cluster of three bytes. Offset 1 is inside it.
	(void)step(s, set_buffer{asked, "e\xCC\x81z", 1});
	EXPECT_EQ(cursor_of(s), 0u);
	const generation now = s.gen;
	(void)step(s, set_buffer{now, "e\xCC\x81z", 99});
	EXPECT_EQ(cursor_of(s), 4u);
}

// #539: Option-Left of Terminal.app, iTerm2 and Ghostty. The kitty protocol's Alt-b and
// a word with an Esc a while before it stay what they are.
TEST(LeshperDecode, EscBIsAnArrowWhereItIsAskedFor) {
	const auto key_of = [](const event& one) { return std::get<key_event>(one); };
	const key_event alt_b = key_event::of(U'b', {.alt = true});
	const key_event alt_f = key_event::of(U'f', {.alt = true});
	const key_event alt_left = key_event::of(named_key::left, {.alt = true});
	driver d;
	d.feed("\x1b" "b");
	d.decoder.read_as_arrows(true, false);
	d.feed("\x1b" "b\x1b" "f\x1b[98;3u");
	d.feed("\x1b");
	d.wait(std::chrono::milliseconds{200});
	d.feed("b");
	ASSERT_EQ(d.events.size(), 6u);
	EXPECT_EQ(key_of(d.events[0]), alt_b);
	EXPECT_EQ(key_of(d.events[1]), alt_left);
	EXPECT_EQ(key_of(d.events[2]), alt_f);
	EXPECT_EQ(key_of(d.events[3]), alt_b);
	EXPECT_EQ(key_of(d.events[4]), key_event::of(U'\x1b'));
	EXPECT_EQ(key_of(d.events[5]), key_event::of(U'b'));
}
