#pragma once

// The pager (#138, F-28 and F-30, architecture spec §6.9; F-29's filter is
// retired - #230 - and typing over an open pager edits the buffer instead).
//
// ONE SURFACE, THREE CLIENTS. #137's resolution is that tab completion, history
// search (F-32) and the autosuggestion candidate view are not three UIs but one
// - fish proved the generalization by reusing its own pager for Ctrl-R - so
// nothing in this file names any of them. A client fills a list, says which span
// of the buffer an accepted candidate replaces, and commits; what comes back is
// a picture and a keymap, identical whichever client asked.
//
// THE THREE HALVES, and why they are in one header:
//
//   THE STATE is in state.h, because A-1 says the state struct holds it and N-3
//   compares it. `pager_state` is data with two helpers and no policy.
//
//   THE POLICY is here: what the grid looks like at a given width, where the
//   selection goes, what an accepted candidate inserts, and F-30's decision.
//   Pure functions of state - no terminal, no handle, no registry - so every
//   rule below is testable by calling it.
//
//   THE PICTURE is here too, and it is A-6's "own internal surface, unexposed":
//   `render_pager` paints a `surface` of its own and layout COPIES it below the
//   edit line. Not painted straight into the screen, and the difference is the
//   whole of A-6 - the pager's coordinates are the pager's, so a test asserts a
//   grid that has no prompt in it, and the day the §8 surface API exists this
//   is already the object it would hand out.
//
// WHAT IS NOT HERE. Candidate generation - #139 fills the list through the ABI
// doors abi.h declares (`lesh_pager_open` / `_add` / `_commit`), and nothing in
// leshper knows what a `$PATH` is. Descriptions beyond the kind marker (#137
// decision 3). The keymap, which is data in keymap.cpp like every other keymap,
// and the actions, which are in pager_actions.cpp against abi.h alone.

#include "leshper/state.h"
#include "leshper/surface.h"
#include "substrate/file_palette.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// ---------------------------------------------------------------------------
// The kind, and the two questions it answers.
// ---------------------------------------------------------------------------

// The `ls -F` marker drawn after a candidate, or '\0' for the kinds that have
// none. The only description v1 has (#137 decision 3).
[[nodiscard]] constexpr char pager_marker(pager_kind kind) noexcept {
	switch (kind) {
		case pager_kind::directory:
			return '/';
		case pager_kind::executable:
			return '*';
		case pager_kind::symlink:
			return '@';
		case pager_kind::plain:
		case pager_kind::word:
		// An ordinary file has no `ls -F` marker either - `-F` decorates the
		// exceptional kinds and leaves a plain file bare (#229).
		case pager_kind::file:
			break;
	}
	return '\0';
}

// What follows an accepted candidate in the buffer (spec §6.9: "directories
// complete with `/` and stay open, files with a space").
//
// The `/` is here rather than in the candidate's own text so that ONE spelling
// of a candidate exists: what is shown is what the completer compared against
// the token, the pager inserts what the kind says, and a completer cannot hand
// in a name that displays one way and inserts another. "Stay open" is the completer's half - it re-runs
// itself after the accept - and this is the byte that makes re-running find a
// directory rather than a prefix.
[[nodiscard]] constexpr std::string_view pager_trailer(pager_kind kind) noexcept {
	switch (kind) {
		case pager_kind::directory:
			return "/";
		case pager_kind::word:
		case pager_kind::executable:
		case pager_kind::symlink:
		// A completed file argument closes with a space exactly as a word does
		// (spec §6.9) - `file` split from `word` for COLOUR, not for what
		// follows it into the buffer (#229).
		case pager_kind::file:
			return " ";
		case pager_kind::plain:
			break;
	}
	return {};
}

// The header a `LESH_PAGER_GROUP_*` is listed under ("directories", "files",
// ...), or empty for none (#371).
[[nodiscard]] std::string_view pager_group_title(std::uint8_t group) noexcept;

// The bytes an accepted candidate replaces its span with: the text, then the
// kind's trailer. Appended to `into`, which is cleared first.
void pager_insertion(const pager_candidate& one, tl::small_string& into);

