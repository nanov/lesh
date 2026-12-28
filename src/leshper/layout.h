#pragma once

#include "leshper/event.h"
#include "leshper/pager.h"
#include "leshper/panel.h"
#include "leshper/semantic_marks.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "leshper/text.h"
#include "leshper/theme.h"
#include "substrate/grapheme.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// Layout: a pure function from what is being edited to a surface (F-37, F-38).
//
// #112 built the ring below this one and stopped exactly here: `write` clips at
// the right edge and never wraps, and its comment says where a line breaks is
// layout's. This is that. Nothing in this file opens a terminal, holds a
// buffer between calls, or remembers where it scrolled to last time - the
// whole point of F-37's layout-as-value is that a test asserts a cell grid and
// the loop repaints by diffing two values (N-3).
//
// STATELESS IS THE DESIGN, not an accident of a first cut. Everything the
// rendered picture depends on is an argument: the prompt bytes, the buffer, the
// cursor, the decorations, the size. Two calls with equal inputs produce equal
// layouts, and that is what makes F-38 nearly free - a resize is the same
// function at the new width, and there is no carried scroll offset or wrapped
// line cache to reflow, because there is nothing carried at all.
//
// WHAT LAYOUT DECIDES, and the arguments (this ticket's four):
//
//   1. SOFT WRAP. A line longer than the columns continues at column 0 of the
//      next row, and a cluster is never split across the edge: a two-column
//      cluster that would straddle the right edge leaves that column blank and
//      starts the next row. The blitter cannot express half a glyph and #97's
//      floor has no way to ask for one, so the alternative was not "split it",
//      it was "clip it", and clipping in the middle of an edit line loses text
//      the user typed. A soft-wrapped continuation gets NO secondary prompt: it
//      is not a new logical line, and F-36 is about logical lines.
//
//      AND IT IS RECORDED, per row, in `surface::row_starts_hard_line` (#189).
//      Cells alone cannot tell a wrap from a newline - a hard line that happens
//      to fill the width looks identical - and the two are PAINTED differently:
//      the blitter reaches a soft row by writing through the right edge, so the
//      terminal holds the pair as one logical line and rewraps it on a resize
//      exactly as this function does at the new width. Only the walk below knows
//      which of `reserve` and `break_line` started a row, so only it can say.
//
//   2. MULTI-LINE BUFFERS (F-2). A line-break cluster in the buffer - U+000A,
//      or a CR LF pair, which UAX #29 makes one cluster - ends the logical line
//      and the next one starts at column 0 with `continuation` drawn at its
//      head. The buffer is always rendered whole; nothing here elides a line.
//
//   3. THE CURSOR IS ALWAYS ON A CELL THE TERMINAL CAN REACH. An empty buffer
//      puts it immediately after the prompt, which is the general rule ("one
//      past the last cluster") applied to zero clusters rather than a special
//      case. When the position one past the last glyph is the phantom column -
//      the buffer ends exactly at the right edge - the cursor moves to column 0
//      of the next row. It has to: #112's blitter moves relatively and starts
//      every move with `\r`, which CANCELS the terminal's pending-wrap state, so
//      a cursor "in" the phantom column is not merely awkward, it is
//      unrepresentable in the bytes the blitter can emit.
//
//      The one ambiguity this leaves is real and is accepted: when a logical
//      line is an exact multiple of the width, the end of that line and the
//      start of the next are the same cell. Every terminal has this ambiguity;
//      the alternatives were an invisible cursor or a blank row the user never
//      typed.
//
//   4. THE VIEW SCROLLS, THE TERMINAL NEVER DOES. When the content needs more
//      rows than the terminal has, the surface is the terminal's height and
//      holds a WINDOW of the content, centred on the cursor's row and clamped
//      to the content's ends. The loop owns the terminal (#98) and F-39 has
//      shell output scrolling above the edit line, so a renderer that scrolled
//      the terminal itself would be scrolling away output it does not own.
//
//      Centred, and derived rather than remembered, because a remembered scroll
//      offset is state - it would have to be reflowed on resize, restored on
//      replay, and compared in `operator==`, which is the whole argument
//      against it. Centring is the derivation that moves the window by at most
//      one row per one-row cursor move, so it reads as scrolling rather than as
//      jumping, and it always shows context on both sides of the cursor.
//
//   5. A PROMPT'S SGR IS A PEN, NOT A DECORATION (#131). Escape sequences in
//      prompt bytes are recognized by #114's measurer and contribute no width
//      and no cells - and an SGR among them now moves the pen the clusters
//      AFTER it are painted with, through `sgr.h`, so `ESC[32m$ ESC[0m` renders
//      as the theme author wrote it instead of as a plain `$`. Every other form
//      - OSC, SS3, a CSI that is not SGR - is skipped exactly as before.
//
//      THE WIDTH INVARIANT SURVIVES IT and is the reason the pen rides the same
//      recognition point rather than a second scan: what this file paints for a
//      prompt is still exactly `grapheme::display_width(prompt)`, a debug
//      assertion in the walk and a test at every shape. The pen does not
//      outlive the text it belongs to - the prompt's colours never bleed into
//      the buffer, which starts from `text_pen` again, and a continuation
//      prompt starts from `prompt_pen` on every logical line.
//
//   6. THE PAGER GOES BELOW, AND TAKES ITS ROWS FIRST (#138, F-28). When one is
//      open, `pager.h` measures and renders it into a surface OF ITS OWN (A-6),
//      and this file COPIES that surface into the rows under the edit line. The
//      pager's rows come off the terminal's height before the edit view is
//      windowed, so the edit line is never pushed off the screen by a list of
//      candidates - `pager_row_budget` never claims the last row.
//
//      Copied rather than painted straight in, and that is the A-6 decision
//      rather than an inefficiency: the pager's coordinates are the pager's, so
//      a test asserts a grid with no prompt in it, the day the §8 surface API
//      exists this is already the object it hands out, and nothing about the
//      pager's picture can depend on what the prompt happened to be.
//
//   7. THE DECORATIONS ARE PAINTED (#141). A span over buffer bytes moves the
//      pen for the clusters inside it, through `theme.h`'s id-to-pen table, and
//      the virtual text #133's autosuggester emits is drawn at its offset as
//      cells that are not in the buffer.
//
//      Three rules, and each of them is a decision:
//
//      THE SPANS ARRIVE NORMALIZED. `decoration.h` flattens the layers into one
//      sorted, non-overlapping list at application time, so the walk answers
//      "what pen is this byte" with a cursor that only moves forward. That is
//      what keeps this function allocation-free with highlighting in it - the
//      alternative, resolving nested spans per cluster, is a scan per cluster
//      and a scratch structure per call.
//
//      THE CURSOR GOES DOWN BEFORE THE VIRTUAL TEXT AT ITS OFFSET. Decision 3
//      says the cursor is always on a cell the terminal can reach, and virtual
//      text must not be able to push it: an offset is a place in the BUFFER, so
//      the cursor is placed where the buffer's clusters put it and the virtual
//      text is drawn after. At the end of the line - the live case, an
//      autosuggestion - that puts the cursor exactly where the user's next
//      keystroke will land, with the muted rest of the suggestion trailing to
//      its right, which is what fish does and what makes the suggestion
//      readable as a suggestion.
//
//      VIRTUAL BYTES ARE PAINTED LIKE BUFFER BYTES, not like prompt bytes: an
//      ESC in them is a control the surface drops rather than a pen change.
//      A reactor styles what it emits with a style id (#133's `_styled` emit),
//      which is the door that exists; a second door made of literal escapes
//      would make a reactor's output measure differently from how it paints.
//
// WHAT IT DOES NOT DECIDE. Prompt
// expansion (#94 left it lesh-side and undecided). The mapping from a
// theme's NAMES to colours is no longer on this list - #141 put it in `theme.h`
// and decision 7 reads it - but it is still a different path from `sgr.h`,
// which reads the literal colours a prompt's own bytes carry.

