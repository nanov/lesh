#include "leshper/pager.h"

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "substrate/grapheme.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The pager (#138, F-28 to F-30, spec §6.9), in its own file.
//
// Wave 3's rule, kept: one test file per lane.
//
// TWO ENTRANCES AND NO THIRD. The picture is asserted as a CELL GRID (N-3) by
// calling `render_pager`, which is the surface A-6 says the pager owns. Every
// BEHAVIOUR is driven through `step()` with real key events or through an action
// dispatched by NAME - never by poking `pager_state`, because the whole claim of
// this ticket is that the pager needs no special dispatch and a test that
// reached past dispatch would not be testing that.
//
// The candidates are FED, always. Generation is #139's, and a test that walked a
// real `$PATH` would pass differently on every machine.

using namespace lesh::leshper;

namespace {

// --- Driving keys -----------------------------------------------------------

effects press(state& s, char32_t codepoint, key_modifiers modifiers = {}) {
	return step(s, key_event::of(codepoint, modifiers));
}
effects press(state& s, named_key key, key_modifiers modifiers = {}) {
	return step(s, key_event::of(key, modifiers));
}
void type(state& s, std::string_view text) {
	for (const char byte : text)
		press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
std::size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

constexpr char32_t tab_key = U'\t';
constexpr char32_t escape_key = 0x1B;
constexpr char32_t enter_key = U'\r';
constexpr char32_t delete_key = 0x7F;

// --- Feeding candidates, exactly as #139 will --------------------------------
//
// The seam, spelled out: open a span, add candidates, commit. Nothing else in
// leshper knows how to fill a pager, and this action - registered through
// `lesh_action_register` like any other - is what a completer is.
struct feed {
	std::vector<std::pair<std::string, std::uint32_t>> candidates;
	std::size_t from = 0;
	std::size_t to = 0;
	std::uint32_t outcome = LESH_PAGER_NOTHING;
	std::int32_t last_add = LESH_OK;
};

int32_t feed_action(lesh_editor* editor, const lesh_invocation*, void* self) {
	feed& me = *static_cast<feed*>(self);
	const int32_t opened = lesh_pager_open(editor, me.from, me.to);
	if (opened != LESH_OK)
		return opened;
	for (const auto& one : me.candidates)
		me.last_add = lesh_pager_add(editor, one.first.data(), one.first.size(), one.second);
	return lesh_pager_commit(editor, &me.outcome);
}

// Registers the feeder and runs it, answering what commit decided. The state's
// OWN context, so the pager keymap that commit pushes is the one a subsequent
// keypress dispatches through.
std::uint32_t fill(state& s, feed& what) {
	registry& reg = context_of(s).actions();
	EXPECT_EQ(lesh_action_register(&reg, "test_fill_pager", &feed_action, &what), LESH_OK);
	context_of(s).loop().invoke(s, "test_fill_pager", invocation{});
	return what.outcome;
}

// A pager over a set of plain words, opened on `[from, to)` of an empty-ish
// buffer. The common shape of most tests below.
feed words(std::vector<std::string> names, std::uint32_t kind = LESH_PAGER_WORD) {
	feed what;
	for (std::string& one : names)
		what.candidates.emplace_back(std::move(one), kind);
	return what;
}

state sized_state(std::uint16_t columns = 40, std::uint16_t rows = 10) {
	state s;
	step(s, resize_event{columns, rows});
	return s;
}

// --- Reading the picture ----------------------------------------------------

std::string glyphs_of(const cluster_pool& pool, const surface& painted, std::uint16_t row) {
	std::string out;
	for (std::uint16_t column = 0; column < painted.columns(); ++column) {
		const cell& one = painted.at(row, column);
		if (!one.glyph.is_continuation())
			out.append(pool.cluster_of(one.glyph));
	}
	return out;
}

// An expected row: `head`, then blanks out to the picture's width. Computed
// rather than written out, so an expectation is never a run of spaces nobody
// can count by eye - the same helper the layout suite uses, for the same reason.
std::string padded(std::string_view head, const surface& painted) {
	std::string out{head};
	for (int filled = lesh::grapheme::string_width(head); filled < painted.columns(); ++filled)
		out.push_back(' ');
	return out;
}

std::vector<std::string> rows_of(const cluster_pool& pool, const surface& painted) {
	std::vector<std::string> out;
	for (std::uint16_t row = 0; row < painted.rows(); ++row)
		out.push_back(glyphs_of(pool, painted, row));
	return out;
}

// The pager's own surface for a state, at the state's own size (A-6).
surface picture(cluster_pool& pool, const state& s) {
	const pager_grid grid =
		measure_pager(s.pager, s.columns, pager_row_budget(s.rows));
	return render_pager(pool, s.pager, grid);
}

pager_grid grid_of(const state& s) {
	return measure_pager(s.pager, s.columns, pager_row_budget(s.rows));
}

std::string selected_text(const state& s) {
	const pager_candidate* one = pager_selected(s.pager);
	return one == nullptr ? std::string{"<none>"} : std::string{one->text};
}

} // namespace

// ---------------------------------------------------------------------------
// F-30: the decision that happens before a pager opens.
// ---------------------------------------------------------------------------

TEST(LeshperPagerCommonPrefix, AUniqueCandidateInsertsItselfAndNothingOpens) {
	state s = sized_state();
	feed what = words({"grep"});
	EXPECT_EQ(fill(s, what), LESH_PAGER_INSERTED);
	// The whole candidate plus its kind's trailer: a word is followed by a
	// space, because what comes next is an argument.
	EXPECT_EQ(text_of(s), "grep ");
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST(LeshperPagerCommonPrefix, AnUnambiguousPrefixInsertsWithoutOpeningThePager) {
	state s = sized_state();
	type(s, "gi");
	feed what = words({"github", "gitlab", "gitea"});
	what.from = 0;
	what.to = 2;
	EXPECT_EQ(fill(s, what), LESH_PAGER_INSERTED);
	// `git` is what they agree on, and it is more than `gi` - so it goes in and
	// no list appears. No trailer: the candidates disagree about what follows.
	EXPECT_EQ(text_of(s), "git");
	EXPECT_FALSE(s.pager.open);
}

TEST(LeshperPagerCommonPrefix, AnAmbiguousSetWithNothingLeftToInsertOpens) {
	state s = sized_state();
	type(s, "git");
	feed what = words({"github", "gitlab"});
	what.from = 0;
	what.to = 3;
	EXPECT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_EQ(text_of(s), "git") << "opening must not edit the line";
	EXPECT_TRUE(s.pager.open);
	// The second Tab lists, which is the same rule twice: by now the prefix IS
	// the agreement.
	EXPECT_EQ(s.keymaps.layers.back(), "pager");
}

TEST(LeshperPagerCommonPrefix, NoCandidatesOpensNothingAndChangesNothing) {
	state s = sized_state();
	type(s, "zzz");
	const generation before = s.gen;
	feed what = words({});
	what.to = 3;
	EXPECT_EQ(fill(s, what), LESH_PAGER_NOTHING);
	EXPECT_EQ(text_of(s), "zzz");
	EXPECT_TRUE(s.gen == before);
	EXPECT_FALSE(s.pager.open);
}

TEST(LeshperPagerCommonPrefix, APrefixThatDoesNotExtendWhatIsTypedOpensInstead) {
	// A history search's candidates are whole lines and share a prefix that has
	// nothing to do with the query. Inserting it would replace the line with a
	// stranger's beginning, so the rule is "extends", not "is longer".
	state s = sized_state();
	type(s, "log");
	feed what = words({"git log --oneline", "git log -p"}, LESH_PAGER_PLAIN);
	what.from = 0;
	what.to = 3;
	EXPECT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_EQ(text_of(s), "log");
}

TEST(LeshperPagerCommonPrefix, TheAgreementStopsOnAClusterBoundary) {
	// Two names agreeing on the first two bytes of a three-byte character agree
	// on nothing anybody can insert (F-3).
	state s = sized_state();
	feed what = words({"\xE2\x82\xAC" "a", "\xE2\x82\xAC" "b"});  // €a and €b
	EXPECT_EQ(fill(s, what), LESH_PAGER_INSERTED);
	EXPECT_EQ(text_of(s), "\xE2\x82\xAC") << "the euro sign, whole or not at all";
}

TEST(LeshperPagerCommonPrefix, TheCommonPrefixIsTakenOverTheWholeList) {
	// One list and no second one (#230): the agreement is over exactly what
	// the client offered, which is exactly what is on screen.
	pager_state pager;
	pager.candidates = {{"alpha", pager_kind::word},
	                    {"alps", pager_kind::word}};
	EXPECT_EQ(pager_common_prefix(pager), "alp");
}

TEST(LeshperPagerGrid, AScreenWideEntryOnTheWidestScreenStillMakesAColumn) {
	// #268: at 65534 columns and up a screen-wide entry plus its two-cell gutter
	// wrapped the uint16 column width to 0 (a division by zero) or 1 (thousands
	// of columns). The entry is clamped so the column still holds it.
	const std::string wide(70000, 'x');
	pager_state pager;
	pager.candidates = {{lesh::tl::small_string{wide}, pager_kind::word},
	                    {"b", pager_kind::word}};
	for (const std::uint16_t columns : {std::uint16_t{65533}, std::uint16_t{65534},
	                                    std::uint16_t{65535}}) {
		const pager_grid grid = measure_pager(pager, columns, 10);
		EXPECT_GE(grid.column_width, grid.entry_width) << columns;
		EXPECT_GT(grid.column_width, 2u) << columns;
		EXPECT_EQ(grid.columns, 1u) << columns;
		EXPECT_EQ(grid.rows, 2u) << columns;
	}
}

// ---------------------------------------------------------------------------
// The keymap: #117's opaque-with-a-default, which is the whole of dispatch.
// ---------------------------------------------------------------------------

TEST(LeshperPagerKeymap, ThePagerMapIsOpaqueAndRoutesUnboundPrintablesToTheBuffer) {
	state s;
	const keymap* map = context_of(s).keymaps().find(keymap_registry::pager);
	ASSERT_NE(map, nullptr);
	// Opaque STAYS after #230: the floor would type the character but nothing
	// would re-run the completer, and every other unbound key must still stop
	// here rather than fall through to the maps below.
	EXPECT_TRUE(map->opaque) << "an open pager must take the self_insert floor with it";
	EXPECT_EQ(map->default_action, "pager_self_insert");
}

TEST(LeshperPagerKeymap, ThePagerDeclaresNoIndicator) {
	// F-40's indicator reads the topmost keymap declaring one. A pager is
	// something you can see; claiming the indicator would blank VISUAL while a
	// pager was open over visual mode.
	state s;
	const keymap* map = context_of(s).keymaps().find(keymap_registry::pager);
	ASSERT_NE(map, nullptr);
	EXPECT_TRUE(map->indicator.empty());

	s.keymaps.set_mode(keymap_registry::vi_command);
	s.keymaps.push(keymap_registry::vi_visual);
	s.keymaps.push(keymap_registry::pager);
	EXPECT_EQ(indicator_of(context_of(s).keymaps(), s.keymaps), "VISUAL");
}

TEST(LeshperPagerKeymap, OpeningPushesTheLayerAndClosingPopsIt) {
	state s = sized_state();
	feed what = words({"alpha", "beta"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	ASSERT_EQ(s.keymaps.layers.size(), 2u);
	EXPECT_EQ(s.keymaps.layers.back(), "pager");

	press(s, escape_key);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_FALSE(s.pager.open);
	EXPECT_TRUE(s.pager.candidates.empty());
}

TEST(LeshperPagerKeymap, ThePagerActionsAreAllRegistered) {
	state s;
	registry& reg = context_of(s).actions();
	for (const char* name : {"pager_next", "pager_previous", "pager_next_row",
	                         "pager_previous_row", "pager_accept", "pager_close", "pager_confirm",
	                         "pager_self_insert", "pager_backspace",
	                         "pager_show_completions", "pager_show_history_matches",
	                         "pager_show_suggestions"}) {
		int32_t exists = 0;
		EXPECT_EQ(lesh_action_exists(&reg, name, &exists), LESH_OK) << name;
		EXPECT_EQ(exists, 1) << name;
	}
}

// ---------------------------------------------------------------------------
// Cycling.
// ---------------------------------------------------------------------------

TEST(LeshperPagerSelection, TabCyclesForwardAndWrapsAtTheEnd) {
	state s = sized_state();
	feed what = words({"alpha", "beta", "gamma"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_EQ(selected_text(s), "alpha");
	press(s, tab_key);
	EXPECT_EQ(selected_text(s), "beta");
	press(s, tab_key);
	EXPECT_EQ(selected_text(s), "gamma");
	press(s, tab_key);
	EXPECT_EQ(selected_text(s), "alpha") << "Tab is a cycle, not a walk that stops";
}

TEST(LeshperPagerSelection, LeftWrapsBackwardsFromTheFirst) {
	state s = sized_state();
	feed what = words({"alpha", "beta", "gamma"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, named_key::left);
	EXPECT_EQ(selected_text(s), "gamma");
}

TEST(LeshperPagerSelection, DownMovesByAWholeGridRow) {
	// Six short candidates in a 40-column terminal fit on one row; narrow it and
	// Down becomes a real step. The row width is the GRID's, which is why the
	// axis is a question for the editor rather than arithmetic in a binding.
	state s = sized_state(20, 10);
	feed what = words({"aa", "bb", "cc", "dd", "ee", "ff"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const pager_grid grid = grid_of(s);
	ASSERT_EQ(grid.columns, 5) << "four columns of `xx` plus gutters in twenty";
	EXPECT_EQ(selected_text(s), "aa");
	press(s, named_key::down);
	EXPECT_EQ(selected_text(s), "ff") << "one row down from index 0 is index 5";
}

namespace {

struct extreme_move {
	std::int64_t by = 0;
	std::uint32_t axis = LESH_PAGER_BY_CANDIDATE;
	std::int32_t status = LESH_OK;
};

int32_t extreme_move_action(lesh_editor* editor, const lesh_invocation*, void* self) {
	extreme_move& me = *static_cast<extreme_move*>(self);
	me.status = lesh_pager_move(editor, me.by, me.axis);
	return me.status;
}

} // namespace

TEST(LeshperPagerSelection, AnExtremeCountWrapsWithoutOverflowing) {
	// The count is an extension's int64 and nothing bounds it. The wrap is a
	// modulus, so the answer exists for every value - it must be reached without
	// the sum, or the row step's product, overflowing on the way there.
	state s = sized_state(20, 10);
	feed what = words({"aa", "bb", "cc", "dd", "ee", "ff"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	ASSERT_EQ(grid_of(s).columns, 5);
	press(s, tab_key);
	ASSERT_EQ(selected_text(s), "bb");

	registry& reg = context_of(s).actions();
	extreme_move move;
	ASSERT_EQ(lesh_action_register(&reg, "test_extreme_move", &extreme_move_action, &move),
	          LESH_OK);

	// INT64_MAX % 6 == 1: one step on from `bb`.
	move.by = INT64_MAX;
	context_of(s).loop().invoke(s, "test_extreme_move", invocation{});
	EXPECT_EQ(move.status, LESH_OK);
	EXPECT_EQ(selected_text(s), "cc");

	// INT64_MIN % 6 == -2: two steps back from `cc`.
	move.by = INT64_MIN;
	context_of(s).loop().invoke(s, "test_extreme_move", invocation{});
	EXPECT_EQ(selected_text(s), "aa");

	// By row, five candidates a step: (INT64_MAX % 6) * 5 == 5.
	move.by = INT64_MAX;
	move.axis = LESH_PAGER_BY_ROW;
	context_of(s).loop().invoke(s, "test_extreme_move", invocation{});
	EXPECT_EQ(selected_text(s), "ff");
}

TEST(LeshperPagerSelection, MovingWithNoPagerIsHarmless) {
	// A user who bound `pager_next` outside the pager gets nothing, not a beep
	// and not an error.
	state s = sized_state();
	const action_result ran =
		context_of(s).loop().invoke(s, "pager_next", invocation{});
	EXPECT_EQ(ran.status, LESH_OK);
}

// ---------------------------------------------------------------------------
// #230: typing over an open pager edits the BUFFER. The F-29 filter these
// cases used to pin is retired; what is pinned instead is the shape the
// editor alone can promise - the keystroke reaches the buffer through the
// ordinary `self_insert`, and with NO COMPLETER wired (this fixture's
// registry has no host) the re-run has nothing to vouch for the list, so the
// menu closes - zsh's answer, and the honest one when the span under the
// pager just changed. The with-a-completer narrowing lives in
// ui_completion_tests.cpp and on the pty, where a completer exists.
// ---------------------------------------------------------------------------

TEST(LeshperPagerTyping, APrintableEditsTheBufferAndTheCompleterlessMenuCloses) {
	state s = sized_state();
	type(s, "ls ");
	const generation before = s.gen;
	feed what = words({"alpha", "beta"});
	what.from = 3;
	what.to = 3;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, U'a');
	EXPECT_EQ(text_of(s), "ls a") << "what you type is in your buffer";
	EXPECT_EQ(cursor_of(s), 4u);
	EXPECT_FALSE(s.gen == before) << "a buffer edit is a generation";
	EXPECT_FALSE(s.pager.open) << "no completer can re-vouch for the list";
	EXPECT_EQ(s.keymaps.layers.size(), 1u) << "the pager's keymap went with it";
	// And the next key means what the line says: another ordinary insert.
	press(s, U'l');
	EXPECT_EQ(text_of(s), "ls al");
}

TEST(LeshperPagerTyping, BackspaceEditsTheBufferAndTheCompleterlessMenuCloses) {
	state s = sized_state();
	type(s, "ls x");
	feed what = words({"alpha", "beta"});
	what.from = 4;
	what.to = 4;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, delete_key);
	EXPECT_EQ(text_of(s), "ls ") << "an ordinary backspace, not a filter drop";
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST(LeshperPagerTyping, ATypedCharacterCoalescesWithTheTypingThatFollows) {
	// The insert goes through `self_insert` BY NAME, so F-4's coalescing sees
	// an ordinary keystroke: the character typed over the menu and the ones
	// typed after it are one run and one undo entry. (The run BEFORE the menu
	// is its own entry - opening the pager is an action, and every non-typing
	// action breaks coalescing on both sides.)
	state s = sized_state();
	type(s, "ls ");
	feed what = words({"alpha", "beta"});
	what.from = 3;
	what.to = 3;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, U'a');   // over the menu; the completerless re-run closes it
	press(s, U'l');   // plain typing now, and it must join the same run
	ASSERT_EQ(text_of(s), "ls al");
	EXPECT_TRUE(s.undo_one());
	EXPECT_EQ(text_of(s), "ls ") << "one typing run, one undo entry";
}

// ---------------------------------------------------------------------------
// #492: a key the list does not bind ends it and does what it does without one.
// ---------------------------------------------------------------------------

namespace {

// `cat al` with a list open on its last word.
state over_a_list(feed& what, std::string_view line = "cat al") {
	state s = sized_state();
	type(s, line);
	what = words({"album", "alpha"});
	what.from = line.rfind(' ') + 1;
	what.to = line.size();
	EXPECT_EQ(fill(s, what), LESH_PAGER_OPENED);
	return s;
}

void bind_key(state& s, std::string_view map, std::string_view notation, std::string_view action) {
	std::string encoded;
	ASSERT_TRUE(parse_key_notation(notation, encoded));
	context_of(s).keymaps().find(map)->bind(encoded, action);
}

bool repaints(const effects& out) {
	for (const effect& one : out)
		if (std::holds_alternative<render_request>(one))
			return true;
	return false;
}

} // namespace

TEST(LeshperPagerLeaving, AnEditingKeyClosesTheListAndEdits) {
	struct row {
		std::string_view key;
		std::string_view text;
		std::size_t cursor;
	};
	for (const row& one : std::initializer_list<row>{{"<C-u>", "", 0},
	                                                 {"<C-w>", "cat ", 4},
	                                                 {"<A-BS>", "cat ", 4},
	                                                 {"<C-a>", "cat al", 0},
	                                                 {"<Home>", "cat al", 0},
	                                                 {"<C-b>", "cat al", 5},
	                                                 {"<A-b>", "cat al", 4},
	                                                 {"<C-k>", "cat al", 6},
	                                                 {"<C-e>", "cat al", 6},
	                                                 {"<Del>", "cat al", 6},
	                                                 {"<F5>", "cat al", 6},
	                                                 {"<A-x>", "cat al", 6}}) {
		feed what;
		state s = over_a_list(what);
		std::string encoded;
		ASSERT_TRUE(parse_key_notation(one.key, encoded)) << one.key;
		std::size_t at = 0;
		key_event key;
		ASSERT_TRUE(decode_key(encoded, at, key));
		EXPECT_TRUE(repaints(step(s, key))) << one.key;
		EXPECT_EQ(text_of(s), one.text) << one.key;
		EXPECT_EQ(cursor_of(s), one.cursor) << one.key;
		EXPECT_FALSE(s.pager.open) << one.key;
		EXPECT_TRUE(s.pager.candidates.empty()) << one.key;
		EXPECT_EQ(s.keymaps.layers.size(), 1u) << one.key;
	}
}

TEST(LeshperPagerLeaving, CtrlEGoesToTheEndOfTheLineInEmacsAndViInsert) {
	for (const std::string_view map : {"emacs", "vi_insert"}) {
		feed what;
		state s = over_a_list(what, "cat al zz");
		s.keymaps.layers.front().assign(map);
		s.cursor = position::from_byte_offset(6);
		press(s, U'\x05');
		EXPECT_FALSE(s.pager.open) << map;
		EXPECT_EQ(text_of(s), "cat al zz") << map;
		EXPECT_EQ(cursor_of(s), 9u) << map;
		EXPECT_EQ(s.keymaps.mode(), map);
	}
	feed what;
	state s = over_a_list(what);
	bind_key(s, "emacs", "<C-e>", "beginning_of_line");
	press(s, U'\x05');
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(cursor_of(s), 0u) << "the user's own binding runs";
}

TEST(LeshperPagerLeaving, TheSuggestionIsTakenOnlyWhenTheListDidNotHideIt) {
	for (const bool hidden : {false, true}) {
		for (const std::string_view key : {"<C-e>", "<End>"}) {
			feed what;
			state s = over_a_list(what);
			lesh::tl::vector<proposal> offer;
			offer.push_back(proposal{LESH_PROPOSAL_AUTOSUGGESTION, lesh::tl::small_string{"cat album.txt"}});
			s.proposals.apply("test", offer);
			s.suggestion_hidden = hidden;   // the loop's word after a frame
			std::string encoded;
			ASSERT_TRUE(parse_key_notation(key, encoded));
			std::size_t at = 0;
			key_event pressed;
			ASSERT_TRUE(decode_key(encoded, at, pressed));
			step(s, pressed);
			EXPECT_EQ(text_of(s), hidden ? "cat al" : "cat album.txt") << key;
			EXPECT_EQ(cursor_of(s), text_of(s).size()) << key;
		}
	}
}

TEST(LeshperPagerLeaving, OneUndoBringsBackTheLineAsItWasBeforeTheKey) {
	feed what;
	state s = over_a_list(what);
	press(s, U'\x17');
	EXPECT_EQ(text_of(s), "cat ");
	EXPECT_TRUE(s.undo_one());
	EXPECT_EQ(text_of(s), "cat al");
	EXPECT_EQ(cursor_of(s), 6u);
}

TEST(LeshperPagerLeaving, TheKeysBehindItInTheSameReadAreTheLines) {
	feed what;
	state s = over_a_list(what);
	type(s, "\x15ls");
	EXPECT_EQ(text_of(s), "ls");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST(LeshperPagerLeaving, ASequenceOfTheUsersRunsWhole) {
	feed what;
	state s = over_a_list(what);
	bind_key(s, "emacs", "<C-x><C-e>", "beginning_of_line");
	press(s, U'\x18');
	EXPECT_TRUE(s.pager.open) << "it may still be a key of the list's";
	press(s, U'\x05');
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST(LeshperPagerLeaving, AnUnfinishedSequenceClosesTheListAndDoesNothing) {
	feed what;
	state s = over_a_list(what);
	bind_key(s, "emacs", "<C-x><C-e>", "beginning_of_line");
	press(s, U'\x18');
	press(s, U'q');
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(text_of(s), "cat al");
	EXPECT_EQ(cursor_of(s), 6u);
}

TEST(LeshperPagerLeaving, AKeyHeldForALongerOneRunsWhenTheTimeIsUp) {
	feed what;
	state s = over_a_list(what);
	bind_key(s, "emacs", "<C-a>x", "end_of_line");
	const auto now = std::chrono::steady_clock::time_point{};
	step(s, key_event::of(U'\x01'), now);
	ASSERT_TRUE(keymap_deadline(s).has_value());
	(void)keymap_expire(s, *keymap_deadline(s));
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST(LeshperPagerLeaving, EscapeOnlyClosesAndWaitsForNothing) {
	// `<Esc><Esc>` bound below, as the sudo plugin does.
	for (const std::string_view map : {"emacs", "vi_insert"}) {
		feed what;
		state s = over_a_list(what);
		s.keymaps.layers.front().assign(map);
		bind_key(s, map, "<Esc><Esc>", "beginning_of_line");
		press(s, escape_key);
		EXPECT_FALSE(s.pager.open) << map;
		EXPECT_FALSE(s.keymaps.holding()) << map;
		EXPECT_EQ(text_of(s), "cat al");
		EXPECT_EQ(s.keymaps.mode(), map) << "Escape is the list's, not vi's";
	}
}

TEST(LeshperPagerLeaving, APrintableTheUserBoundRunsWhatItIsBoundTo) {
	feed what;
	state s = over_a_list(what);
	bind_key(s, "emacs", "+", "beginning_of_line");
	bind_key(s, "emacs", "-", "self_insert");
	press(s, U'-');
	EXPECT_EQ(text_of(s), "cat al-") << "bound to typing is typing";
	EXPECT_TRUE(s.keymaps.layers.size() == 1u);
	s = over_a_list(what);
	bind_key(s, "emacs", "+", "beginning_of_line");
	press(s, U'+');
	EXPECT_EQ(text_of(s), "cat al");
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_FALSE(s.pager.open);
}

TEST(LeshperPagerLeaving, AUsersKeyInTheListsOwnMapStaysTheLists) {
	feed what;
	state s = over_a_list(what);
	bind_key(s, "pager", "<C-n>", "pager_next");
	bind_key(s, "pager", "<C-x>n", "pager_next");
	press(s, U'\x0e');
	EXPECT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.selected, 1u);
	press(s, U'\x18');
	press(s, U'n');
	EXPECT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.selected, 0u);
}

TEST(LeshperPagerLeaving, AChordOfTheKittyProtocolIsItsLegacyKeyFirst) {
	key_modifiers ctrl;
	ctrl.ctrl = true;
	feed what;
	state s = over_a_list(what);
	press(s, U'\t', ctrl);   // Ctrl-I, which is Tab
	EXPECT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.selected, 1u);
	key_modifiers both = ctrl;
	both.shift = true;
	press(s, U'\x15', both);   // Ctrl-Shift-U, which is Ctrl-U
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(text_of(s), "");
}

TEST(LeshperPagerLeaving, APasteClosesTheListAndGoesIn) {
	feed what;
	state s = over_a_list(what);
	(void)step(s, paste_event{"x y"});
	EXPECT_FALSE(s.pager.open) << "Enter would replace a span that is not there any more";
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_EQ(text_of(s), "cat alx y");
}

TEST(LeshperPagerLeaving, AMarkedRowDoesNotGoIn) {
	feed what;
	state s = over_a_list(what);
	press(s, tab_key);
	press(s, U'\x01');
	EXPECT_EQ(text_of(s), "cat al");
}

TEST(LeshperPagerLeaving, ACtrlLetterNobodyBoundWritesNoControlByte) {
	feed what;
	state s = over_a_list(what);
	press(s, U'\x11');
	EXPECT_EQ(text_of(s), "cat al");
	EXPECT_FALSE(s.pager.open);
}

TEST(LeshperPagerLeaving, AnArrowThatClosesAListMenuIsTypedAgain) {
	feed what;
	state s = over_a_list(what);
	s.pager.menu = complete_menu::list;
	s.pager.unselected = true;
	press(s, named_key::left);
	EXPECT_FALSE(s.pager.open);
	// The host puts it in front of what is typed next.
	std::string again;
	for (const effect& one : context_of(s).actions().pending)
		if (const auto* keys = std::get_if<type_again>(&one))
			again.append(std::string_view{keys->keys});
	std::string left;
	ASSERT_TRUE(parse_key_notation("<Left>", left));
	EXPECT_EQ(again, left);
}

// ---------------------------------------------------------------------------
// A-12: accepting.
// ---------------------------------------------------------------------------

TEST(LeshperPagerAccept, EnterReplacesTheSpanTheClientOpenedOn) {
	state s = sized_state();
	type(s, "cat REA");
	feed what = words({"README", "REALLY"});
	what.from = 4;
	what.to = 7;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, enter_key);
	EXPECT_EQ(text_of(s), "cat README ");
	EXPECT_EQ(cursor_of(s), 11u);
	EXPECT_FALSE(s.pager.open);
}

TEST(LeshperPagerAccept, ADirectoryTakesASlashAndAWordTakesASpace) {
	state s = sized_state();
	feed dirs;
	dirs.candidates = {{"src", LESH_PAGER_DIRECTORY}, {"tmp", LESH_PAGER_DIRECTORY}};
	ASSERT_EQ(fill(s, dirs), LESH_PAGER_OPENED);
	press(s, enter_key);
	EXPECT_EQ(text_of(s), "src/");

	state other = sized_state();
	feed files;
	files.candidates = {{"main.c", LESH_PAGER_WORD}, {"other.c", LESH_PAGER_WORD}};
	ASSERT_EQ(fill(other, files), LESH_PAGER_OPENED);
	press(other, enter_key);
	EXPECT_EQ(text_of(other), "main.c ");

	// And an ordinary FILE takes the same space as a word: #229 split the kind
	// for COLOUR, and this is the pin that the trailer did not move with it.
	state third = sized_state();
	feed plain_files;
	plain_files.candidates = {{"main.c", LESH_PAGER_FILE}, {"other.c", LESH_PAGER_FILE}};
	ASSERT_EQ(fill(third, plain_files), LESH_PAGER_OPENED);
	press(third, enter_key);
	EXPECT_EQ(text_of(third), "main.c ");
}

TEST(LeshperPagerAccept, APlainCandidateInsertsBareBecauseAHistoryLineIsWhole) {
	state s = sized_state();
	type(s, "git");
	feed what = words({"git log --oneline", "grep -r x ."}, LESH_PAGER_PLAIN);
	what.from = 0;
	what.to = 3;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, enter_key);
	EXPECT_EQ(text_of(s), "git log --oneline");
}

TEST(LeshperPagerAccept, AnAcceptIsOneUndoEntryAndOneGeneration) {
	state s = sized_state();
	type(s, "cat RE");
	s.undo.break_coalescing();
	const std::uint64_t before = s.gen.value();
	feed what = words({"README", "RELEASE"});
	what.from = 4;
	what.to = 6;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	press(s, tab_key);
	press(s, enter_key);
	ASSERT_EQ(text_of(s), "cat RELEASE ");
	EXPECT_EQ(s.gen.value(), before + 1) << "one mutation, through apply_edit";
	EXPECT_TRUE(s.undo_one());
	EXPECT_EQ(text_of(s), "cat RE") << "one undo step takes the whole insertion";
}

TEST(LeshperPagerAccept, F30sInsertionIsAlsoOneUndoStep) {
	state s = sized_state();
	type(s, "gi");
	s.undo.break_coalescing();
	feed what = words({"github", "gitlab"});
	what.from = 0;
	what.to = 2;
	ASSERT_EQ(fill(s, what), LESH_PAGER_INSERTED);
	ASSERT_EQ(text_of(s), "git");
	EXPECT_TRUE(s.undo_one());
	EXPECT_EQ(text_of(s), "gi");
}

// ---------------------------------------------------------------------------
// The picture (N-3: a cell grid, never a byte stream).
// ---------------------------------------------------------------------------

TEST(LeshperPagerRender, ColumnsAreSizedToTheLongestCandidate) {
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what = words({"a", "bb", "ccccc", "d"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const pager_grid grid = grid_of(s);
	EXPECT_EQ(grid.entry_width, 5) << "the longest candidate sets the column";
	EXPECT_EQ(grid.column_width, 7) << "plus a two-column gutter";
	EXPECT_EQ(grid.columns, 4) << "four candidates never need a fifth column";
	EXPECT_EQ(grid.rows, 1);

	const surface page = picture(pool, s);
	const std::vector<std::string> rows = rows_of(pool, page);
	ASSERT_EQ(rows.size(), 1u);
	EXPECT_EQ(rows[0], padded("a      bb     ccccc  d", page));
}

TEST(LeshperPagerRender, TheGridFillsAcrossThenDown) {
	cluster_pool pool;
	state s = sized_state(12, 10);
	feed what = words({"aa", "bb", "cc", "dd", "ee"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const pager_grid grid = grid_of(s);
	ASSERT_EQ(grid.columns, 3) << "three columns of four in twelve";
	ASSERT_EQ(grid.rows, 2);

	const std::vector<std::string> rows = rows_of(pool, picture(pool, s));
	ASSERT_EQ(rows.size(), 2u);
	EXPECT_EQ(rows[0], "aa  bb  cc");
	EXPECT_EQ(rows[1], "dd  ee    ");
}

TEST(LeshperPagerRender, EachKindDrawsItsLsMarkerAndNothingElse) {
	cluster_pool pool;
	state s = sized_state(60, 10);
	feed what;
	what.candidates = {{"dir", LESH_PAGER_DIRECTORY},
	                   {"run", LESH_PAGER_EXECUTABLE},
	                   {"lnk", LESH_PAGER_SYMLINK},
	                   {"txt", LESH_PAGER_WORD},
	                   {"raw", LESH_PAGER_PLAIN},
	                   {"doc", LESH_PAGER_FILE}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const surface page = picture(pool, s);
	const std::vector<std::string> rows = rows_of(pool, page);
	ASSERT_EQ(rows.size(), 1u);
	EXPECT_EQ(rows[0], padded("dir/  run*  lnk@  txt   raw   doc", page));
}

TEST(LeshperPagerRender, TheSelectedEntryCarriesItsPenAcrossTheWholeColumn) {
	cluster_pool pool;
	state s = sized_state(20, 10);
	feed what = words({"aa", "bbbb"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const surface page = picture(pool, s);
	const style selected = pager_pens{}.selected;
	// The bar is the COLUMN's width, not the candidate's: a ragged highlight is
	// what painting only the letters would give.
	for (std::uint16_t column = 0; column < 4; ++column)
		EXPECT_EQ(page.at(0, column).pen, selected) << "column " << column;
	EXPECT_EQ(page.at(0, 4).pen, style{}) << "the gutter is not part of the bar";
	EXPECT_EQ(page.at(0, 6).pen, style{}) << "the unselected entry keeps the plain pen";
}

TEST(LeshperPagerRender, TheSelectedNameWearsTheSelectionTextOverTheBar) {
	// `menu.selection.text` (owner, 2026-12-21): over the bar, the name only.
	cluster_pool pool;
	state s = sized_state(20, 10);
	feed what = words({"aa", "bbbb"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	pager_pens pens;
	pens.selected = style{color::of_default(), color::of_rgb(0x39, 0x43, 0x69), attribute::bold};
	pens.selected_text = style{color::of_rgb(0xff, 0xff, 0xff)};
	const surface page = render_pager(pool, s.pager, grid_of(s), pens);
	const style name{color::of_rgb(0xff, 0xff, 0xff), color::of_rgb(0x39, 0x43, 0x69), attribute::bold};
	EXPECT_EQ(page.at(0, 0).pen, name);
	EXPECT_EQ(page.at(0, 1).pen, name);
	EXPECT_EQ(page.at(0, 3).pen, pens.selected) << "the bar past the name";
	EXPECT_EQ(page.at(0, 6).pen, style{}) << "the unselected entry keeps the plain pen";
}

TEST(LeshperPagerRender, ThePictureIsTheColumnsItDrewAndNotTheTerminal) {
	// A-6: the surface is the PAGER's, so its width is its own content's. What
	// centres or pads it is the compositor's business, and layout.cpp
	// deliberately does neither.
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what = words({"aa", "bb"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const surface page = picture(pool, s);
	EXPECT_EQ(page.columns(), 6) << "two entries of two, one gutter between them";
	EXPECT_EQ(page.rows(), 1);
}

TEST(LeshperPagerRender, ACandidateWiderThanTheScreenGetsOneColumnAndIsClipped) {
	cluster_pool pool;
	state s = sized_state(6, 10);
	feed what = words({"enormous", "aa"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const pager_grid grid = grid_of(s);
	EXPECT_EQ(grid.columns, 1);
	EXPECT_EQ(grid.entry_width, 6);
	const std::vector<std::string> rows = rows_of(pool, picture(pool, s));
	ASSERT_EQ(rows.size(), 2u);
	EXPECT_EQ(rows[0], "enormo");
}

TEST(LeshperPagerRender, AWideClusterIsNeverSplitAcrossAColumnEdge) {
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what = words({"\xE6\xBC\xA2\xE5\xAD\x97", "ab"});   // 漢字, four columns
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const pager_grid grid = grid_of(s);
	EXPECT_EQ(grid.entry_width, 4) << "two double-width clusters";
	const surface page = picture(pool, s);
	EXPECT_TRUE(page.at(0, 1).glyph.is_continuation());
	EXPECT_TRUE(page.at(0, 3).glyph.is_continuation());
}

// ---------------------------------------------------------------------------
// Scrolling.
// ---------------------------------------------------------------------------

TEST(LeshperPagerScroll, ThePagerNeverTakesTheLastRowOfTheTerminal) {
	EXPECT_EQ(pager_row_budget(0), 0);
	EXPECT_EQ(pager_row_budget(1), 0) << "there is nowhere to put a pager";
	EXPECT_EQ(pager_row_budget(2), 1);
	EXPECT_EQ(pager_row_budget(24), 12);
}

TEST(LeshperPagerScroll, AListTallerThanTheBudgetShowsAWindow) {
	state s = sized_state(4, 6);   // one column of `xx`, three rows of budget
	feed what = words({"a1", "b2", "c3", "d4", "e5", "f6"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const pager_grid grid = grid_of(s);
	EXPECT_EQ(grid.columns, 1);
	EXPECT_EQ(grid.rows, 6);
	EXPECT_EQ(grid.visible_rows, 3);
	EXPECT_TRUE(grid.scrolled());
	EXPECT_EQ(grid.first_row, 0);
}

TEST(LeshperPagerScroll, TheWindowFollowsTheSelectionByTheLeastItCan) {
	cluster_pool pool;
	state s = sized_state(4, 6);
	feed what = words({"a1", "b2", "c3", "d4", "e5", "f6"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	for (int i = 0; i < 3; ++i)
		press(s, tab_key);
	ASSERT_EQ(selected_text(s), "d4");
	EXPECT_EQ(grid_of(s).first_row, 1) << "one row, not a jump to the middle";
	const std::vector<std::string> rows = rows_of(pool, picture(pool, s));
	ASSERT_EQ(rows.size(), 3u);
	EXPECT_EQ(rows[0], "b2");
	EXPECT_EQ(rows[2], "d4");
}

TEST(LeshperPagerScroll, AResizeThatShrinksTheWindowCannotHideTheSelection) {
	// The offset is a HINT the renderer clamps and overrides - #123's argument,
	// kept - so a resize needs no reflow and no stored geometry to fix up.
	state s = sized_state(4, 20);
	feed what = words({"a1", "b2", "c3", "d4", "e5", "f6", "g7", "h8"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	for (int i = 0; i < 7; ++i)
		press(s, tab_key);
	ASSERT_EQ(selected_text(s), "h8");

	step(s, resize_event{4, 4});
	const pager_grid grid = grid_of(s);
	ASSERT_EQ(grid.visible_rows, 2);
	EXPECT_EQ(grid.first_row, 6) << "the last two rows, so the selection is on screen";
}

// ---------------------------------------------------------------------------
// The layout composites it (#123's invariants must survive).
// ---------------------------------------------------------------------------

TEST(LeshperPagerLayout, AClosedPagerChangesNothingAboutTheLayout) {
	cluster_pool pool;
	state s = sized_state(20, 6);
	type(s, "echo");
	const layout made = lay_out(pool, input_for(s, "$ "));
	EXPECT_EQ(made.pager_rows, 0);
	EXPECT_EQ(made.screen.rows(), 1);
	EXPECT_EQ(made.edit_rows(), 1);
	EXPECT_EQ(glyphs_of(pool, made.screen, 0), "$ echo              ");
}

TEST(LeshperPagerLayout, ThePagerIsCompositedBelowTheEditLine) {
	cluster_pool pool;
	state s = sized_state(12, 6);
	type(s, "e");
	feed what = words({"aa", "bb", "cc", "dd", "ee"});
	what.from = 1;
	what.to = 1;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const layout made = lay_out(pool, input_for(s, "$ "));
	EXPECT_EQ(made.pager_rows, 2);
	EXPECT_EQ(made.edit_rows(), 1);
	ASSERT_EQ(made.screen.rows(), 3);
	const std::vector<std::string> rows = rows_of(pool, made.screen);
	EXPECT_EQ(rows[0], "$ e         ");
	EXPECT_EQ(rows[1], "aa  bb  cc  ");
	EXPECT_EQ(rows[2], "dd  ee      ");
	// The cursor stays on the edit line, in screen coordinates the blitter can
	// reach.
	EXPECT_EQ(made.screen.cursor().row, 0);
	EXPECT_EQ(made.screen.cursor().column, 3);
}

TEST(LeshperPagerLayout, ThePagersRowsComeOffTheEditViewRatherThanPushingItAway) {
	// A long buffer and a pager together: the pager takes its rows first and the
	// edit view windows into what is left, so the edit line is never pushed off
	// the top by a list of candidates.
	cluster_pool pool;
	state s = sized_state(4, 6);
	type(s, "aaaabbbbccccdddd");   // four rows of content at width four
	feed what = words({"x1", "y2", "z3"});
	what.from = 16;
	what.to = 16;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const layout made = lay_out(pool, input_for(s, ""));
	EXPECT_EQ(made.content_rows, 5) << "sixteen bytes at four columns, plus the cursor row";
	EXPECT_EQ(made.pager_rows, 3);
	EXPECT_EQ(made.edit_rows(), 3);
	EXPECT_EQ(made.screen.rows(), 6);
	EXPECT_TRUE(made.scrolled());
	// The cursor is inside the edit view, which is the invariant lay_out asserts.
	EXPECT_LT(made.screen.cursor().row, made.edit_rows());
}

TEST(LeshperPagerLayout, TwoCallsWithEqualInputsStillProduceEqualLayouts) {
	cluster_pool pool;
	state s = sized_state(20, 8);
	feed what = words({"alpha", "beta"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const layout_input in = input_for(s, "$ ");
	EXPECT_TRUE(lay_out(pool, in) == lay_out(pool, in));
}

// ---------------------------------------------------------------------------
// One pager, three clients (#137 decision 3).
// ---------------------------------------------------------------------------

namespace {

// A reactor that proposes a fixed list under a fixed kind - the shape a history
// searcher and an autosuggester both have from the pager's side.
struct proposer {
	std::uint32_t kind = LESH_PROPOSAL_HISTORY_MATCH;
	std::vector<std::string> entries;
};

int32_t propose_all(lesh_request* request, void* self) {
	const proposer& me = *static_cast<proposer*>(self);
	for (const std::string& one : me.entries)
		lesh_propose(request, me.kind, one.data(), one.size());
	return LESH_OK;
}

// One registry and one harness for dispatch; what is APPLIED lives in the state
// (#144), which is where `lesh_proposal_read` reads it from.
struct proposal_fixture {
	registry reg;
	loop_harness loop{reg};
	proposer source;

	proposal_fixture() {
		register_builtin_actions(reg);
		register_pager_actions(reg);
		lesh_reactor_register(&reg, "test_proposer", LESH_EVENT_BUFFER_CHANGED,
		                      &propose_all, &source);
	}

	void show(state& s) {
		for (reactor_batch& one : loop.react(s, LESH_EVENT_BUFFER_CHANGED))
			apply_batch(s, one);
	}
};

} // namespace

TEST(LeshperPagerClients, HistoryMatchesFillTheSameSurfaceThroughTheSameAction) {
	proposal_fixture fixture;
	state s = sized_state();
	apply_edit(s, s.cursor, s.cursor, "git");
	fixture.source.kind = LESH_PROPOSAL_HISTORY_MATCH;
	fixture.source.entries = {"git log --oneline", "grep -r x ."};
	fixture.show(s);

	fixture.loop.invoke(s, "pager_show_history_matches", invocation{});
	ASSERT_TRUE(s.pager.open) << "two entries that share no extension of `git` open a list";
	EXPECT_EQ(s.pager.candidates.size(), 2u);
	EXPECT_EQ(s.pager.candidates[0].kind, pager_kind::plain);
	// A history entry replaces the whole line, which is the span this client
	// opened on.
	EXPECT_EQ(s.pager.replace_from.byte_offset(), 0u);
	EXPECT_EQ(s.pager.replace_to.byte_offset(), 3u);

	fixture.loop.invoke(s, "pager_accept", invocation{});
	EXPECT_EQ(text_of(s), "git log --oneline");
}

TEST(LeshperPagerClients, SuggestionsFillItToo) {
	proposal_fixture fixture;
	state s = sized_state();
	apply_edit(s, s.cursor, s.cursor, "gi");
	fixture.source.kind = LESH_PROPOSAL_AUTOSUGGESTION;
	fixture.source.entries = {"t status"};
	fixture.show(s);

	// One candidate is unambiguous, so F-30 inserts it and no list ever appears -
	// which is what accepting a suggestion has always looked like.
	fixture.loop.invoke(s, "pager_show_suggestions", invocation{});
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(text_of(s), "git status");
}

TEST(LeshperPagerClients, NothingProposedIsNotAnError) {
	proposal_fixture fixture;
	state s = sized_state();
	const action_result ran =
		fixture.loop.invoke(s, "pager_show_completions", invocation{});
	EXPECT_EQ(ran.status, LESH_OK);
	EXPECT_FALSE(s.pager.open);
}

// ---------------------------------------------------------------------------
// The ABI's own edges.
// ---------------------------------------------------------------------------

TEST(LeshperPagerAbi, AnUnknownCandidateKindIsRefused) {
	state s = sized_state();
	feed what;
	what.candidates = {{"alpha", 99u}};
	EXPECT_EQ(fill(s, what), LESH_PAGER_NOTHING);
	EXPECT_EQ(what.last_add, LESH_ERR_INVAL);
}

TEST(LeshperPagerAbi, TheRangeAndStatusReadBackWhatTheClientOpenedOn) {
	state s = sized_state();
	type(s, "cat RE");
	feed what = words({"README", "RELEASE"});
	what.from = 4;
	what.to = 6;
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	struct probe {
		int32_t open = -1;
		std::size_t count = 0;
		std::size_t selected = 0;
		std::size_t from = 0;
		std::size_t to = 0;
		std::string text;
		std::uint32_t kind = 0;
	} seen;

	registry& reg = context_of(s).actions();
	lesh_action_register(
		&reg, "test_probe_pager",
		[](lesh_editor* editor, const lesh_invocation*, void* self) -> int32_t {
			probe& me = *static_cast<probe*>(self);
			lesh_pager_status(editor, &me.open, &me.count, &me.selected);
			lesh_pager_range(editor, &me.from, &me.to);
			char out[64] = {};
			std::size_t length = 0;
			lesh_pager_selected(editor, out, sizeof(out), &length, &me.kind);
			me.text.assign(out, length);
			return LESH_OK;
		},
		&seen);
	context_of(s).loop().invoke(s, "test_probe_pager", invocation{});

	EXPECT_EQ(seen.open, 1);
	EXPECT_EQ(seen.count, 2u);
	EXPECT_EQ(seen.selected, 0u);
	EXPECT_EQ(seen.from, 4u);
	EXPECT_EQ(seen.to, 6u);
	EXPECT_EQ(seen.text, "README");
	EXPECT_EQ(seen.kind, LESH_PAGER_WORD);
}

// ---------------------------------------------------------------------------
// N-3: what the replay compare sees.
// ---------------------------------------------------------------------------

TEST(LeshperPagerReplay, TwoStatesThatWereFedAndDrivenAlikeCompareEqual) {
	state one = sized_state();
	state two = sized_state();
	feed first = words({"alpha", "alps", "beta"});
	feed second = words({"alpha", "alps", "beta"});
	ASSERT_EQ(fill(one, first), LESH_PAGER_OPENED);
	ASSERT_EQ(fill(two, second), LESH_PAGER_OPENED);
	press(one, U'a');   // #230: edits the buffer and (completerless) closes
	press(two, U'a');
	press(one, tab_key);
	press(two, tab_key);
	EXPECT_TRUE(one == two);
}

TEST(LeshperPagerReplay, AKeyThatMovedTheSelectionIsVisibleToTheCompare) {
	state one = sized_state();
	state two = sized_state();
	feed first = words({"alpha", "beta"});
	feed second = words({"alpha", "beta"});
	ASSERT_EQ(fill(one, first), LESH_PAGER_OPENED);
	ASSERT_EQ(fill(two, second), LESH_PAGER_OPENED);
	ASSERT_TRUE(one == two);
	press(one, tab_key);
	EXPECT_FALSE(one == two) << "a selection the keys moved must not be invisible to N-3";
}

TEST(LeshperPagerReplay, AClosedPagerCompareEqualToOneThatNeverOpened) {
	// `clear()` puts every field back, not only the list: two states that are
	// both between commands must compare equal, which is the same rule
	// `change_replay::abandon` follows.
	state one = sized_state();
	state two = sized_state();
	feed what = words({"alpha", "beta"});
	ASSERT_EQ(fill(one, what), LESH_PAGER_OPENED);
	press(one, tab_key);
	press(one, escape_key);
	EXPECT_TRUE(one == two);
}

// ---------------------------------------------------------------------------
// #214: the pager is the third thing on screen an action can move, and every
// move must ask for a repaint. Before the fix the menu opened invisibly - no
// generation bump, no cursor move, so `invoke`'s rule emitted nothing and Tab
// read as a hang until the next unrelated repaint.
// ---------------------------------------------------------------------------

bool asks_for_repaint(const effects& out) {
	for (const effect& one : out)
		if (std::holds_alternative<render_request>(one))
			return true;
	return false;
}

TEST(LeshperPagerRepaint, OpeningThePagerAsksForARepaint) {
	state s = sized_state();
	feed what = words({"alpha", "beta"});
	registry& reg = context_of(s).actions();
	ASSERT_EQ(lesh_action_register(&reg, "test_fill_pager_repaint", &feed_action, &what),
	          LESH_OK);
	const action_result ran =
		context_of(s).loop().invoke(s, "test_fill_pager_repaint", invocation{});
	ASSERT_EQ(what.outcome, static_cast<std::uint32_t>(LESH_PAGER_OPENED));
	EXPECT_TRUE(asks_for_repaint(ran.produced))
		<< "an invisible menu is a hang to the person waiting for it";
}

TEST(LeshperPagerRepaint, CyclingTheSelectionAsksForARepaint) {
	state s = sized_state();
	feed what = words({"aa", "bb", "cc"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_TRUE(asks_for_repaint(press(s, tab_key)))
		<< "Tab moved the selection; the screen must follow";
}

TEST(LeshperPagerRepaint, ClosingThePagerAsksForARepaint) {
	state s = sized_state();
	feed what = words({"aa", "bb"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_TRUE(asks_for_repaint(press(s, escape_key)))
		<< "a dismissed menu must leave the screen, not linger";
}

TEST(LeshperPagerRepaint, ANoOpPagerActionStillAsksForNothing) {
	// The counterweight: the fix compares pager identity, it does not emit
	// unconditionally. `pager_next` with no pager open changes nothing and must
	// keep asking for nothing.
	state s = sized_state();
	const action_result ran =
		context_of(s).loop().invoke(s, "pager_next", invocation{});
	EXPECT_EQ(ran.status, LESH_OK);
	EXPECT_FALSE(asks_for_repaint(ran.produced));
}

// ---------------------------------------------------------------------------
// The file palette (#229): file-shaped candidates wear ls's colours, and the
// two non-file kinds never do. The palettes are #228's real resolutions - a
// fake table would re-test the parser; what these own is the KIND mapping and
// the paint.
// ---------------------------------------------------------------------------

namespace fp = lesh::file_palette;

TEST(LeshperPagerFileColors, TheThreeMarkedKindsMapToDiExAndLn) {
	const fp::palette& pal =
		fp::resolve("di=01;34:ln=01;36:ex=01;32:*.txt=38;5;9", {}, {}, {});
	ASSERT_TRUE(pal.live);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::directory, "adir"), "01;34");
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::symlink, "alink"), "01;36");
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::executable, "run"), "01;32");
	// ls's precedence, not the suffix's: a COLOURED `ex` outranks `*.txt`.
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::executable, "run.txt"), "01;32");
}

TEST(LeshperPagerFileColors, ExZeroHandsAnExecutableToItsExtensionEntry) {
	// `ex=00` is "not coloured" by ls.c's `is_colored`, and the executable falls
	// through to the C_FILE path: extension entry first, `fi` after - here
	// unset, so null data and no colour.
	const fp::palette& pal = fp::resolve("ex=00:*.sh=38;5;9", {}, {}, {});
	ASSERT_TRUE(pal.live);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::executable, "run.sh"), "38;5;9");
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::executable, "run").data(), nullptr);
}

TEST(LeshperPagerFileColors, WordAndPlainNeverWearItAndAnOrdinaryFileDoes) {
	// The rule as #229's review restated it: genuine NON-FILE candidates - a
	// variable, a builtin, an alias, all `word` - and a `plain` history line
	// stay uncoloured, on the names most likely to fool a suffix walk; an
	// ordinary FILE wears its extension entry first and `fi` after, exactly as
	// `ls` paints it.
	const fp::palette& pal = fp::resolve("fi=32:*.txt=38;5;9:*.tar=01;31", {}, {}, {});
	ASSERT_TRUE(pal.live);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::word, "notes.txt").data(), nullptr);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::plain, "vim notes.txt").data(), nullptr);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::file, "backup.tar"), "01;31");
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::file, "notes.txt"), "38;5;9");
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::file, "README"), "32");
}

TEST(LeshperPagerFileColors, ADeadPaletteColoursNothing) {
	// Unset everything behind an unbelievable TERM: `ls` goes plain on these
	// inputs and so does the menu - `live` false is the facility saying so.
	const fp::palette& dead = fp::resolve({}, {}, {}, {});
	ASSERT_FALSE(dead.live);
	EXPECT_EQ(pager_file_sequence(dead, pager_kind::directory, "adir").data(), nullptr);
}

TEST(LeshperPagerFileColors, LnTargetDegradesToNoColour) {
	// The pager never stats a target, so "colour the link as its target" has no
	// answer here; pager.h argues why no colour beats guessing orphan.
	const fp::palette& pal = fp::resolve("ln=target", {}, {}, {});
	ASSERT_TRUE(pal.link_as_target);
	EXPECT_EQ(pager_file_sequence(pal, pager_kind::symlink, "alink").data(), nullptr);
}

TEST(LeshperPagerFileColors, TheNameWearsThePaletteAndTheMarkerAndWordsDoNot) {
	cluster_pool pool;
	state s = sized_state(60, 10);
	feed what;
	// "word" first so IT is the selection and "adir" is painted unselected; the
	// third is the discriminating case - a file-shaped NAME whose kind says
	// word (a function could be called `plain.txt`), which must ignore the
	// `*.txt` entry - and the fourth is the ordinary FILE, which wears its own.
	what.candidates = {{"word", LESH_PAGER_WORD},
	                   {"adir", LESH_PAGER_DIRECTORY},
	                   {"plain.txt", LESH_PAGER_WORD},
	                   {"afile.tar", LESH_PAGER_FILE}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const fp::palette& pal =
		fp::resolve("di=38;5;123:*.txt=38;5;99:*.tar=38;5;101", {}, {}, {});
	const pager_grid grid = grid_of(s);
	const surface painted = render_pager(pool, s.pager, grid, {}, &pal);

	// The entry width is `plain.txt`'s nine, so the columns start at 0, 11, 22
	// and 33.
	ASSERT_EQ(glyphs_of(pool, painted, 0),
	          padded("word       adir/      plain.txt  afile.tar", painted));
	const style di{color::of_index(123), color::of_default(), attribute::none};
	for (std::uint16_t column = 11; column < 15; ++column)
		EXPECT_EQ(painted.at(0, column).pen, di) << "column " << column;
	EXPECT_EQ(painted.at(0, 15).pen, style{})
		<< "the `/` marker is outside the colour, as ls -F prints it";
	EXPECT_EQ(painted.at(0, 16).pen, style{}) << "the padding is not a filename";
	EXPECT_EQ(painted.at(0, 22).pen, style{})
		<< "a word candidate never wears the file palette";
	const style tar{color::of_index(101), color::of_default(), attribute::none};
	for (std::uint16_t column = 33; column < 42; ++column)
		EXPECT_EQ(painted.at(0, column).pen, tar) << "column " << column;
}

TEST(LeshperPagerFileColors, TheSelectionBarWinsOverAColouredName) {
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what;
	what.candidates = {{"adir", LESH_PAGER_DIRECTORY}, {"word", LESH_PAGER_WORD}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);

	const fp::palette& pal = fp::resolve("di=38;5;123", {}, {}, {});
	const surface painted = render_pager(pool, s.pager, grid_of(s), {}, &pal);
	// The selected directory is the BAR and only the bar: reverse video over an
	// arbitrary LS_COLORS pen is a legibility lottery, and zsh's `ma` and
	// fish's selected-row pens both replace rather than composite.
	const style selected = pager_pens{}.selected;
	for (std::uint16_t column = 0; column < 5; ++column)
		EXPECT_EQ(painted.at(0, column).pen, selected) << "column " << column;
}

TEST(LeshperPagerFileColors, NoPaletteMeansTheMenuEveryCallerThatPredatesItDrew) {
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what;
	what.candidates = {{"word", LESH_PAGER_WORD}, {"adir", LESH_PAGER_DIRECTORY}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	const surface painted = render_pager(pool, s.pager, grid_of(s));
	for (std::uint16_t column = 7; column < 12; ++column)
		EXPECT_EQ(painted.at(0, column).pen, style{}) << "column " << column;
}

// ---------------------------------------------------------------------------
// #371: group headers, a menu open on nothing, and a case-folded agreement.
// ---------------------------------------------------------------------------

namespace {

constexpr std::uint32_t grouped_kind(std::uint32_t kind, std::uint32_t group) {
	return kind | (group << LESH_PAGER_GROUP_SHIFT);
}

} // namespace

TEST(LeshperPagerGroups, EachRunOfAGroupStartsUnderItsHeader) {
	cluster_pool pool;
	state s = sized_state(40, 20);
	feed what;
	what.candidates = {{"bin", grouped_kind(LESH_PAGER_DIRECTORY, LESH_PAGER_GROUP_DIRECTORIES)},
	                   {"src", grouped_kind(LESH_PAGER_DIRECTORY, LESH_PAGER_GROUP_DIRECTORIES)},
	                   {"a.c", grouped_kind(LESH_PAGER_FILE, LESH_PAGER_GROUP_FILES)},
	                   {"b.c", grouped_kind(LESH_PAGER_FILE, LESH_PAGER_GROUP_FILES)},
	                   {"c.c", grouped_kind(LESH_PAGER_FILE, LESH_PAGER_GROUP_FILES)}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_EQ(s.pager.candidates[0].group, LESH_PAGER_GROUP_DIRECTORIES);
	EXPECT_EQ(s.pager.candidates[0].kind, pager_kind::directory) << "the kind is the low byte";

	const pager_grid grid = grid_of(s);
	// The column is as wide as the widest header, `directories`: eleven, so
	// three columns of thirteen fit in forty.
	EXPECT_EQ(grid.entry_width, 11u);
	EXPECT_EQ(grid.columns, 3u);
	EXPECT_EQ(grid.rows, 4u) << "a header and one row per group";
	const surface painted = render_pager(pool, s.pager, grid);
	const std::vector<std::string> rows = rows_of(pool, painted);
	ASSERT_EQ(rows.size(), 4u);
	EXPECT_EQ(rows[0], padded("directories", painted));
	EXPECT_EQ(rows[1], padded("bin/         src/", painted));
	EXPECT_EQ(rows[2], padded("files", painted));
	EXPECT_EQ(rows[3], padded("a.c          b.c          c.c", painted));
	EXPECT_EQ(painted.at(0, 0).pen, pager_pens{}.header);
	EXPECT_EQ(painted.at(1, 0).pen, pager_pens{}.selected) << "the selection is `bin`";
}

TEST(LeshperPagerGroups, TheSelectionsRowCountsTheHeadersAboveIt) {
	state s = sized_state(20, 8);   // a budget of four rows
	feed what;
	for (const char* name : {"d1", "d2", "d3"})
		what.candidates.push_back(
			{name, grouped_kind(LESH_PAGER_DIRECTORY, LESH_PAGER_GROUP_DIRECTORIES)});
	for (const char* name : {"f1", "f2", "f3"})
		what.candidates.push_back({name, grouped_kind(LESH_PAGER_FILE, LESH_PAGER_GROUP_FILES)});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	s.pager.selected = 5;   // `f3`
	const pager_grid grid = grid_of(s);
	ASSERT_EQ(grid.columns, 1u) << "a header is as wide as `directories`, so one column fits";
	EXPECT_EQ(grid.rows, 8u);
	EXPECT_EQ(grid.first_row, 4u) << "rows 4-7 are `files`, f1, f2, f3";
}

TEST(LeshperPagerGroups, AProvidersOwnTitlesAndTheNameToTakeCareWith) {
	cluster_pool pool;
	state s = sized_state(40, 20);
	feed what;
	what.candidates = {{"all", LESH_PAGER_WORD},
	                   {"deploy", grouped_kind(LESH_PAGER_WORD, LESH_PAGER_GROUP_OWN)
	                                  | (LESH_PAGER_ORIGIN_DANGER << LESH_PAGER_ORIGIN_SHIFT)},
	                   {"wipe", grouped_kind(LESH_PAGER_WORD, LESH_PAGER_GROUP_OWN + 1)},
	                   {"zap", grouped_kind(LESH_PAGER_WORD, LESH_PAGER_GROUP_OWN + 2)}};
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	s.pager.group_titles.assign("Shipping\nCleaning\n");
	const surface painted = render_pager(pool, s.pager, grid_of(s));
	const std::vector<std::string> rows = rows_of(pool, painted);
	ASSERT_EQ(rows.size(), 7u);
	EXPECT_EQ(rows[1], padded("Shipping", painted));
	EXPECT_EQ(rows[2], padded("deploy", painted));
	EXPECT_EQ(rows[3], padded("Cleaning", painted));
	EXPECT_EQ(rows[5], padded("", painted)) << "no title came for it";
	EXPECT_EQ(painted.at(2, 0).pen, pager_pens{}.danger);
	EXPECT_EQ(painted.at(4, 0).pen, style{});
}

TEST(LeshperPagerGroups, AKindWithAGroupBeyondTheLastIsRefused) {
	state s = sized_state();
	feed what;
	what.candidates = {{"x", grouped_kind(LESH_PAGER_FILE, LESH_PAGER_GROUP_FILES + 1)}};
	EXPECT_NE(fill(s, what), LESH_PAGER_OPENED);
	EXPECT_TRUE(s.pager.candidates.empty());
}

TEST(LeshperPagerUnselected, AMenuOpenOnNothingHighlightsNothingAndSelectsNothing) {
	cluster_pool pool;
	state s = sized_state(40, 10);
	feed what = words({"one", "two"});
	ASSERT_EQ(fill(s, what), LESH_PAGER_OPENED);
	s.pager.unselected = true;
	EXPECT_EQ(pager_selected(s.pager), nullptr);
	const surface painted = picture(pool, s);
	for (std::uint16_t column = 0; column < painted.columns(); ++column)
		EXPECT_NE(painted.at(0, column).pen, pager_pens{}.selected) << "column " << column;
}

TEST(LeshperPagerCommonPrefix, AFoldedAgreementRewritesTheCaseOnlyWhenAskedTo) {
	pager_state pager;
	pager.candidates = {{"Documents", pager_kind::directory}, {"Downloads", pager_kind::directory}};
	// Sensitive: `Do` does not extend `do`, so the list opens.
	EXPECT_EQ(decide_pager(pager, "do").what, pager_decision::kind::open);
	// Folded: `Do` is what they agree on, in their case.
	const pager_decision folded = decide_pager(pager, "do", true);
	EXPECT_EQ(folded.what, pager_decision::kind::insert);
	EXPECT_EQ(folded.text, "Do");
	// And typed exactly, folding has nothing to fix.
	EXPECT_EQ(decide_pager(pager, "Do", true).what, pager_decision::kind::open);
	pager.candidates = {{"Documents", pager_kind::directory}, {"Docker", pager_kind::directory}};
	EXPECT_EQ(decide_pager(pager, "do", true).text, "Doc");
}
