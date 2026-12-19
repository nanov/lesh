// Up/Down history navigation, from the editor's side (#253).
//
// The editor's half of a walk is the position, the draft and the rule that an
// edit ends it; the entries are the host's. These tests answer `want_history`
// from a vector, newest first, and record every question, so what is asserted
// is what the EDITOR asks and what it does with the answer - the held snapshot
// and own-first order are the host's and are `UiHistoryRecall*`'s.
//
// The expectations are zsh 5.9's `up-line-or-history` and fish 4's `up-or-search`
// observed over a pty (#253's report has the transcripts): a recall lands with
// the cursor at its end, the draft comes back at the bottom of the walk with the
// cursor at its end, and a multi-line buffer moves between its lines first.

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
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::leshper;

namespace {

// A host whose history is a vector, newest first, and which remembers what it
// was asked.
class vector_host final : public host {
public:
	explicit vector_host(std::vector<std::string> newest_first) : entries(std::move(newest_first)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
		return false;
	}
	[[nodiscard]] bool carry_out(const want_history& what, history_entry& answer) override {
		asked.push_back(what);
		if (what.index == 0 || what.index > entries.size())
			return false;
		const std::string& one = entries[what.index - 1];
		answer = history_entry{what.computed_against, one.data(), one.size()};
		return true;
	}