// Everything the picture depends on. Inputs only - no output parameters, no
// handles, nothing this function may mutate.
struct layout_input {
	// The left prompt (F-40), opaque bytes from a `Prompt` provider (#94). May
	// carry SGR/OSC/SS3, which is measured and skipped, never painted (#114) -
	// and an SGR among them sets the pen of the cells that follow (#131).
	// A U+000A in it starts a new row at column 0: multi-line prompts are
	// ordinary here rather than a feature.
	std::string_view prompt;

	// The secondary prompt (F-36, F-40), drawn at the head of every logical
	// line after the first. Empty - the default - means none, and is what a
	// caller that has not decided one yet should pass.
	std::string_view continuation;

	// The right prompt (#370, #516): bytes like the prompt's, drawn at the right
	// edge, `right_indent` columns short of it, on the row the buffer starts on -
	// and only while a blank column is left between it and all that is on that row,
	// so typing into its space hides it. One line: a U+000A or a tab in it means that
	// it is not drawn. `right_continuation` is the same for each later line of the
	// buffer, on the row that its continuation prompt ends on. Empty is none.
	std::string_view right_prompt;
	std::string_view right_continuation;
	std::uint16_t right_indent = 1;
	// Columns to keep free behind the text's end: the host writes there itself.
	std::uint8_t columns_after = 0;
	// WHERE A TERMINAL PUT THEM when it wrapped a frame anew (F-38). A row with a
	// right prompt is as long as the screen was wide, so on a narrower one it takes
	// more rows: bit i of `right_rows` is line i of the buffer, `right_ends` the
	// column its right prompt ended at. For the re-layout that looks for the frame's
	// top; nothing is drawn then.
	std::uint32_t right_rows = 0;
	std::array<std::uint16_t, 2> right_ends{};