// ---------------------------------------------------------------------------
// The grid.
// ---------------------------------------------------------------------------

// How many rows a pager may take of a terminal `rows` tall.
//
// Half the screen, and never the last row: the edit line is what the user is
// looking at, and a pager that pushed it off the top would be a pager one could
// not complete into. Zero for a one-row terminal, which is the honest answer -
// there is nowhere to put a pager - and the caller then draws none.
[[nodiscard]] std::uint16_t pager_row_budget(std::uint16_t rows) noexcept;

// The geometry of one picture, derived and never stored (#123's rule, kept).
struct pager_grid {
	// Columns of candidates across the screen, at least one.
	std::uint16_t columns = 0;
	// Rows the whole candidate set needs at this width.
	std::uint16_t rows = 0;
	// Rows this picture actually shows, `min(rows, budget)`.
	std::uint16_t visible_rows = 0;
	// The width of one column INCLUDING the gutter that separates it from the
	// next; `entry_width` is the same without it.
	std::uint16_t column_width = 0;
	std::uint16_t entry_width = 0;
	// The first grid row shown: the state's `scroll_row`, clamped, and moved if
	// it would have left the selection off screen.
	std::uint16_t first_row = 0;
	// Candidates in the list.
	std::size_t count = 0;

	[[nodiscard]] bool empty() const noexcept { return count == 0 || visible_rows == 0; }
	[[nodiscard]] bool scrolled() const noexcept { return rows > visible_rows; }

	friend bool operator==(const pager_grid&, const pager_grid&) noexcept = default;
};

// The grid for `pager` at this width, given at most `max_rows` rows.
//
// ROW-MAJOR: candidates fill across and then down. fish's pager does the same,
// and it is what makes scrolling a window of ROWS rather than a reshuffle of
// which candidate is in which column - `ls`'s column-major order is right for a
// listing that is never scrolled and wrong for one that is.
[[nodiscard]] pager_grid measure_pager(
	const pager_state& pager, std::uint16_t columns, std::uint16_t max_rows,
	const grapheme::width_policy& policy = grapheme::default_width_policy);

// THE COMPLETION POPUP'S HEIGHT (#381, ADR-0023 B9): ten rows, never more than
// the screen less the edit line's row.
inline constexpr std::uint16_t popup_rows_default = 10;
[[nodiscard]] std::uint16_t popup_row_budget(std::uint16_t rows) noexcept;

// The popup's "grid": one candidate per row, no header rows (the popup draws
// its groups as kind letters, not headers), `popup_row_budget` rows shown.
// `columns` and the widths are left at one and zero: the popup's widths are
// the panel core's to measure. `pager_reveal` and `lesh_pager_move` read it
// exactly as they read the below menu's.
[[nodiscard]] pager_grid measure_popup(const pager_state& pager, std::uint16_t rows) noexcept;

// The two pens the picture is painted with. Two, not a theme, for the reason
// layout_input's pair gives: theming is configuration (#101) and no ticket has
// decided it. The selected entry defaults to reverse video, which is what a
// terminal has always had and what needs no colour at all.
struct pager_pens {
	// A group's header row (#371): dim, as the picker's header is.
	style header{style{color::of_default(), color::of_default(), attribute::dim}};
	style entry{};
	style selected{style{color::of_default(), color::of_default(), attribute::reverse}};

	friend bool operator==(const pager_pens&, const pager_pens&) noexcept = default;
};