	std::vector<std::string> entries;
	std::vector<want_history> asked;
};

constexpr char32_t ctrl_p = 0x10;
constexpr char32_t ctrl_n = 0x0E;
constexpr char32_t ctrl_r = 0x12;
constexpr char32_t undo_key = 0x1F;   // <C-_>
constexpr char32_t escape_key = 0x1B;

effects press(state& s, char32_t codepoint) { return step(s, key_event::of(codepoint)); }
effects press(state& s, named_key key) { return step(s, key_event::of(key)); }
void up(state& s) { (void)press(s, named_key::up); }
void down(state& s) { (void)press(s, named_key::down); }

void type(state& s, std::string_view text) {
	for (const char byte : text)
		(void)press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
std::size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

// A state wired to `door`, holding `text` with the cursor at its end.
state attached(vector_host& door, std::string_view text = {}) {
	state s;
	context_of(s).actions().host = &door;
	if (!text.empty()) {
		apply_edit(s, s.cursor, s.cursor, text);
		s.undo.break_coalescing();
	}
	return s;
}

state vi_attached(vector_host& door, std::string_view text, std::size_t at) {
	state s = attached(door, text);
	s.cursor = position::from_byte_offset(at);
	s.keymaps.set_mode(keymap_registry::vi_command);
	return s;
}

} // namespace

// ===========================================================================
// The walk
// ===========================================================================

TEST(LeshperHistory, UpRecallsNewestFirstAndDownComesBackToTheDraft) {
	vector_host door{{"echo c", "echo b", "echo a"}};
	state s = attached(door);
	type(s, "dra");

	up(s);
	EXPECT_EQ(text_of(s), "echo c");
	EXPECT_EQ(cursor_of(s), 6u) << "a recall lands at its end, as in zsh and fish";
	up(s);
	EXPECT_EQ(text_of(s), "echo b");
	down(s);
	EXPECT_EQ(text_of(s), "echo c");
	down(s);
	EXPECT_EQ(text_of(s), "dra") << "the line being typed comes back at the bottom";
	EXPECT_EQ(cursor_of(s), 3u);
	down(s);
	EXPECT_EQ(text_of(s), "dra") << "nothing is newer than the draft";
}

TEST(LeshperHistory, UpPastTheOldestEntryStaysOnIt) {
	vector_host door{{"echo b", "echo a"}};
	state s = attached(door);
	up(s);
	up(s);
	const generation settled = s.gen;
	up(s);
	EXPECT_EQ(text_of(s), "echo a");
	EXPECT_TRUE(s.gen == settled) << "a step past the end changes nothing";
	down(s);
	EXPECT_EQ(text_of(s), "echo b") << "and the walk is still where it was";
}

TEST(LeshperHistory, OnlyTheFirstUpOfAWalkAsksForAFreshSnapshot) {
	vector_host door{{"one", "two", "three"}};
	state s = attached(door);
	up(s);
	up(s);
	down(s);
	ASSERT_EQ(door.asked.size(), 3u);
	EXPECT_TRUE(door.asked[0].fresh);
	EXPECT_EQ(door.asked[0].index, 1u);
	EXPECT_FALSE(door.asked[1].fresh);
	EXPECT_EQ(door.asked[1].index, 2u);
	EXPECT_FALSE(door.asked[2].fresh);
	EXPECT_EQ(door.asked[2].index, 1u) << "Down re-reads an entry by index; the host does not walk";
}

TEST(LeshperHistory, WalkingBackToTheDraftKeepsTheSameWalk) {
	// The owner's stable walk: the snapshot is held until the line is edited or
	// accepted, and coming back down to the draft is neither.
	vector_host door{{"one", "two"}};
	state s = attached(door);
	up(s);
	down(s);
	up(s);
	ASSERT_EQ(door.asked.size(), 2u);
	EXPECT_TRUE(door.asked[0].fresh);
	EXPECT_FALSE(door.asked[1].fresh);
	EXPECT_EQ(text_of(s), "one");
}

TEST(LeshperHistory, AnEditEndsTheWalkAndTheEditedLineIsTheNextDraft) {
	// zsh keeps an edited entry IN the walk until accept; fish starts a new
	// search from the edited line. The owner's decision - the snapshot is held
	// "until the line is edited" - is fish's shape, and so is this.
	vector_host door{{"echo c", "echo b"}};
	state s = attached(door);
	up(s);
	type(s, "X");
	EXPECT_EQ(text_of(s), "echo cX");

	up(s);
	ASSERT_EQ(door.asked.size(), 2u);
	EXPECT_TRUE(door.asked[1].fresh) << "an edit ends the walk; the next Up is a new one";
	EXPECT_EQ(text_of(s), "echo c");
	down(s);
	EXPECT_EQ(text_of(s), "echo cX") << "the edited line is the new walk's draft";
}

TEST(LeshperHistory, ACursorMoveIsNotAnEdit) {
	vector_host door{{"echo c", "echo b"}};
	state s = attached(door);
	up(s);
	(void)press(s, named_key::left);
	up(s);
	EXPECT_EQ(text_of(s), "echo b");
	ASSERT_EQ(door.asked.size(), 2u);
	EXPECT_FALSE(door.asked[1].fresh);
}

TEST(LeshperHistory, ARecallIsOneUndoStepAndUndoEndsTheWalk) {
	vector_host door{{"echo c", "echo b"}};
	state s = attached(door);
	type(s, "dra");
	up(s);
	up(s);
	(void)press(s, undo_key);
	EXPECT_EQ(text_of(s), "echo c") << "each recall is its own undo step";
	(void)press(s, undo_key);
	EXPECT_EQ(text_of(s), "dra");
	up(s);
	EXPECT_TRUE(door.asked.back().fresh) << "an undo is an edit, so the walk ended";
}

TEST(LeshperHistory, CtrlPAndCtrlNAreTheSamePairInEmacs) {
	// zsh's emacs keymap binds ^P/^N to up-/down-line-or-history; fish binds
	// ctrl-p/ctrl-n to its up-or-search pair.
	vector_host door{{"echo c", "echo b"}};
	state s = attached(door);
	(void)press(s, ctrl_p);
	(void)press(s, ctrl_p);
	EXPECT_EQ(text_of(s), "echo b");
	(void)press(s, ctrl_n);
	EXPECT_EQ(text_of(s), "echo c");
}

TEST(LeshperHistory, WithNoHostUpDoesNothing) {
	state s;
	type(s, "abc");
	const generation before = s.gen;
	up(s);
	down(s);
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_TRUE(s.gen == before);
}

TEST(LeshperHistory, AnEmptyHistoryLeavesTheLineAlone) {
	vector_host door{{}};
	state s = attached(door);
	type(s, "abc");
	up(s);
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_EQ(cursor_of(s), 3u);
	EXPECT_FALSE(s.walk.active);
}

// ===========================================================================
// Lines first, then history (zsh's up-line-or-history)
// ===========================================================================

TEST(LeshperHistory, InAMultiLineBufferUpMovesALineBeforeItRecalls) {
	vector_host door{{"echo c"}};
	state s = attached(door, "l1\nl2");
	ASSERT_EQ(cursor_of(s), 5u);

	up(s);
	EXPECT_EQ(text_of(s), "l1\nl2");
	EXPECT_EQ(cursor_of(s), 2u) << "same column, first line - zsh's 2";
	EXPECT_TRUE(door.asked.empty()) << "a line move asks the history nothing";

	up(s);
	EXPECT_EQ(text_of(s), "echo c") << "from the first line, Up steps into history";

	down(s);
	EXPECT_EQ(text_of(s), "l1\nl2") << "and the multi-line draft comes back whole";
	EXPECT_EQ(cursor_of(s), 5u);
	down(s);
	EXPECT_EQ(text_of(s), "l1\nl2");
	EXPECT_EQ(cursor_of(s), 5u) << "Down on the last line of the draft goes nowhere";
}

TEST(LeshperHistory, DownMovesALineBeforeItStepsForward) {
	vector_host door{{"echo z", "a\nb"}};
	state s = attached(door);
	up(s);
	up(s);
	ASSERT_EQ(text_of(s), "a\nb");
	up(s);
	EXPECT_EQ(cursor_of(s), 1u) << "the recalled entry's lines first";
	down(s);
	EXPECT_EQ(text_of(s), "a\nb");
	EXPECT_EQ(cursor_of(s), 3u);
	down(s);
	EXPECT_EQ(text_of(s), "echo z");
}

TEST(LeshperHistory, ARecalledMultiLineEntryIsWalkedLineByLineBeforeTheNextEntry) {
	// zsh 5.9: Up onto `echo 1;\necho 2` lands at its end (14), the next Up moves
	// to its first line, and only the Up after that reaches the older entry.
	vector_host door{{"echo z", "echo 1;\necho 2", "echo q"}};
	state s = attached(door);
	up(s);
	up(s);
	EXPECT_EQ(text_of(s), "echo 1;\necho 2");
	EXPECT_EQ(cursor_of(s), 14u);
	up(s);
	EXPECT_EQ(text_of(s), "echo 1;\necho 2");
	EXPECT_LT(cursor_of(s), 8u) << "on the first line";
	up(s);
	EXPECT_EQ(text_of(s), "echo q");
	down(s);
	EXPECT_EQ(text_of(s), "echo 1;\necho 2");
	EXPECT_EQ(cursor_of(s), 14u) << "Down lands at the end too, as zsh's does";
	down(s);
	EXPECT_EQ(text_of(s), "echo z");
}

// ===========================================================================
// vi (#253: zsh's vicmd `k`/`j` are up-/down-line-or-history)
// ===========================================================================

TEST(LeshperViHistory, KAndJInCommandModeWalkTheHistory) {
	vector_host door{{"echo c", "echo b"}};
	state s = vi_attached(door, "dra", 2);
	(void)press(s, U'k');
	EXPECT_EQ(text_of(s), "echo c");
	EXPECT_EQ(cursor_of(s), 5u) << "on the last character: zsh's 5, command mode has no end";
	(void)press(s, U'k');
	EXPECT_EQ(text_of(s), "echo b");
	(void)press(s, U'j');
	EXPECT_EQ(text_of(s), "echo c");
	(void)press(s, U'j');
	EXPECT_EQ(text_of(s), "dra");
	EXPECT_EQ(cursor_of(s), 2u);
	(void)press(s, U'j');
	EXPECT_EQ(text_of(s), "dra") << "j from the draft goes nowhere, as in zsh";
}

TEST(LeshperViHistory, ACountWalksThatManyEntries) {
	vector_host door{{"one", "two", "three"}};
	state s = vi_attached(door, "", 0);
	type(s, "2k");
	EXPECT_EQ(text_of(s), "two");
}

TEST(LeshperViHistory, KStillMovesBetweenLinesOfAMultiLineBuffer) {
	vector_host door{{"echo c"}};
	state s = vi_attached(door, "one\ntwo", 5);
	(void)press(s, U'k');
	EXPECT_EQ(text_of(s), "one\ntwo");
	EXPECT_EQ(cursor_of(s), 1u);
	EXPECT_TRUE(door.asked.empty());
}

TEST(LeshperViHistory, DkIsStillAMotionDeleteAndNotARecall) {
	// Operator-pending keeps `vi_line_up`: `dk` deletes over the motion exactly
	// as it did before #253 (from the same column a line up to the cursor), and
	// asks the history nothing.
	vector_host door{{"echo c"}};
	state s = vi_attached(door, "one\ntwo\nthree", 5);
	type(s, "dk");
	EXPECT_EQ(text_of(s), "owo\nthree");
	EXPECT_TRUE(door.asked.empty()) << "operator-pending keeps the motion";
}

TEST(LeshperViHistory, VisualKIsAMotionAndRecallsNothing) {
	// zsh's `visual` keymap binds k/j to up-line/down-line.
	vector_host door{{"echo c"}};
	state s = vi_attached(door, "abc", 1);
	type(s, "vk");
	EXPECT_EQ(text_of(s), "abc");
	EXPECT_TRUE(door.asked.empty());
}

TEST(LeshperViHistory, CtrlRInCommandModeIsStillRedo) {
	// Ctrl-R as a history search is #251's; zsh's vicmd binds ^R to redo.
	vector_host door{{"echo c"}};
	state s = vi_attached(door, "abc", 2);
	(void)press(s, U'x');
	ASSERT_EQ(text_of(s), "ab");
	(void)press(s, U'u');
	ASSERT_EQ(text_of(s), "abc");
	(void)press(s, ctrl_r);
	EXPECT_EQ(text_of(s), "ab");
	EXPECT_TRUE(door.asked.empty());
}

TEST(LeshperViHistory, InsertModeArrowsWalkAndEscapeKeepsTheWalk) {
	vector_host door{{"echo c", "echo b"}};
	state s = attached(door);
	s.keymaps.set_mode(keymap_registry::vi_insert);
	type(s, "x");
	up(s);
	EXPECT_EQ(text_of(s), "echo c");
	(void)press(s, escape_key);
	(void)press(s, U'k');
	EXPECT_EQ(text_of(s), "echo b") << "a mode switch is not an edit";
	ASSERT_EQ(door.asked.size(), 2u);
	EXPECT_FALSE(door.asked[1].fresh);
}

// ===========================================================================
// The verb, directly
// ===========================================================================

TEST(LeshperHistoryVerb, ReportsHowFarItMovedAndNotFoundWithNoHost) {
	registry reg;
	static std::int64_t moved = 0;
	static std::int64_t by = 0;
	ASSERT_EQ(lesh_action_register(&reg, "move",
	          [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		          return lesh_history_move(editor, by, &moved);
	          }, nullptr), LESH_OK);
	loop_harness loop(reg);
	state s;

	by = 1;
	EXPECT_EQ(loop.invoke(s, "move", invocation{}).status, LESH_ERR_NOTFOUND);

	vector_host door{{"a", "b", "c"}};
	reg.host = &door;
	by = 5;
	EXPECT_EQ(loop.invoke(s, "move", invocation{}).status, LESH_OK);
	EXPECT_EQ(moved, 3) << "a count past the oldest stops at the oldest";
	EXPECT_EQ(text_of(s), "c");
	by = -2;
	EXPECT_EQ(loop.invoke(s, "move", invocation{}).status, LESH_OK);
	EXPECT_EQ(moved, -2);
	EXPECT_EQ(text_of(s), "a");
	by = -9;
	EXPECT_EQ(loop.invoke(s, "move", invocation{}).status, LESH_OK);
	EXPECT_EQ(moved, -1);
	EXPECT_EQ(text_of(s), "");
	moved = 0;
	by = 0;
}

// ===========================================================================
// up_line / down_line (#256): the line half alone, zsh's up-line / down-line
// ===========================================================================

namespace {

void bind_emacs(state& s, std::string_view notation, std::string_view action) {
	std::string encoded;
	ASSERT_TRUE(parse_key_notation(notation, encoded)) << notation;
	context_of(s).keymaps().find(keymap_registry::emacs)->bind(encoded, action);
}

// Where one `name` leaves the cursor of `text` started at byte `at`, run
// through the loop's own invoke so the action is the registered one.
std::size_t after(std::string_view name, std::string_view text, std::size_t at,
                  vector_host& door) {
	state s = attached(door, text);
	s.cursor = position::from_byte_offset(at);
	registry& reg = context_of(s).actions();
	loop_harness loop(reg);
	EXPECT_EQ(loop.invoke(s, name, invocation{}).status, LESH_OK) << name;
	EXPECT_EQ(text_of(s), text) << name << " edited the line";
	return cursor_of(s);
}

} // namespace

TEST(LeshperLineMotion, UpLineMovesBetweenLinesAndNeverRecalls) {
	vector_host door{{"echo c"}};
	state s = attached(door, "l1\nl2");
	bind_emacs(s, "<Up>", "up_line");
	bind_emacs(s, "<Down>", "down_line");

	up(s);
	EXPECT_EQ(cursor_of(s), 2u) << "same column, first line - up_line_or_history's 2";
	up(s);
	EXPECT_EQ(text_of(s), "l1\nl2") << "the first line is the end of the road";
	EXPECT_EQ(cursor_of(s), 2u) << "and the cursor stays where it was";
	down(s);
	EXPECT_EQ(cursor_of(s), 5u);
	down(s);
	EXPECT_EQ(text_of(s), "l1\nl2");
	EXPECT_EQ(cursor_of(s), 5u);
	EXPECT_TRUE(door.asked.empty()) << "neither ever asks the history";
	EXPECT_FALSE(s.walk.active);
}

TEST(LeshperLineMotion, OnASingleLineBothDoNothing) {
	vector_host door{{"echo c"}};
	EXPECT_EQ(after("up_line", "echo hi", 4, door), 4u);
	EXPECT_EQ(after("down_line", "echo hi", 4, door), 4u);
	EXPECT_TRUE(door.asked.empty());
}

TEST(LeshperLineMotion, TheColumnRuleIsUpLineOrHistorysLineHalf) {
	// Every start position of a three-line buffer whose middle line is short:
	// wherever the *_or_history action moves between lines, the line-only one
	// lands on the same byte.
	const std::string_view text = "abcdef\nxy\nlonger line";
	vector_host door{{}};
	for (std::size_t at = 0; at <= text.size(); ++at) {
		const std::size_t line_start = text.substr(0, at).rfind('\n');
		const bool first_line = line_start == std::string_view::npos;
		const bool last_line = text.find('\n', at) == std::string_view::npos;
		if (!first_line)
			EXPECT_EQ(after("up_line", text, at, door),
			          after("up_line_or_history", text, at, door)) << "from " << at;
		if (!last_line)
			EXPECT_EQ(after("down_line", text, at, door),
			          after("down_line_or_history", text, at, door)) << "from " << at;
	}
	EXPECT_EQ(after("up_line", text, 15, door), 9u) << "column 5 clamps to the end of `xy`";
}

TEST(LeshperLineMotion, ACountMovesThatManyLinesAndStopsAtTheEdge) {
	vector_host door{{"echo c"}};
	state s = attached(door, "a\nb\nc\nd");
	registry& reg = context_of(s).actions();
	loop_harness loop(reg);
	invocation three;
	three.numeric_argument = 3;
	three.has_numeric_argument = true;
	EXPECT_EQ(loop.invoke(s, "up_line", three).status, LESH_OK);
	EXPECT_EQ(cursor_of(s), 1u);
	invocation nine = three;
	nine.numeric_argument = 9;
	EXPECT_EQ(loop.invoke(s, "down_line", nine).status, LESH_OK);
	EXPECT_EQ(cursor_of(s), 7u);
	EXPECT_TRUE(door.asked.empty());
}

TEST(LeshperLineMotion, NeitherIsBoundByDefault) {
	state s;
	const keymap_registry& maps = context_of(s).keymaps();
	std::vector<std::string> names;
	maps.names(names);
	for (const std::string& name : names)
		for (const keymap::entry& one : maps.find(name)->entries())
			EXPECT_TRUE(one.action != "up_line" && one.action != "down_line")
				<< name << " binds " << render_key_notation(one.keys) << " to " << one.action;
}