	// What is being edited, and where the cursor is in it (A-1, F-2).
	std::string_view buffer;
	position cursor;

	// #93's annotations (A-7), and #141 is the ticket that filled the type in.
	// Borrowed and never freed here (ADR-0007), and read exactly as `spans()`
	// and `texts()` present them: sorted, and in the spans' case disjoint.
	// Null - the default - is a picture with no highlighting in it, which is
	// what every test that is about geometry passes.
	const decorations* marks = nullptr;

	// What a span's interned semantic id LOOKS like (#124, theme.h). Borrowed,
	// never owned, and SEPARATE from `marks` because they answer different
	// questions and change on different clocks: the marks change on every
	// keystroke, the table only when a binding interns a name.
	//
	// Null - the default - means the spans are known but unthemed, and the
	// picture is the undecorated one. That is not a degenerate case to be
	// tolerated; it is what `input_for` produces before the loop attaches a
	// registry, and it must be a legible line rather than a blank one.
	const style_table* theme = nullptr;

	// The terminal, as the last resize event reported it (A-3). Zero in either
	// axis means the loop has not asked yet, and the answer is an empty layout:
	// there is no honest picture of a screen whose size is unknown.
	std::uint16_t columns = 0;
	std::uint16_t rows = 0;

	// The pens. Two, not a theme: theming is configuration (#101) and no
	// ticket has decided it. Defaults are the terminal's own colours, which is
	// what a shell prompt looks like before anyone styles it.
	//
	// `prompt_pen` is where the prompt STARTS, not where every span of it
	// stays: its own SGR takes it from there, and an `ESC[0m` in it means the
	// terminal's default - which is what the same bytes mean coming out of the
	// blitter, and a reader that meant something else would be a dialect.
	style prompt_pen{};
	style text_pen{};

	// The pager (#138, F-28), composited below the edit line. Borrowed and
	// never freed here (ADR-0007). Null - the default - is no pager, and so is a
	// pager that is not showing, which is why every call site that predates this
	// field is unchanged and why `input_for` can hand the state's own along
	// unconditionally.
	const pager_state* pager = nullptr;

	// TEXT BELOW THE LINE, `zle -M`'s (#488), where the pager goes and only when
	// neither it nor the picker is there. Empty - the default - is none.
	std::string_view message;