// The sequence a file-shaped candidate's name wears out of the FILE palette
// (#229), or null-data for "no colour" - which is also the whole answer for
// `word` and `plain`, unconditionally: `word` is commands, options and
// variables, `plain` is history lines and autosuggestions, and `LS_COLORS`
// has nothing to say about any of those. A suffix walk over `vim notes.txt`
// would happily match `*.txt` and paint a history line as a file, which is
// why the refusal is per KIND and not per name - and why the ordinary file
// got a kind of its OWN (`pager_kind::file`) rather than a name test here.
//
// WHY THE MAPPING IS `color_of`'s CHAIN WITH THE MODES THE PAGER LACKS TAKEN
// OUT, rather than a fresh di/ex/ln table: parity with `ls` is the ticket's
// whole point, and the reachable part of ls.c's precedence is exactly this -
// a directory is `di` outright (the ow/tw/st refinements need a mode word the
// candidate does not carry); an executable is `ex` only while `ex` COLOURS,
// because `ex=00` hands an executable back to its extension entry in ls.c
// (`is_colored` said no, measured on #224) and a pager that kept `ex` anyway
// would paint the same file two colours in two lists; an ordinary `file`, and
// everything that falls through to the C_FILE path, wears its `*.ext` entry
// first and `fi` after, ls.c's suffix rule. A dead palette - poisoned
// LS_COLORS, or the gated defaults refused by TERM/COLORTERM - is no colour
// at all, exactly as `ls` goes plain rather than painting the defaults it
// fell back to.
//
// WHY A SYMLINK UNDER `ln=target` WEARS NOTHING: `target` says "colour the
// link as the thing it points at", and the pager never stats a target - the
// completer's readdir already answered "is it a link" and no more. ls.c's own
// nobody-statted-the-target path paints `or`, but that path exists to mark
// DANGLING links, and a menu that painted every healthy symlink as an orphan
// would be wrong about almost all of them; no colour is the honest degrade.
// (The seq under `ln=target` is the literal word `target` anyway, which
// `apply_sgr_parameters` would refuse - this just says so instead of leaning
// on it.)
//
// A returned sequence may still be set-empty or `00` - the caller keeps
// `sequence_colors` as the "does this paint" test, exactly as `ls` does.
[[nodiscard]] std::string_view pager_file_sequence(
	const file_palette::palette& colors, pager_kind kind, std::string_view name) noexcept;

// The picture, into a surface of this pager's own (A-6).
//
// `grid` is passed rather than re-measured so that the caller that already
// asked - layout, which needed the row count to size the screen - asks once.
//
// `colors` is the FILE palette a file-shaped candidate's NAME is painted with
// (#229), null - the default - for the uncoloured menu every caller that
// predates it drew. BORROWED FOR THIS ONE CALL: the palette is #228's cached
// resolution and its contract is "hold it for one paint, never across a
// yield", which is why it is an argument here and on `layout_input` rather
// than a field of `pager_state` - the state lives across every keystroke the
// menu is open for, and a reference parked there would be exactly the dangling
// view the contract forbids. Nothing in leshper resolves it: the pager cannot
// name `LS_COLORS` (it has no shell to ask, by construction), so the host
// resolves per paint and hands the result down.
[[nodiscard]] surface render_pager(
	cluster_pool& pool, const pager_state& pager, const pager_grid& grid,
	const pager_pens& pens = {}, const file_palette::palette* colors = nullptr,
	const grapheme::width_policy& policy = grapheme::default_width_policy);

// The same picture into a surface the caller keeps (#293): `into` is resized
// and cleared, so its cells are reused and a warm repaint of an open menu
// reaches no heap. What it ends up holding is exactly what the overload above
// returns - its cursor included - whatever it held before.
void render_pager(surface& into, cluster_pool& pool, const pager_state& pager,
                  const pager_grid& grid, const pager_pens& pens = {},
                  const file_palette::palette* colors = nullptr,
                  const grapheme::width_policy& policy = grapheme::default_width_policy);

// ---------------------------------------------------------------------------
// The operations a key performs. Pure, over the state; the ABI doors in
// registry.cpp are one call each into here.
// ---------------------------------------------------------------------------

// Moves the selection by `by`, WRAPPING at both ends. Wrapping is what makes
// Tab a cycle rather than a walk that stops (menu completion's behaviour in
// every shell that has it). No-op on an empty list.
void pager_move(pager_state& pager, std::int64_t by);

// Moves `scroll_row` the least it can to put the selection on screen. Called
// after every selection move; the renderer applies the same rule again, so a
// resize that shrank the window cannot leave the selection invisible.
void pager_reveal(pager_state& pager, const pager_grid& grid);

// The selected candidate, or null when nothing is selected.
[[nodiscard]] const pager_candidate* pager_selected(const pager_state& pager) noexcept;

// ---------------------------------------------------------------------------
// F-30: the decision that happens BEFORE a pager opens.
// ---------------------------------------------------------------------------