	// Its two pens, beside the other two and for the same reason: theming is
	// configuration (#101) and no ticket has decided it.
	pager_pens pager_pen{};

	// The picker (#251), composited where the pager is and INSTEAD of it: the
	// two are never open at once (`lesh_picker_open` closes the pager), and the
	// picker wins if a hand-built input says otherwise. Borrowed like the pager;
	// null or inactive is no picker.
	//
	// DRAWN AS ITS PANEL (ADR-0023 step 4): `picker_definition` is the
	// registry's `history` or `directories` definition, borrowed for this call
	// (`attach_panels` sets it); null is `default_picker_panel`, the same look.
	// Its pens are `panel_pen`'s.
	const picker_state* picker = nullptr;
	const panel_definition* picker_definition = nullptr;

	// The FILE palette a file-shaped pager candidate's name wears (#229).
	// Borrowed for THIS layout call only - it is #228's cached resolution, valid
	// until the next `resolve` with different arguments, so the host sets it
	// fresh on every paint and nothing stores it. Null - the default - is the
	// uncoloured menu, which is what every caller that predates the field and
	// every host with no shell to read `LS_COLORS` from gets.
	//
	// WHY IT ENTERS AT THE PAINT AND NOT AT `lesh_pager_open`: the open call is
	// C ABI - a candidate list crosses it as bytes and kinds, and a borrowed C++
	// palette reference has no business in `abi.h` - and an open-time argument
	// would be exactly the reference-across-yields hold #228 forbids: the menu
	// stays open across arbitrarily many turns, and the palette a Tab resolved
	// may be replaced before the next repaint reads it. Handing it per paint
	// costs a cache hit (four `string_view` compares) and buys a menu that is
	// never stale and never dangling.
	const file_palette::palette* file_colors = nullptr;

	// THE OVERLAY (#232, #270): rows of text in a floating BORDERED BOX
	// anchored near a buffer offset, painted OVER the composed cells - the
	// editor's one widget that is not a full-width band. A reactor emits it
	// (`lesh_emit_overlay`); `input_for` hands the state's visible one down.
	// Empty text - the default - is the picture with no box, byte for byte.
	//
	// THE BOX: rounded corners, one space of padding each side, so it is
	// `rows + 2` tall and `widest row + 4` wide. Rows are separated by `\n`;
	// one trailing `\n` adds no row, and rows past `overlay_max_rows` are not
	// drawn. A row wider than the terminal allows is cut and ends in an
	// ellipsis, so the right border is always on screen. The placement rule in
	// layout.cpp counts the real box height.
	//
	// WHY THIS SHAPE - borrowed text, one style, one buffer offset, nothing
	// owned: `layout_input` is inputs-only (see the struct's head) and
	// `lay_out` runs per repaint, so an owned string here would be an
	// allocation per keystroke. The state's decorations own the bytes for the
	// duration of the call, exactly as `marks` and `pager` are borrowed under
	// ADR-0007. And the anchor is a BUFFER OFFSET, not a column, because a
	// column is a layout OUTPUT: only the walk knows where an offset lands once
	// the prompt's width, soft wrap, wide clusters and the phantom column have
	// had their say.
	struct overlay_input {
		std::string_view text;   // empty - the default - is no overlay
		std::size_t anchor = 0;  // buffer byte offset the box is anchored near
		// The interned id the producer emitted, resolved through `theme` over
		// `pen` exactly as a span's id is resolved over the text pen. Zero,
		// or an id the theme does not know, is `pen` as given.
		std::uint32_t style_id = 0;
		// The TEXT's pen. The border's is derived - the same colours with
		// `dim` added (layout.cpp says why) - so a producer makes one styling
		// decision and the frame matches it by construction.
		style pen{};
	};
	overlay_input overlay{};

	// THE PANELS (ADR-0023, #381), up to four, borrowed for this call: each a
	// definition from the registry, the state's slot and its row window. A
	// FIXED ARRAY, so a paint grows nothing per panel. `panel_count` 0 - the
	// default - is the picture with none, and costs `lay_out` one branch.
	//
	// THE PAGER AND THE PICKER ARE PANELS TOO, below the line, taken from
	// `pager`/`picker` above: their band is placed and composited by the same
	// code (step 2), before any panel here, nearest the edit line.
	struct panel_input {
		const panel_definition* definition = nullptr;
		const panel_slot_state* slot = nullptr;
		const panel_window* window = nullptr;
		bool focused = false;
	};
	std::array<panel_input, panel_set::most> panels{};
	std::uint8_t panel_count = 0;
	// The theme's pens per panel role and its chrome; null is the defaults.
	const panel_pens* panel_pen = nullptr;
	// Per component (`theme_roles.h`), resolved when the theme changed; a
	// null one is `panel_pen`'s.
	std::array<const panel_pens*, ui_component_count> component_pen{};
	const panel_chrome* chrome = nullptr;
	// EACH COMPONENT'S CHROME, the global one with the component's default and
	// the user's `LESH_<COMPONENT>_CHROME` over it, made by the loop when one
	// of them changed. A null one is `chrome` with the component's default.
	std::array<const panel_chrome*, ui_component_count> component_chrome{};
	// The ASCII glyph set (a non-UTF-8 locale, or the user's `ascii = true`).
	bool ascii = false;
	// THE COMPLETION POPUP'S LOOK (#381): its columns, size, placement and
	// documentation window, borrowed from the registry's settings; and the
	// theme's kind glyphs. Null is the defaults.
	const popup_settings* popup_look = nullptr;
	const kind_glyphs* kinds = nullptr;

	// THE COMPLETION POPUP'S TWO FACTS ABOUT THE SCREEN (#381, ADR-0023 B3,
	// B10). `frame_top` is the screen row of the frame's top row, which is what
	// "the prompt is near the bottom" is a question about; `no_frame_top` when
	// nobody knows it, and then the popup goes above only into rows the frame
	// already owns. `reserve_rows` is the reserve this line already made: that
	// many blank rows above the edit line, kept until the line ends so the
	// popup opening and closing never moves the prompt.
	std::uint16_t frame_top = no_frame_top;
	std::uint16_t reserve_rows = 0;
	// THE SAVE-UNDER (#406): rows directly above the frame's top whose cells
	// the host has read back from the terminal and can restore. A popup that
	// does not fit below opens over them (`layout::popup_over`). 0, the
	// default, is a terminal nobody can read.
	std::uint16_t save_under_rows = 0;
	// Where the popup this one replaces is on the screen (#457).
	popup_stands popup_stood = popup_stands::nowhere;

	// #108's width seam, passed through to every measurement and to the
	// surface, so one policy answers for the layout and the cells alike.
	grapheme::width_policy width{};

	// THE SEMANTIC PROMPT MARKS (#405): record where OSC 133 A, P and B go
	// (`layout::prompt_marks`). False - the default, and every frame a
	// terminal without the integration paints - records nothing.
	bool semantic_marks = false;
	// The A mark's `aid` (the shell's pid in decimal), borrowed into
	// `layout::prompt_marks`. Empty writes none.
	std::string_view mark_aid{};

	// OSC 8 HYPERLINKS (#410): the completion popup links its path
	// candidates to `file://HOST/...` when `links` is set - only by a host
	// writing to a terminal known to read them, with the protocol layer on.
	// `link_host` is borrowed (`gethostname`'s answer).
	bool links = false;
	std::string_view link_host{};
};