// The longest common prefix of every candidate's text, on a grapheme
// cluster boundary. Empty when the list is empty or the candidates share
// nothing.
//
// Cluster-wise rather than byte-wise because a byte-wise prefix of two names
// that agree for two bytes of a three-byte character would insert half of it -
// F-3's invariant, applied to the one place in the pager that cuts text.
[[nodiscard]] tl::small_string pager_common_prefix(const pager_state& pager);

// What a filled pager should do (F-30, and the only decision this ticket makes
// on a client's behalf).
//
// `typed` is what the replaced span currently holds - what the user has typed of
// the token. Three answers, and they are total:
//
//   nothing   the list is empty. Nobody opens a pager over no candidates.
//   insert    the list agrees on more than the user has typed. `text` is what
//             the span becomes, and the pager does NOT open: one candidate
//             inserts itself whole with its kind's trailer, and several
//             insert their common prefix and wait for the next Tab. That is
//             F-30 exactly, and it is bash's and fish's behaviour - the second
//             Tab lists, because by then the prefix IS the agreement.
//   open      the list is ambiguous and has nothing left to insert.
struct pager_decision {
	enum class kind : std::uint8_t { nothing, insert, open };

	kind what = kind::nothing;
	tl::small_string text;   // set for `insert`, empty otherwise
};

//
// `fold_case` (#371) is a completion matched without case: the agreement then
// counts as extending the typed text when the two differ only in ASCII case,
// so `do<Tab>` over `Documents` and `Downloads` writes `Do` - the case the
// names have - rather than opening on a prefix it could have fixed.
[[nodiscard]] pager_decision decide_pager(const pager_state& pager, std::string_view typed,
                                          bool fold_case = false);

// ---------------------------------------------------------------------------
// The picker's picture (#251): the same surface, one column, a header row.
//
// THE PAGER'S RENDERING, ANOTHER SHAPE. The completion grid is many short names
// across the screen; a history search is a few long lines, best first, each with
// the matched spans picked out, which is a single column - fish's history pager
// draws exactly that through the pager it completes with. What is shared is
// what makes both the same widget: a surface of the picker's own composited
// under the edit line by `lay_out`, `pager_row_budget`'s half-the-screen rule,
// and the reverse-video selection bar the whole row wide. What is new is the
// header row - the host's word for the filter and where the selection is in the
// list - and the match pens.
// ---------------------------------------------------------------------------

// Rows of MATCHES a picker shows on a terminal `rows` tall: ten, fewer when half
// the screen less the header cannot hold ten, and ten for an unknown size (a
// test's state, before any resize), which is what the window is asked at.
[[nodiscard]] std::uint16_t picker_visible_rows(std::uint16_t rows) noexcept;

struct picker_pens {
	style header{style{color::of_default(), color::of_default(), attribute::dim}};
	style entry{};
	style selected{style{color::of_default(), color::of_default(), attribute::reverse}};
	// A matched span: bold and underlined, which survives reverse video on the
	// selected row and needs no colour - the floor's own attributes (#97).
	attribute match = attribute::bold | attribute::underline;

	friend bool operator==(const picker_pens&, const picker_pens&) noexcept = default;
};

// The picture: a header row, then the window's rows from the top, at most
// `max_rows` rows in all and as wide as the terminal. Empty for a closed picker
// or a budget of no rows.
//
// A row is ONE line on screen whatever its entry holds: a newline in a
// multi-line entry is drawn as `↵`, a tab as a space, and anything past the
// right edge is clipped - the whole entry is what an accept takes, not what fits.
[[nodiscard]] surface render_picker(
	cluster_pool& pool, const picker_state& picker, std::uint16_t columns,
	std::uint16_t max_rows, const picker_pens& pens = {},
	const grapheme::width_policy& policy = grapheme::default_width_policy);

// Into a surface the caller keeps, as `render_pager`'s second overload (#293).
void render_picker(surface& into, cluster_pool& pool, const picker_state& picker,
                   std::uint16_t columns, std::uint16_t max_rows, const picker_pens& pens = {},
                   const grapheme::width_policy& policy = grapheme::default_width_policy);

} // namespace lesh::leshper