// The state's own half of the input, so the loop does not restate it and cannot
// restate it wrongly. The prompt is not in the state - it comes from a provider
// (#94) - so it is the caller's to supply.
[[nodiscard]] inline layout_input input_for(const state& s, std::string_view prompt,
                                            std::string_view continuation = {}) noexcept {
	layout_input in;
	in.prompt = prompt;
	in.continuation = continuation;
	in.buffer = s.buffer.text();
	in.cursor = s.cursor;
	in.marks = &s.marks;
	in.pager = &s.pager;
	in.columns = s.columns;
	in.rows = s.rows;
	// The overlay the state says is current (#270), or none. Borrowed from
	// the decorations like `marks` itself.
	if (const overlay_decoration* const shown = visible_overlay(s); shown != nullptr) {
		in.overlay.text = shown->text;
		in.overlay.anchor = shown->anchor;
		in.overlay.style_id = shown->style_id;
	}
	// AN OPEN PICKER IS EDITED ON THE EDIT LINE (#251): the prompt stays, and
	// what follows it is the QUERY with the query's cursor - so the terminal
	// cursor never leaves the edit line, and the frame arithmetic a resize does
	// (`frame_top_above_cursor`) holds with no picker case in it. The buffer's
	// decorations are about the buffer, not the query, so they are not drawn.
	//
	// UNLESS THE QUERY IS IN THE PANEL (ADR-0023 step 5, `history_up`): then
	// the edit line keeps the buffer, undecorated, and the cursor is the
	// panel's query row's.
	if (s.picker.active) {
		in.picker = &s.picker;
		if (s.picker.options.input_on_line) {
			in.buffer = s.picker.query;
			in.cursor = position::from_byte_offset(s.picker.cursor);
		}
		in.marks = nullptr;
		in.pager = nullptr;
		in.overlay = {};
	}
	return in;
}

// The state's open panels, onto `in`, with their definitions from `defs` (the
// registry's). A panel whose definition is gone is skipped. Allocates nothing.
inline void attach_panels(layout_input& in, const state& s, const panel_registry& defs) noexcept {
	in.picker_definition = s.picker.active ? defs.find(s.picker.definition) : nullptr;
	in.panel_count = 0;
	for (const panel_slot_state& slot : s.panels.open) {
		const panel_definition* def = defs.find(slot.definition);
		if (def == nullptr || in.panel_count >= in.panels.size())
			continue;
		in.panels[in.panel_count++] =
			layout_input::panel_input{def, &slot, &s.panels.window_of(slot), slot.focused};
	}
}

// THE COMPLETION POPUP'S PANEL (#381): a definition, a window and a slot that
// `lay_out` fills from the pager every paint, kept in the layout so their
// storage is reused and a warm keystroke allocates nothing. A function of the
// input like every other field, so it never makes two layouts differ.
struct popup_scratch {
	panel_definition definition;
	panel_window window;
	panel_slot_state slot;
	// The documentation window's (`popup = { doc = { enabled = true } }`).
	panel_definition doc_definition;
	panel_window doc_window;
	panel_slot_state doc_slot;
	// The popup's padding as its chrome gives it, before the scrollbar takes
	// a cell of the right one.
	std::array<std::uint8_t, 4> padding{};
	// The `columns` as a row template (#414), when the look sets none: made
	// when the columns it came from change, into storage the layout keeps.
	row_template derived;
	std::array<popup_column, popup_settings::most_columns> derived_from{};
	std::uint8_t derived_count = 0;
	friend bool operator==(const popup_scratch&, const popup_scratch&) noexcept { return true; }
};

// THE PICKER'S PANEL INPUT (#381 step 4): its rows as a panel window and its
// selection as a slot, filled from `picker_state` every paint into storage the
// layout keeps, the popup's way. At most a window of rows, so a warm Ctrl-R
// keystroke copies a screenful into strings that already hold one.
struct picker_scratch {
	panel_window window;
	panel_slot_state slot;
	// The `picker_state::answer` the window holds a copy of; 0 for none.
	std::uint64_t answer = 0;
	// THE HISTORY PANEL'S FULL LOOK (ADR-0023 step 5): the definition its
	// options make (`make_history_panel`), rebuilt only when they or the base
	// change; and which answer, view and selection the window was filled
	// from in that look, so a warm repaint copies nothing.
	panel_definition definition;
	panel_options built_for;
	// The row template the definition was built from (#414): `built_for`'s
	// `effective_row`, which the rows are filled by.
	row_template row;
	const panel_definition* built_from = nullptr;
	bool built = false;
	std::uint64_t full_answer = 0;
	std::uint16_t full_view = 0;
	std::size_t full_selected = 0;
	tl::small_string format;   // a formatter's output, reused
	tl::small_string piece;    // and a part of one
	friend bool operator==(const picker_scratch&, const picker_scratch&) noexcept { return true; }
};

// A laid-out picture: the surface the blitter paints, and the geometry that
// produced it.
//
// The geometry is beside the surface rather than inside it because #112's
// surface is deliberately not a layout engine - it is a grid of cells, and a
// content row count means nothing to the differ. It is here because a caller
// that wants to know whether it is looking at all of the buffer should not have
// to lay it out again to find out.
struct layout {
	// Exactly what goes on screen: `columns` wide, and as tall as the content
	// needs up to the terminal's height. NOT the full terminal when the content
	// is shorter - the surface's origin is wherever the terminal's cursor
	// happened to be (F-39 scrolls output above it), so claiming rows the edit
	// line does not use would blank output that is not ours.
	surface screen;

	// Rows the content needs at this width, before the view is applied.
	std::uint16_t content_rows = 0;

	// The first content row `screen` shows. Zero unless the content is taller
	// than the terminal.
	std::uint16_t first_visible_row = 0;

	// Where the cursor is in CONTENT coordinates. `screen.cursor()` carries the
	// same place in screen coordinates, which is what the blitter uses; this is
	// what a caller reasoning about the buffer wants.
	std::uint16_t cursor_row = 0;
	std::uint16_t cursor_column = 0;

	// Rows at the BOTTOM of `screen` that belong to the pager rather than to
	// the edit line (#138). Zero when no pager is showing, which is what keeps
	// every reader that predates it correct.
	std::uint16_t pager_rows = 0;

	// Rows at the TOP of `screen` that belong to `above` panels (ADR-0023):
	// the edit line is painted under them. Zero with none open.
	std::uint16_t above_rows = 0;

	// The blank reserve rows at the top of `screen` (#381), part of
	// `above_rows`: the input's reserve, grown when the popup needed one. The
	// caller hands it back as `reserve_rows` for the rest of the line.
	std::uint16_t reserve_rows = 0;

	// Where the completion popup went, in `screen` coordinates; empty when
	// none shows. And its documentation window, beside it.
	rect popup_rect{};
	rect doc_rect{};
	// The popup went OVER the output above the frame (#406): it is not in
	// `screen`. Its picture is `panels[popup_slot]`, its columns are
	// `popup_rect`'s, and its bottom row is the screen row above the frame's.
	bool popup_over = false;
	popup_stands popup_stood = popup_stands::nowhere;
	std::uint8_t popup_slot = 0;
	// The completion list hides text from the cursor on: the popup lies over it,
	// or the menu left no rows for its end. False with no list open.
	bool rest_hidden = false;

	// Where the semantic prompt marks go, in `screen` coordinates (#405):
	// empty unless `layout_input::semantic_marks` asked. A mark the view
	// scrolled away is not here.
	semantic_marks prompt_marks;

	// EACH PANEL'S OWN PICTURE (A-6, decision 6; ADR-0023), as it was rendered
	// before being composited into `screen`, and the rect it went to. The
	// pager's or the picker's is slot 0 when either shows. Slots past
	// `panel_count` are always empty. They are here so that a reused layout
	// (#293) reuses these cells too; they are a function of the input like
	// every other field, so they take part in `operator==` without changing
	// what equal means.
	std::array<surface, panel_set::most> panels{};
	std::array<rect, panel_set::most> panel_rects{};
	std::uint8_t panel_count = 0;
	// Whether slot 0 is the pager's or the picker's band.
	bool page_shown = false;

	// THE PAGER'S PICTURE, by its old name (ADR-0023 step 2's compatibility
	// accessor): the pager's or the picker's surface, or an empty one.
	[[nodiscard]] const surface& page() const noexcept {
		static const surface none;
		return page_shown ? panels[0] : none;
	}

	// Rows of `screen` the edit line has: everything the bands did not take.
	[[nodiscard]] std::uint16_t edit_rows() const noexcept {
		return static_cast<std::uint16_t>(screen.rows() - pager_rows - above_rows);
	}

	// Which lines of the buffer have their right prompt on the screen, and where the
	// first line's and a later one's ends: `layout_input::right_rows`' fields.
	std::uint32_t right_rows = 0;
	std::array<std::uint16_t, 2> right_ends{};

	// True when the view is a window rather than the whole content.
	[[nodiscard]] bool scrolled() const noexcept { return content_rows > edit_rows(); }

	// The popup's and the picker's scratch, deliberately left out of `swap`:
	// each of the two buffers keeps its own storage.
	popup_scratch popup;
	picker_scratch picker;

	friend bool operator==(const layout&, const layout&) noexcept = default;

	// The double buffer's swap (#293), field by field and only over the panel
	// slots either picture used: the slots past both counts are empty in both,
	// so trading them would move storage for nothing, and a repaint with no
	// panel open pays for the screen alone - what it paid before ADR-0023.
	friend void swap(layout& a, layout& b) noexcept {
		using std::swap;
		swap(a.screen, b.screen);
		swap(a.content_rows, b.content_rows);
		swap(a.first_visible_row, b.first_visible_row);
		swap(a.cursor_row, b.cursor_row);
		swap(a.cursor_column, b.cursor_column);
		swap(a.pager_rows, b.pager_rows);
		swap(a.above_rows, b.above_rows);
		swap(a.reserve_rows, b.reserve_rows);
		swap(a.popup_rect, b.popup_rect);
		swap(a.doc_rect, b.doc_rect);
		swap(a.prompt_marks, b.prompt_marks);
		swap(a.popup_over, b.popup_over);
		swap(a.popup_stood, b.popup_stood);
		swap(a.popup_slot, b.popup_slot);
		swap(a.rest_hidden, b.rest_hidden);
		swap(a.right_rows, b.right_rows);
		swap(a.right_ends, b.right_ends);
		const std::uint8_t used = a.panel_count > b.panel_count ? a.panel_count : b.panel_count;
		for (std::uint8_t i = 0; i < used; ++i) {
			swap(a.panels[i], b.panels[i]);
			swap(a.panel_rects[i], b.panel_rects[i]);
		}
		swap(a.panel_count, b.panel_count);
		swap(a.page_shown, b.page_shown);
	}
};

// The function. Interns into `pool` - the one pool both surfaces of a diff
// share (#112) - and touches nothing else.
[[nodiscard]] layout lay_out(cluster_pool& pool, const layout_input& in);

// The same function, writing into a layout the caller keeps (#293). Every
// field of `reuse` is overwritten: afterwards it equals `lay_out(pool, in)`
// whatever it held before, so this is still layout-as-value - nothing it held
// is read, only its surfaces' capacity is kept. A caller that lays out into the
// same object every repaint (the loop double-buffers two of them) reaches the
// heap only when a frame is larger than any before it.
void lay_out(cluster_pool& pool, const layout_input& in, layout& reuse);

// F-38, and it is deliberately this thin: a resize is the same content laid out
// at the new size, and there is nothing to reflow because there was nothing
// carried. The caller then PAINTS rather than updates - #112's `update` refuses
// two surfaces of different sizes, because diffing two grids of different
// shapes would be inventing half an answer.
[[nodiscard]] layout reflow(cluster_pool& pool, layout_input in, const resize_event& to);

// Whether `update(previous, desired)` is meaningful between these two, or the
// caller owes a `paint`. F-37's "full repaint only on resize or explicit
// request", asked as a question rather than remembered as a flag.
[[nodiscard]] inline bool can_diff(const layout& previous, const layout& desired) noexcept {
	return previous.screen.columns() == desired.screen.columns()
	    && previous.screen.rows() == desired.screen.rows();
}

} // namespace lesh::leshper
