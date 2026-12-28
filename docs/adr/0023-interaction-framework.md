# ADR-0023: The interaction framework - panels on Neovim's floating-window model

**Status:** Accepted (owner, 2026-12-21)
**Date:** 2026-12-21

Issue #381 (epic). Owner decisions and ordering are in its comments. Builds on
#138 (the pager), #251 (the picker), #270 (the overlay), #293 (the
allocation-free repaint), ADR-0008 (the token ABI) and ADR-0013 (the Lua rules).

## Context

lesh has three widgets that draw something other than the edit line, and
each is its own code path:

- **The pager** (`src/leshper/pager.*`, #138). The completion grid. It renders
  into a surface of its own and `lay_out` copies that surface under the edit
  line (layout.h decision 6). Its rows come off `pager_row_budget` (half the
  screen, never the last row). Its keymap layer is `pager`, which is not
  opaque: an unbound printable runs `default_action` and edits the buffer.
- **The picker** (`picker_state`, `render_picker`, #251). Ctrl-R and `zi`. One
  column and a header row, with the query on the EDIT LINE. `input_for` swaps
  the buffer for the query, so the terminal cursor never leaves the edit line.
  The host answers `want_picker` with a window of rows. The `picker` layer is
  opaque.
- **The overlay** (`lesh_emit_overlay`, #270). A bordered box of up to eight
  rows, emitted by a reactor as a decoration, with no focus and no keys. It is
  placed by `place_overlay` (layout.cpp): below the anchor if the whole box
  fits on the screen, else above if every row is already the frame's, else
  nothing.

The fixed constraints all three already obey:

- **The frame owns only the rows from its origin down.** The blitter
  (blit.h) moves relatively, with no CUP. The frame's origin is wherever the
  cursor was, and every row above it is scrollback that belongs to someone
  else. A frame grows by `\n`, which scrolls the terminal when the frame is at
  its bottom (#231).
- **A repaint allocates nothing once warm** (#293). `event_loop` double-buffers
  `_previous`/`_next`, and `layout::page` keeps the pager's cells.
  `AllocationTest.AWarmLoopRepaintAllocatesNothing` asserts zero.
- **Layout is a value** (F-37). Nothing placed is remembered. A resize is the
  same function at the new size.
- **`state` holds what a turn writes and compares it** (N-3). Host snapshots
  (picker rows, the walk index) stay out of `operator==`.

#381 asks for one primitive for completion, history, directory jumps and
plugins, modelled on Neovim's `nvim_open_win`. It must support three
placements, styled from the theme, and Lua must reach it through the same
ABI the built-ins use (#93).

The owner's concrete target is lesh's history panel laid out the way atuin
v18's inline Up panel looks, configured from init.lua. Typing `c` and pressing
Up opens it. It has these parts:

- About 35 rows below the prompt, with no alt screen.
- A header with the name and version, plus key hints generated from the
  bindings (`<esc>: exit, <tab>: edit, <enter>: run, <ctrl-o>: inspect`).
- `Search | Inspect` tabs. Inspect shows stats for the selected command.
- Rows with duration (coloured by value), age (`3d ago`) and command columns,
  with the matched text highlighted.
- A reversed layout: newest at the bottom, next to the input, with a `>`
  marker. Quick-pick numbers 1-9 on the nearest rows (Alt-1..9).
- A footer with a filter-mode indicator (`[ GLOBAL ]`) and the query input
  line, prefilled with `c`.

Two more owner targets shape the design. The first is a completion popup at
the word being completed, in the look of nvim-cmp/blink. The second, the end
goal, is a small Lua TUI framework on the Elm architecture, in the style of
Bubble Tea, behind the one function `lesh.ui.open{ placement, view, init?,
update? }`.

The owner's priority sets the order: the built-ins first, in C++ and
configured by options, then the Lua door (after #316), then the Elm loop. The
core must be shaped now so the last two sit on it without rework.

### Prior art

- **Neovim `nvim_open_win`** (`:h api-win_config`): `relative`
  (editor/win/cursor/mouse), `anchor` NW/NE/SW/SE, `row`/`col`,
  `width`/`height`, `border` (none/single/double/rounded/solid/shadow or eight
  custom characters), `title`/`footer` with a position, `zindex` (default 50;
  the built-in popup menu uses 100 and the cmdline 200), `focusable`,
  `style="minimal"`. The `winhighlight` option remaps highlight groups for each
  window. Window config is data; the buffer (content) is separate.
  **nvim-cmp** opens two floats (menu and documentation), with
  `window.completion = cmp.config.window.bordered()`, and flips the menu above
  the cursor when there is no room below. **telescope** composes three floats
  (prompt, results, preview) from a layout strategy, with
  `sorting_strategy = "ascending"` and `prompt_position` deciding which end the
  input sits at.
  **blink.cmp** (the owner's reference look) draws the menu with no border
  over a `Pmenu` background, with the label column aligned under the start of
  the word being completed. It has a narrow kind column and highlights only
  the fuzzy-matched characters.
- **fish's pager** (`src/pager.rs`): below the command line, multi-column,
  descriptions in parentheses, "…and N more rows". fish 4 reuses it for Ctrl-R,
  the precedent #137 followed.
- **zsh `complist` / `menu-select`** (zshmodules(1)): the menu has its own
  keymap, `menuselect`, which is the precedent for one keymap layer per panel.
  Also `list-colors` and `group-name` zstyles, `LISTPROMPT`, and
  interactive-mode filtering.
- **atuin**: `inline_height` (0 = full screen on the alt screen), `invert`,
  `style = compact|full`, `show_preview`, `show_tabs`, `show_help`, filter modes
  global/host/session/directory/workspace, and `enter_accept`. Its inline
  viewport is ratatui's `Viewport::Inline(h)`: it prints newlines to reserve h
  rows at the cursor (scrolling the terminal if needed), draws only there, and
  clears them on exit.
- **fzf** `--height[=~]N[%]`, `--min-height`, `--layout=default|reverse|reverse-list`:
  the same reservation as atuin. `default` puts the input at the bottom and the
  list above it, and `reverse` the input at the top. `~N` shrinks to the
  content.
- **cpp-tui** (#381 comment). From it we borrow API shapes: `Rect`
  contains/intersect with a push/pop clip stack, event routing topmost first
  where the first handler that returns true consumes the event, a theme as a
  role struct with a fallback per colour, min/max/fixed per axis with
  "min wins over max", `Stack` for overlays, and named event predicates. Its
  memory model we avoid: per-cell `std::string`, per-frame vectors,
  `std::function`/`shared_ptr` in render, global focus statics, iostream,
  threads, the alt screen.

## Decision

**One primitive, the PANEL: a window config (data) over a content component
(data), placed by `lay_out`, rendered into a surface of its own, composited
with a clip stack, and driven by a keymap layer of its own.** The pager, the
picker, Up-search, `zi` and the overlay become panel clients. No widget keeps
its own paint path.

### 1. The model

**Window config is data**, stored on the editor's registry beside the keymaps.
It is environment (ADR-0008, #118), not state. A config is defined once at
config time, under a name, and gets an id. Its fields, named after
`nvim_open_win` where Neovim has one:

| Field | Values | Notes |
|---|---|---|
| `placement` | `below` \| `above` \| `float` | The three owner placements. |
| `relative` | `cursor` \| `word_start` \| `line` \| `prompt` | Only for `float`. What `row`/`col` are offsets from. `word_start` is the first cell of the span an accept replaces (the pager's `replace_from`), so a completion popup lines its labels up under the word being completed, as nvim-cmp and blink do. Like the overlay's anchor, it is a buffer offset resolved by the layout walk, never a stored column. |
| `anchor` | `NW` \| `NE` \| `SW` \| `SE` | Only for `float`. Which corner sits on the anchor point. |
| `row`, `col` | signed cells | Offset from the anchor point. |
| `height`, `min_height`, `max_height` | cells, or a fraction of the screen | A size constraint on any placement (owner). Min wins over max. `height` fixes both. |
| `width`, `min_width`, `max_width` | the same | `below`/`above` default to the full width. |
| `shrink` | bool | fzf's `~`: as tall as the content, up to the constraint. Default true. |
| `border`, `padding`, `marker`, `shadow` | chrome fields | Override the theme's chrome for this panel (see Theme). |
| `title`, `footer` | slots (below) | Drawn in the border, or as rows when `border = none`. |
| `zindex` | integer | Floats only. Defaults: overlay 50, completion 100. |
| `focusable` | bool | Whether it can take the keymap layer (the overlay cannot). |
| `keys` | keymap name | The panel's layer. |
| `modal` | bool | An opaque layer: unbound keys are swallowed. Otherwise they fall through. |
| `styles` | role -> style name | `winhighlight`: remaps this panel's pens. |
| `transient` | bool | Erased before an accepted line runs (default true). |

**Content components** are a closed set, chosen per view:

- **list**: rows of one or more **columns**. Each column has a width rule
  (fixed, min/max, or flex), an alignment and a **formatter**. A row carries
  a group (the pager's #371 headers), up to N cells (bytes plus a style id),
  match spans per cell, and an optional description column. **Match spans are
  half-open byte ranges** (`picker_span`'s shape, a run of one shared vector
  per window), snapped to cluster boundaries at fill time. A substring match is
  one span. A fuzzy match is one span per matched character, so only the
  matched letters are highlighted. The renderer walks them with a
  forward-only cursor, as it walks decorations, and adjacent spans merge.
  Options:
  `layout = top|bottom` (`bottom` is atuin's and fzf's reversed list: row 0
  sits next to the input), `marker` (the `>` glyph, empty for the reverse-video
  bar), `numbers` (quick-pick labels 1..9 on the rows nearest the input),
  `multi_column` (the pager's row-major grid; this is the pager), and
  `preview` (a second region of the panel showing a text component for the
  selected row).
- **text**: wrapped or clipped lines with style runs. This covers the overlay,
  Inspect, documentation and preview.
- **input**: one query line, edited through the picker's existing edit ops
  (`LESH_PICKER_INSERT`..`CURSOR_RIGHT`, generalised). It sits either **on the
  edit line**, which is Ctrl-R's shape and the default for the history picker,
  or **inside the panel** at its top or bottom (atuin's). When the input is
  inside a panel, the surface cursor is in the panel. The blitter and
  `frame_top_above_cursor` already read the cursor from the surface, so this
  needs no new frame arithmetic. The opening line's text is handed in as the
  initial query (Up with `c` opens with `c`).

- **box**: a container. It lays its children out vertically or horizontally,
  with min/max/fixed/flex per axis (cpp-tui's multi-pass clamp, min wins over
  max), an optional border and title, and a `stack` mode for layering. It is
  what composes a list with a preview, or a header, a list and an input.

**Components are data: a tree stored as a flat node array.** Each node is a
kind, its options, a parent index and a child range, held in storage the panel
reuses. A definition's content is such a tree, and so is what a `view`
function returns in the Elm loop (section 9). The renderers read nodes, never
callbacks, so the same tree can come from a built-in definition, from the ABI,
or from Lua.

**Opening is an action with an option set.** A definition holds defaults,
and an action that opens it carries a typed set of overrides (section 6). The
open copies the merged options into the panel's state slot, so later keys
read one struct. This is how one history panel serves both Ctrl-R and Up.

A panel has one or more **views** (atuin's tabs). Each view is one component
tree plus a source. `state` holds the active view. The tab strip is a header
slot.

**Slots.** The header and footer each have left/centre/right slots. A slot is a
literal, the source's label (the host's words for the filter: `GLOBAL`,
`session`), the tab strip, `N/T`, or **key hints**. Hints are derived from the
panel's keymap: every entry whose action has a hint label, rendered as
`<key>: label`. They are derived once, when the keymap or the panel definition
changes (config-time), and stored on the definition. Paint does not walk the
keymap.

**Formatters and per-value style.** Built-in column formatters are written in
C: `text`, `duration` (ms to `1.2s`), `age` (`3d ago`), `count` and `path`.
Each can take a **theme scale**: thresholds that map a value to a style role
(`panel.scale.1`..`.5`, green to red). The formatter runs when the window is
FILLED, not when it is painted: a cell is bytes plus a style id by the time
`lay_out` sees it. A Lua formatter is the escape hatch. It runs at fill time
under the per-keystroke cost class, once per visible row, so a 35-row panel
makes at most 35 calls per keystroke.

**The theme owns panel chrome, not only colours** (owner). It has two halves,
both data in `src/leshper/theme.h` and both free of shell vocabulary:

- **Pens.** New rows in `default_theme`, the existing name-to-pen table, so
  they are interned ids like `command.builtin`. They are overridden through
  the existing doors (`lesh.theme.set`, `LESH_COLOR_*`, #216) with no new
  mechanism. The roles are:
  - `panel` (the background);
  - `panel.border` and `panel.border.focus`;
  - `panel.title` and `panel.footer`;
  - `panel.header`, `panel.hint`, `panel.mode`;
  - `panel.tab` and `panel.tab.active`;
  - `panel.selection`, `panel.marker`, `panel.match`, `panel.number`;
  - `panel.kind.<kind>` (`command`, `file`, `directory`, `option`, `variable`,
    `branch`, ...);
  - `panel.detail` (dim, right-aligned detail);
  - `panel.doc` and `panel.doc.border`;
  - `panel.scrollbar` and `panel.scrollbar.thumb`;
  - `panel.shadow`;
  - `panel.scale.1`..`panel.scale.5`.

  Each role falls back to its parent (`panel.border.focus` ->
  `panel.border` -> `panel`), as cpp-tui's `Color::resolve(fallback)` does, so
  a theme that sets only `panel` is complete. The existing `overlay` row, whose
  border `layout.cpp` derives by dimming, and the pager's and picker's
  hard-coded `pager_pens`/`picker_pens` become aliases of these roles, so no
  theme a user wrote breaks.

  **Panels take their colours from the shell's theme** (owner, B11). Two
  rules make that true.

  First, **a panel role that has a meaning lesh already themes is an ALIAS of
  that role**, not a pen of its own. The alias is resolved by name when
  `style_table::sync` runs, so a user theme that recolours `keyword` recolours
  the option kind and the mode label with it:

  | Panel role | Default: alias of | Default colour |
  |---|---|---|
  | `panel.kind.command` | `command.builtin` | palette 2 |
  | `panel.kind.variable` | `expansion.parameter` | palette 6 |
  | `panel.kind.option`, `panel.mode` | `keyword` | palette 5 |
  | `panel.kind.file`, `.directory`, `.executable`, `.symlink` | `path.file`, `path.directory`, `path.executable`, `path.link` (owner amendment, below) | none / palette 4 / 2 / 6, bold as ls's `di`/`ex`/`ln` defaults |
  | `panel.scale.1` / `.3` / `.5` | `command.builtin` / `string.single` / `command.unknown` | palette 2 / 3 / 1 |
  | `panel.match` | none: bold + underline, today's picker pen | no colour |

  **The quiet roles are not `comment`** (amended in step 3). `panel.border`,
  `panel.detail`, `panel.hint`, `panel.number`, `panel.header`, `panel.footer`
  and `panel.scrollbar` were first aliases of `comment`. `comment` is palette 8,
  which is also the `panel` background below, so those roles drew text the
  colour of the band they sat on: invisible. Each is now a pen of its own, the
  default foreground with the `dim` attribute. Dim is an attribute, so it reads
  wherever the background does and survives `NO_COLOR`. A user theme still
  overrides each role by name.

  **File kinds do not default to `LS_COLORS`** (owner amendment,
  2026-12-21). The theme gains the roles `path.directory`, `path.file`,
  `path.executable` and `path.link`, and the panel's file kinds alias them.
  `LS_COLORS` becomes the opt-in (`colors = "ls"`). Until that option lands,
  the below-the-line completion menu keeps today's `colors` behaviour, so step
  2's grids do not move; making the highlighter paint a typed path argument
  with the `path.*` roles is a separate follow-up.

  Second, **the two pens with no existing role use ANSI palette slots**, which
  every terminal colour scheme defines, so a panel follows the terminal's
  scheme without asking the terminal anything (no OSC 11, #97 kept):
  - `panel` (the background) is **palette 8** (bright black) behind the
    default foreground. Schemes make slot 8 a grey that differs from the
    background in both dark and light variants, because it is where they put
    comments and the autosuggestion (`suggestion` already uses it). Palette 0
    was rejected: on a light scheme it is black under a dark default
    foreground, which is unreadable. Where a scheme makes slot 8 equal to its
    background (Solarized Dark's `base03`), the band vanishes and the panel
    reads as unbackgrounded. That degrades harmlessly.
  - `panel.selection` is **reverse video** over the panel pen: an attribute,
    not a colour. The band is then the terminal's own foreground colour,
    under slot-8 text, full width. It reads on every scheme, and it is the
    one pen that survives `NO_COLOR`.

  A user lesh theme (`lesh.theme.set`, `LESH_COLOR_*`) overrides any of these,
  aliases included. A panel's own `styles` map overrides that. There are no
  hard-coded 256-colour or truecolour values in the default.

  **Degradation.**
  - **`NO_COLOR`, or a `TERM` of `dumb`/unset.** The blitter is `monochrome`
    (`blit.cpp`'s `resolved` drops every fg and bg) and keeps attributes. A
    panel loses its background and its colours and keeps everything that
    carries meaning: the reverse-video selection, the bold-underline match,
    the kind letters, the border glyphs and the `>` marker. That is why the
    selection and the match are attributes and not colours.
  - **8-colour terminals.** lesh has no 8-colour tier. #97's floor is 256,
    and `color_depth` is monochrome, 256 or truecolour. Palette indices are
    emitted as `38;5;n`/`48;5;n`. The default uses only slots 1-8, and most
    terminals that show 8 colours accept `38;5;n` for n < 16. On one that
    accepts only `30-37`, the colours are lost but the attributes remain,
    which is the `NO_COLOR` picture.

  Follow-up, not decided here: the blitter could emit indices 0-15 as the
  legacy `30-37`/`90-97` (and `40-47`/`100-107`) codes, which every colour
  terminal accepts. That would close the 8-colour gap for the whole editor,
  not only for panels.
- **Chrome.** A new `panel_chrome` struct beside `default_theme`, holding the
  non-colour half:
  - the border style (`none` \| `single` \| `rounded` \| `double` \| `heavy` \|
    custom), as eight corner/edge glyphs plus the four junction glyphs a box
    needs where a title, a tab strip or the doc box meets the frame;
  - title and footer alignment;
  - padding (top, right, bottom, left);
  - the scrollbar track and thumb glyphs, and whether a scrollbar is shown;
  - the selection marker glyph (`>`, or empty for the reverse-video bar);
  - the shadow (off, or a one-cell offset painted with `panel.shadow`).

  **The kind glyphs are the theme's, not a panel's** (owner, 2026-12-21).
  One table, `kind_glyphs` in `src/leshper/theme.h` beside the pens, held on
  the registry and read by every row that shows a kind: the completion popup
  now, and the below menu, the history and directory panels, `ls` and the
  prompt as they take it. It is a preset (`letters`, the default, or `nerd`)
  plus per-kind overrides, set with `lesh.theme.kinds("nerd")` or
  `lesh.theme.kinds{ preset = ..., dir = "D" }` through
  `lesh_theme_kind_set`. It is a function of its own and not a key of
  `lesh.theme.set`, because `set` maps slots to styles and a glyph is not a
  style, and because it is a registry of its own with its own reload undo
  (ADR-0024 section 6). A kind's colour stays the `panel.kind.<kind>` role.
  A preset glyph's ASCII fallback is its letter; an override's is itself
  when it is ASCII and the letter otherwise. `panel_chrome` no longer holds
  kind glyphs.

  **Every glyph is a pair, Unicode and ASCII** (`╭`/`+`, `│`/`|`, `▐`/`#`, a
  nerd-font kind icon/a letter). The host picks the set once from the locale
  (a non-UTF-8 `LC_CTYPE` gets ASCII) or from the user's `ascii = true`, never by
  asking the terminal (#97). The overlay's ASCII-only logo (#270) already
  follows this rule. Chrome is set through `lesh.theme.set{ chrome = { border =
  "rounded", padding = { 0, 1 }, ... } }`, one crossing that writes the struct.

**Per-panel overrides sit on top of the theme**, Neovim's border +
`winhighlight` model. A panel definition may carry its own chrome fields
(`border`, `padding`, `marker`, `shadow`, ...), which replace the theme's for
that panel only, and a `styles` map from role to style name (for example
`panel.selection -> my.selection`). Both are resolved when the definition is
written, not at paint. Paint reads one resolved chrome and one pen per role.

### 2. Where it lives

**`src/leshper` (the editor, pure)** owns:

- the config and component types;
- `place_panels` (placement, size constraints, flip/shrink);
- the component renderers (box, list, text, input) into a panel's own surface (A-6);
- the clip stack and z-order compositing in `lay_out`;
- the panel actions (`panel_move`, `panel_accept`, `panel_pick`,
  `panel_view`, `panel_cycle_filter`, `panel_close`, `panel_edit`);
- the generalised `want_panel` effect.

It names no history, no `$PATH`, no Lua. It links only `lesh_substrate`, so the
`Leshper*` iteration loop stays valid for the core (CLAUDE.md, "Editor-only
changes").

**`src/ui` (the host)** owns:

- the providers: the history picker index (#251/#378), the directory store,
  the completer (#308's registry later), and Lua providers;
- answering `want_panel` with a window of rows;
- formatters that need host facts (age needs `now`);
- the built-in panel definitions (`completion`, `history`, `directories`,
  `overlay`, `suggestions`) and the option sets of the actions that open them,
  registered through the ABI like any extension's.

**In `state`, compared by N-3**, the input half: for each open panel its
definition id, active view, filter index, selection, scroll hint, query and
query cursor, `open` and `focused`. **The pager's candidates stay compared**,
for #138's reason: completion is synchronous and written by the turn.

**In `state`, not compared**: the host-filled row window (cells, spans, label,
`first`, `total`). This is `picker_state`'s existing split. Rows are reused in
place and never rebuilt, so a refill allocates nothing once warm.

**Borrowed per paint** through `layout_input`, never stored: the theme, the
file palette (#229's rule), and the panel definitions (by pointer into the
registry). `layout_input` gets a fixed array of up to **four** panel views.
Four covers completion, its documentation float, the overlay and one plugin
panel. A fifth open request is refused with `LESH_ERR_REFUSED` instead of
growing a vector per paint.

**In `layout`**: one kept surface per panel slot (`surface panels[4]`), which
replaces today's single `page`. The rects are derived. They are kept beside
the surfaces only so that `operator==` and the next diff see them.

### 3. Rendering inline in scrollback

No alt screen, ever. Every placement is a statement about rows the frame
owns:

- **below**: today's pager rule, generalised. The panel's rows come off the
  terminal height BEFORE the edit view is windowed, so the edit line is never
  pushed off the screen. The size constraint replaces `pager_row_budget`, whose
  half-screen rule stays as the default `max_height = 0.5`. The frame grows
  with `\n`, and at the bottom of the screen that scrolls the conversation up.
  A 35-row history panel on a 30-row terminal is clamped to `rows - edit_rows`.
- **above**: the panel takes the frame's TOP rows and the edit line moves down
  under it. The rows the move needs are created with `\n`, as for `below`. At
  the bottom of the screen (the usual case once there is output) the scroll
  pushes the conversation up and the prompt stays on the bottom row with the
  panel above it, which is atuin's look. Where there is empty screen below, the
  prompt visibly moves down by the panel's height. That is the price of
  owning no row above the origin. On close, either the frame shrinks and the
  edit line returns to the frame's origin row, or the rows are kept until the
  line ends (question B10). The panel never paints above the frame's origin;
  rows of scrollback are not ours.
- **float**: `place_overlay`'s rule, generalised by anchor and constraint. The
  candidate positions are tried in order:
  1. the requested anchor, which may grow the frame downward;
  2. the same size, flipped vertically, into rows the frame already owns;
  3. shrunk toward `min_height` in the requested direction;
  4. shrunk in the flipped direction;
  5. not shown.

  A float is never a reason to scroll (#232: an enhancement, never an
  obligation), except by the downward growth `below` already does.
  Horizontally it shifts left to stay on screen, as the overlay does.

  **A float that opens ABOVE the line needs rows above the line, and on a
  one-line prompt the frame owns none.** The anchor is on the frame's row 0, and
  everything above that is scrollback. VS Code's popup opens above because an
  editor owns the whole window. Here, above needs one of two things:
  - **rows the frame already owns** above the anchor: a multi-line buffer, or a
    reserve from earlier in the same line;
  - **a reserve made the `above` way**: the frame grows by the popup's height
    and the edit line is repainted that many rows lower. At the bottom of the
    screen, which is where the prompt sits once there is output, the growth is
    a scroll, so the prompt stays on its row and the popup appears above it
    with no visible jump. Mid-screen, the prompt would visibly move down, and
    there the rule falls back to below.

  The reserve is made **once per line**, not per popup. Once made, those rows
  stay the frame's until the line ends, so the popup opening and closing word
  after word never moves the prompt. When the line is accepted or cancelled,
  the accepted line is repainted at the frame's top row and the reserve is
  erased. This is the same final repaint a transient prompt makes, so no blank
  rows are left in scrollback. The resulting placement rule for the completion
  popup is "above when the prompt is within the popup's height of the screen
  bottom or rows above are already owned, else below", and it also covers
  VS Code's "flip below near the screen top" (question B3).

**Resize**: nothing is remembered, so a resize is `lay_out` at the new size,
and the panel's rect, flip and clamp are re-derived. A selection that would
leave the window is revealed again (`pager_reveal`'s rule). The frame-top
arithmetic stays as it is (#185, `assume_reflow`). Panel rows are hard rows,
not soft-wrapped, so a reflowing terminal moves them only by whole rows, which
`frame_top_above_cursor` already counts.

**Clipping: a clip stack** in the paint context, a fixed-depth array (8) of
rects with push/pop/intersect, cpp-tui's shape without its allocation. The
frame rect is at the bottom of the stack. A band panel (`below`, `above`) is
clipped to its band, which by construction excludes the edit rows. A float is
clipped to the frame rect only, so it is the one kind that may cover edit
cells, and that is the point of a float. A component never writes outside the
rect it was handed. `surface::write` already clips at the right edge; the clip
stack adds the other three edges.

**Z-order**: bands don't overlap: they own disjoint rows, stacked in open
order (the focused band nearest the edit line). Floats are composited after
the bands in ascending `zindex`, with ties broken by open order (later on
top), Neovim's rule. Only the focused panel's border uses
`panel.border.focus`.

**The zero-allocation repaint rule, extended**: a warm repaint with any
combination of open panels allocates nothing. This holds because:

- panel surfaces are kept in `layout` and double-buffered with it;
- the rows are filled into reused storage;
- formatters run at fill time, not paint time;
- `layout_input`'s panel array is fixed;
- the clip stack is fixed;
- hints are precomputed.

`AllocationTest` gets one case per placement and one with three panels open.
The heap is reached only when a frame is larger than any before it, #293's
existing licence.

### 4. Input

**Key layers are the existing keymap stack.** Opening a focusable panel pushes
its `keys` keymap onto `keymap_stack`. Closing it pops. One dispatch system,
no second one (CONTEXT.md, **Keymap**). A panel's keymap is an ordinary named
keymap, created and bound with `lesh_keymap_*` / `lesh.keymap`, so
`bind` and `lesh.keymap.set` reach it unchanged. The existing
`pager` keymap becomes the `completion` panel's layer, unrenamed, and
`picker` stays `zi`'s; the `history` panel's layer starts as a copy of it.

**Focus**: at most one panel is focused, the topmost focusable one opened.
State records which. Unfocused panels (the overlay, a documentation float)
have no layer and take no key. When the focused panel closes, focus returns
to the next focusable open panel, or to the line. There is no focus cycling
key in v1.

**Fall-through** is the keymap's existing `opaque` + `default_action` pair,
set from `modal`. A non-modal panel (completion) lets unbound printables edit
the buffer and re-trigger the provider (#230's behaviour). A modal one
(history) swallows unbound keys. A non-modal panel keeps Enter and Tab
meaning what they mean on the line unless its layer binds them (the overlay's
#270 rule).

**Triggers**, each an action, so each is a binding:

- **Tab**: `complete_word`, as today. Completion's default (owner).
- **A bound key**: an action that opens a panel with its option set
  (`history_search` on Ctrl-R, `history_up` on Up when opted in), or
  `panel_open:<name>` with the definition's defaults.
- **As-you-type**: a reactor on `LESH_EVENT_BUFFER_CHANGED` that opens or
  refreshes a non-modal float. It is off by default and enabled by
  `lesh.complete{ auto = true }` (owner). Its provider runs on the reactor's
  fiber (async, superseded by the next keystroke under the generation rule).
  The float shows the previous answer until the new one lands, and the
  keystroke never waits for it. *Completion's popup was built differently
  (#453): a pause of the loop and the one completion query, no reactor. See
  "Built: as you type" under B6.*

**Quick pick**: `panel_pick` with a count. Alt-1..9 is bound only in the
panel's layer, so it shadows emacs's `digit-argument` only while that panel is
focused (question B12).

**Mouse**: out of v1. It needs mouse tracking turned on, which takes the
terminal's own selection and wheel scrolling away from the user for as long
as it is on. It can be added later as an event kind with a cell hit-test
against the derived rects.

### 5. The ABI, and the Lua door (last)

**Every client uses the C ABI (#93, ADR-0008: no private door).** The built-in
panels are registered through these verbs. The verbs are additive: no existing
verb changes, and the `lesh_pager_*`, `lesh_picker_*`, `lesh_emit_overlay`
and `lesh_overlay_dismiss` verbs stay as thin wrappers over the panel verbs.

Config time, on `lesh_registry*` (loop thread):

```c
/* `size` first, so the struct grows at the end and old callers keep working. */
typedef struct lesh_panel_config { uint32_t size; uint32_t placement; /* ... */ } lesh_panel_config;
int32_t lesh_panel_define(lesh_registry*, const char* name, size_t name_len,
                          const lesh_panel_config*, uint32_t* id_out);
int32_t lesh_panel_view_add(lesh_registry*, uint32_t panel, uint32_t component,
                            uint32_t source, uint32_t* view_out);
int32_t lesh_panel_column_add(lesh_registry*, uint32_t panel, uint32_t view,
                              const lesh_panel_column*);   /* formatter, width, scale */
int32_t lesh_panel_slot_set(lesh_registry*, uint32_t panel, uint32_t slot,
                            uint32_t kind, const char* bytes, size_t len);
int32_t lesh_panel_provider_register(lesh_registry*, uint32_t source,
                                     lesh_panel_provider_fn, void* userdata);
int32_t lesh_panel_undefine(lesh_registry*, uint32_t panel);  /* reload */
```

Per keystroke, on `lesh_editor*` (inside an action):
`lesh_panel_open(editor, panel, query, len)`, `_close`, `_move(by, axis)`,
`_edit(op, bytes, len)`, `_view(index)`, `_cycle_filter`, `_pick(n)`,
`_accept(how)`, and `_status`/`_selected` for reading.

**Content enters only through a request token**, ADR-0008's rule. A
provider is `int32_t fn(lesh_panel_request*, void* userdata)`. The request
carries the query, filter, view, window (`first`, `count`) and generation. The
provider emits with `lesh_panel_row(req, group)`,
`lesh_panel_cell(req, column, bytes, len, style_id)`,
`lesh_panel_span(req, column, start, end)`, `lesh_panel_total(req, n)` and
`lesh_panel_label(req, bytes, len)`. The emit calls copy into the editor's
reused row storage. A stale token's rows are dropped by the loop, and no verb
writes rows against the editor. There are two scheduling lanes for one token
shape:

- **sync**: answered inside the keystroke, as `want_picker` is today. This is
  for built-in indexes with an interactive budget (history, directories, the
  completer).
- **async**: answered on the provider's reactor fiber and applied under the
  generation rule, as decorations are. This is for Lua and slow sources, and
  for as-you-type.

A reactor shows a non-focusable float with
`lesh_emit_panel(request, panel, anchor_byte)` plus the same cell emits.
`lesh_emit_overlay` becomes exactly that call on the built-in `overlay`
panel.

**The Lua door is the last step, after the built-ins** (owner priority). It
lands after #316 as a pure addition on `lesh.api.panel_*`, and it is one
function (owner): `lesh.ui.open{ placement = ..., view = fn, init = fn?,
update = fn? }`, which returns a handle with `h:close()`, `h:send(msg)` and
`h:alive()`. With `view` alone the panel is static. Adding `init` and
`update` gives the Elm loop of section 9. It is the same handle either way.

#381 needs three things from #316's design, and they should be fed into it
now (owner ordering):

1. **Handle shape.** A record plus a generation, like the job handle
   (ADR-0013). `:close()` is idempotent. `:send()` on a closed handle answers
   `nil, "closed"`, and `:alive()` never raises. #316 item 5 should make this the
   one handle shape for panels, hooks, timers and jobs.
2. **Callback context.** `view`, `update`, `init`, Lua formatters and Lua
   providers need a context kind in #316 item 1's "one current Lua context
   value". It is set at each entry and forbids the executor (`lesh.cmd`,
   `lesh.run`). All are per-keystroke class except async providers, which are
   reactor class with the 25 ms CPU budget (#363).
3. **Dispatch path.** A panel-layer key bound to a message name becomes a
   `key` message, and a key bound to a function runs on the existing
   key-binding task path. `h:send` from a job or timer callback queues a
   message delivered at the prompt on that same path. Async providers use the
   reactor-fiber lane #316 item 1 already owes #308. Reload uses #316 item 3's
   save/restore token, so a re-run init.lua does not double anything.

#381 needs nothing else from #316. Everything before the last two migration
steps has no Lua dependency.

### 6. The built-in panels and their options

The built-ins come first and are configured through **options, not Lua
code**.

**A panel definition plus action option sets** (owner). A built-in panel is
ONE definition with default options. It is opened by ACTIONS, and each action
carries its own option set, which overrides the definition's defaults for
that open:

- height and max_height;
- placement;
- columns;
- filter mode;
- reverse;
- numbering;
- the initial query: empty, the line's text, or the typed prefix;
- where the query lives: on the edit line or in the panel.

Two actions with the same options behave identically. Both levels are typed
structs, read by field load when the action opens the panel. This is the
`completion_settings` pattern of #371 (ADR-0013, "Completion settings are typed fields"), reached through a
`setup{}`-style table door like `lesh.complete{}`, which exists today and
needs nothing from #316. Unknown keys raise, as they do in `lesh.complete{}`.
No Lua runs while a built-in panel is open.

| Panel | Opens on | Placement | Content |
|---|---|---|---|
| `completion`, `menu = "below"` | Tab | `below` (today's pager) | multi-column grid, groups, kind markers |
| `completion`, `menu = "popup"` | Tab, or as-you-type | `float` at `word_start`, above the line when it can be (section 3) | the popup, below |
| `history` | `history_search` (Ctrl-R), `history_up` (Up with text, opt-in) | per action | lesh's history panel: list with match spans, filter cycle, and, as options, a header with hints, Search/Inspect tabs, duration/age/command columns, reverse layout, numbers, a mode footer, in-panel or edit-line query |
| `directories` | `zi` | `below` | list with match spans |
| `overlay` | a reactor's `lesh_emit_overlay` | `float` | text, not focusable |
| `suggestions` | a bound key | `float` | the autosuggester's candidates (#137's third client). The ghost text stays a decoration. |

**The completion popup** (the owner's showcase; the reference look is
nvim-cmp/blink in Neovim) is a small float that lines up under, or over, the
word being completed. Its parts:

- **Anchor.** `relative = word_start`: the popup's label column starts at the
  word's first cell, on the row directly below the line (or directly above
  it, section 3). It sits next to the line with no gap row.
- **Rows.** About 10 rows that scroll with the selection, each with:
  - a narrow, dim kind column on the left (`panel.kind.<kind>`: command,
    file, directory, option, variable, branch, ...);
  - the label, with only the matched characters highlighted (`panel.match`,
    per-character spans);
  - an optional dim, right-aligned detail (`panel.detail`): an option's
    description, a path, a size.

  The selected row is a full-width band (`panel.selection`).
- **Chrome comes from the theme** (section 1), with per-panel overrides. There
  is one popup. Whether it has a frame, a scrollbar, padding or a shadow is
  `border`, `scrollbar`, `padding` and `shadow` in the theme. The background
  is the `panel` pen. The shipped default theme picks one value for each
  (question B11).
- **Doc box.** An optional side box for the selected item: full option help,
  a man snippet, a file preview. It is a second, non-focusable float anchored
  to the popup's right edge, or its left edge when there is no room right. Its
  text comes from the async provider lane, so a slow man-page read never
  blocks a key.
- **Keys.** (What each key does with a name in the line is in B6, *The name in
  the line*.) Up/Down move, Tab and Enter accept, Esc closes. Typing keeps
  filtering live, because the layer is non-modal: a printable edits the
  buffer and re-runs the completer over the grown word, #230's existing rule.
- **Placement.** Below the word by default, shrunk at the screen's bottom
  (B3 as amended); with `placement = "above"`, above the line by section 3's
  reserve rule and below otherwise.

What the popup needs from completion that it lacks today:

- **Match positions.** `ui::name_matcher` (`src/ui/completion.h`) answers
  only `bool`. Its three stages know their positions implicitly:
  - `prefix` matches `[0, n)`;
  - `substring` matches `[at, at + n)`;
  - `subsequence`, the fuzzy stage, matches one byte per typed byte, found by
    a greedy leftmost walk.

  Nothing records these positions today. The completer needs a second entry
  point that writes the spans into reused storage, plus a way to carry them
  through `completion_candidates` into the pager's rows. That path has no span
  field today; `picker_row` has one. Two limits of the current matcher show
  through:
  - fuzzy is a FALLBACK stage. It runs only while prefix and substring found
    nothing, and only with `settings.fuzzy` on.
  - it is unscored and greedy, so `gco` against `git-checkout` highlights the
    first `c` it meets, not the best-looking one.

  Both are fine for v1 highlighting. A scored matcher is question B14.
- The candidate's **detail** text, a field the #137 decision already
  anticipated ("arrives as a FIELD on the candidate").
- More **kinds** than `pager_kind`'s six (option, variable, branch). The enum
  is appended to, never reordered.
- The **doc** source, which is #308's provider registry.

**As built in step 3** (amended). Where the step settled something this
section left open:

- **`menu` values.** `menu` already had `select`, `cycle` and `list`, all
  three drawn below the line. `popup` is a fourth value, and `below` is
  accepted as another spelling of `select`, the default (B2). It reads back
  as `select`.
- **Match positions** come from `name_matcher::positions`, run after the
  sort and only for the popup. The candidate order does not change. They
  travel as `pager_candidate::first_span`/`span_count` into a span vector
  on the completion answer and on `pager_state`
  (`lesh_completion_spans`, `lesh_pager_span`).
- **Kind and detail.** Each candidate carries where its name came from
  (`LESH_PAGER_ORIGIN_*`, bits 16-23 of the kind word). The kind letter
  reads that first and the file kind second: `c` for any command name,
  `v`, `d`, `f`, `x` for an executable path, `l` for a link. The only
  detail the completer has is the origin (`builtin`, `function`,
  `alias`). Options and branches wait for sources that produce them.
- **Keys** are the `pager` layer's, which is unrenamed. Up and Down move.
  Tab and Shift-Tab move, wrapping, and count as a move; with one candidate
  no popup opens, because the completion inserts it. Enter takes
  the selection by the `enter` setting (B6). Esc closes and gives back the
  line as it was typed. Ctrl-E is not the list's: it closes the list and goes to the
  end of the line, or takes the suggestion if the list did not hide it (owner,
  2026-12-26, as zsh and fish do); Ctrl-Y takes the highlighted row (Tab never
  accepts). With no row highlighted typing re-lists, and a re-list is on no
  row. Behind a name that is in the line a letter closes the list (B6). "Esc closes
  until the next word" is `auto`'s (#453).
- **The selection band** covers the list area. The popup's one-cell
  padding keeps the panel pen.
- **Placement** (B3 as the owner settled it with B15). The layout takes
  the frame's screen row as `layout_input::frame_top`, and with it known
  the popup goes by the space on screen on each side of the word, using
  its own height (the candidate count, at most 10):
  1. below, when the rows under the word hold it;
  2. else above, when the rows above the word hold it. The frame's own
     rows come first, and the rest is a reserve. The loop makes the reserve
     by scrolling the screen that many rows before it paints, so the
     prompt keeps its screen row and the scrolled output goes into the
     scrollback;
  3. else the side with more rows, the popup shrunk to them.

  Nothing scrolls to make room when either side fits. With the row
  unknown, the popup opens above only into rows the frame owns, and below
  otherwise. The reserve collapses at accept and at Ctrl-C.
- **The row comes from the terminal** (B15). See the decision below.

**As built in step 4** (amended). Ctrl-R and `zi` are panels, with the same
picture as before:

- **Two built-in definitions, fixed ids.** The editor defines `history`
  (`LESH_PANEL_HISTORY`) and `directories` (`LESH_PANEL_DIRECTORIES`) when
  it is made, before anything else can. They live in `src/leshper`
  (`install_builtin_panels`), not `src/ui`, because the picture is all
  leshper's and the ABI has no view or slot verbs yet.
- **The option set is `panel_options`**: height 10, the query on the edit
  line, the first filter. It is the definition's default, copied into the
  slot at open. There is one action, so there are no per-action overrides
  yet (step 5). An option set with the query in the panel is refused with
  `LESH_ERR_INVAL` until step 5 builds it.
- **The slot stays `state::picker`, and the rows stay on `want_picker`**
  (`panel_definition::picker_lane`), rather than a `panels.open` entry and
  `want_panel`. The host's history index (#378) answers exactly as it did.
  While a picker is open it is modal and topmost, so every panel verb acts
  on it first. The `lesh_picker_*` verbs wrap the panel verbs.
  `lesh_picker_open` opens `directories` over the caller's source, so it
  keeps the `picker` keymap its ABI comment promised.
- **A built-in is never redefined** (owner, 2026-12-21).
  `lesh_panel_define` on `history` or `directories` answers
  `LESH_ERR_REFUSED`. Built-ins are configured through their option sets
  (`lesh.panels.history{...}`), and a definition from the ABI would drop
  the picker's look and lane. Step 5 decides whether the lane moves to
  `want_panel`.
- **The plain one-line list is painted directly.** A list of one-line rows
  in one column, under a status header, with no frame, padding, scrollbar,
  shadow or marker, is the picker's shape and is drawn every Ctrl-R
  keystroke. `render_panel` paints it with the four pens it uses, reads the
  chrome's fields in place, and writes each slice straight to the surface.
  The oracle test holds it to #251's picture cell for cell, and the Ctrl-R
  repaint costs what `render_picker`'s did (within 1% on the bench).
- **No panel background** (`panel_config::background = false`). B11's
  `panel` pen has a background the picker never had, so a picker definition
  sends every role wearing it back to the terminal's. The list is
  `one_line`, so a newline is a dim `↵` and a tab a space. The header is a
  new `status` slot: the filter's label, then `N/T` or `no matches`.
- **Keymaps.** `history` is made as a copy of `picker` when the defaults are
  installed. zsh's `isearch` names `history` now, so `bindkey -M isearch`
  no longer reaches `zi`.
- **The one picture that moved.** A match ending inside a grapheme cluster
  (`e` in `cafe` plus U+0301) now covers the whole cluster. The old renderer
  dropped the combining mark there.

**As built: the popup's design decisions** (owner, 2026-12-21). What the
owner settled after living with step 3:

- **The trigger is an action.** `complete_popup` is `complete_word` with
  the menu forced to the popup (`lesh_pager_force_menu`), so it can sit on
  any key while Tab keeps the menu below:
  `lesh.keymap.set("viins", "ctrl+k", "complete_popup")`. The forced menu is
  kept on `pager_state::forced_menu` across the re-lists typing makes and
  dropped when the pager closes. The completer records match spans when the
  query says the answer is for the popup (`want_completion::popup`), whether
  the settings or the action asked. A popup opened this way asks the
  terminal for the frame's row at its first paint, once per prompt, since
  the prompt did not ask. With `menu = "popup"`, Tab is the same popup.
  As-you-type (`auto`, B6) is built by #453; see B6.
- **The layout is configuration**, blink.cmp's shape:
  `lesh.complete{ popup = { columns = { {"kind"}, {"label", "description",
  gap = 1} } } }`. Columns are `kind`, `label`, `description`, `source` and
  `origin`, each its own aligned list column (`panel_column` gained `gap`
  and `ellipsis`). A group's columns are `gap` cells apart and groups one
  cell apart. Description, source and origin are dim and right-aligned. The
  popup is as wide as its widest rows, capped at `max_width` (0.6 of the
  screen, or cells). Past the cap the description narrows first, then source,
  then origin, each dropped under three cells, and the label last; a cut
  cell ends in `…`. The kind column reads the theme's glyph table.
- **Descriptions are a candidate field.** `pager_candidate` gained
  one packed word, a run (offset, length up to 1023 bytes) of an arena
  (`pager_state::descriptions`, `completion_result::descriptions`), carried
  through `completion_candidates::descriptions`,
  `lesh_completion_description` and `lesh_pager_describe`. One word, not
  two fields, because it fits the row's tail padding: every Tab copies and
  sorts the list (#308). #308's providers fill it; without a description the
  column falls back to the origin (`builtin`, `function`, `alias`).
- **The documentation window** is `doc = { enabled, max_width,
  max_height }`, off by default (B5). It is a second float of the popup's
  scratch, a word-wrapped `text` node in `panel.doc`, right of the popup
  when it fits there, else left. Its top is level with the popup's, or its
  bottom when the popup is above the line.
- **Placement (B3 amended below).** `placement = "below"` is the default, and
  `"above"` keeps step 3's rule. The list shows at most `max_height` rows (10)
  and scrolls inside. A one-cell scrollbar in `panel.scrollbar` and
  `panel.scrollbar.thumb` takes the right padding's cell when the list
  overflows, so the popup does not change width.

**As built in step 5** (amended). The full history panel, and the option
sets that select it:

- **Duration is recorded (B8).** `Record` gains `duration_ms: int64 = -1`,
  appended at the end, so a record written before it reads as unknown and
  today's writer with no duration writes the old bytes. The session passes
  the `before_prompt` duration to `resolve_pending`. The history index keeps
  12 bytes per entry beside its arrays: `when`, `exit_code` and the
  duration, with `UINT32_MAX` for unknown. At 100,016 entries that is
  1,572,864 of the index's 7,209,015 resident bytes (the capacity; 1.2 MB is
  in use). The rows carry these facts only when the option set draws them,
  so Ctrl-R's answer is unchanged.
- **The option set is three layers**, resolved into one `panel_options`
  per action: the action's built-in set (B9), the user's defaults for the
  panel, then the action's own. The options are `height`, `max_height` (a
  count of rows, or a fraction of the screen when 1 or less), `placement`
  (`below`, `above`), `input` (`line`, `panel`), `filter` (`global`,
  `session`, `directory`), `reverse`, `numbers`, `hints`, `tabs`, `query`
  (`empty`, `line`, `prefix`) and `columns` (any of `duration`, `age`,
  `exit`, `cwd`, `command`, none twice). The ABI sets them by name and
  value: `lesh_panel_option_check` (pure), `lesh_panel_option_set`,
  `lesh_panel_option_get`, and `lesh_panel_style_set` for a role's pen on
  this panel. `lesh_panel_save`, `_restore` and `_discard` are the
  reload's undo (ADR-0024 section 6). The step-4 refusal of the query in
  the panel is gone.
- **`history_up` is a second action on the one panel.** Its built-in set is
  the owner's look: height 35 (clamped to the screen), the query in the
  panel and starting as the line's prefix, reversed, numbered, hints and
  tabs on, columns `duration,age,command`. It is unbound: Up stays the walk
  (B1). `lesh.keymap.set("emacs", "up", "history_up")` binds it. Ctrl-R's
  built-in set is still #251's plain list on the direct paint. With equal
  options the two actions give equal state and equal cells (a test holds
  this).
- **The look is built from the options, not defined.** When a set is not
  the plain list, the layout builds a scratch definition with
  `make_history_panel`: a header with the status on the left and the key
  hints on the right, a `Search | Inspect` strip, the list (columns, `>`
  marker, numbers 1-9 counted from the input, newest at the bottom when
  reversed) and the `[ GLOBAL ] query` row, which holds the terminal
  cursor. The definition is kept until the options, the base or the hints
  change, so a warm repaint allocates nothing (an `AllocationTest` holds
  it). The duration column takes `panel.scale.1..5` at 1 s, 10 s, 1 min and
  5 min; a non-zero exit takes `panel.scale.5`.
- **Inspect is the panel's second view.** Ctrl-O shows the selected entry's
  command, time (with its age), duration, exit status, directory, and
  whether the session is this one or another.
- **Keys.** The `history` keymap adds `<C-o>` → `panel_view_next` and
  `<M-1>`..`<M-9>` → `panel_pick`. `panel_pick` is refused when the set
  draws no numbers (B12). In a reversed list Up moves to the older row.
  The header shows one key per hint label, preferring Enter, Esc and Tab.
- **The Lua door is `lesh.panels.history{...}`**: the top level is the
  defaults, `actions = { history_search = {...}, history_up = {...} }` each
  action's own, and `styles` a role's pen for this panel (a `lesh.styles`
  value or a spec). The prelude flattens the table to name and value
  strings. `panel_set` checks every entry before it applies any, saves the
  panel's token, then applies. A bad entry raises naming it at the
  caller's line. `lesh.panels.get(panel, action, option)` reads a resolved
  value back.
- **The lane stays `want_picker`.** Moving the rows to `want_panel` would
  give up three things the lane has and the panel lane does not yet: the
  picker's answer cache; the plain list's
  direct paint; and Ctrl-R's rows within 1% of base. The full look is a
  scratch definition over the same `picker_state`, so nothing above the
  layout needed to change. `want_panel` stays the lane for Lua-defined
  panels.

**Not built in step 5.** The duration thresholds are fixed rather than an
option (the sketch's `duration_scale`). Placement `above` does not reserve
rows the way B10's popup does. `header`/`footer` and `marker` are not
options; the look's pieces are switched by `hints`, `tabs` and `input`.
Inspect's session is only "this one" or "another"; the history has no
session names to show.

**Illustrative sketch only** (the field names are this ADR's proposal):

```lua
lesh.complete{ menu = "popup", auto = false, max_rows = 10, doc = false }  -- or menu = "below"

lesh.panels.history{                     -- the definition's defaults
  columns = { "duration", "age", "command" },
  duration_scale = { 100, 1000, 10000, 60000 },   -- ms thresholds -> panel.scale.1..5
  header = { "title", "hints" }, footer = { "mode" },
  tabs = { "search", "inspect" },
  filter = "global", placement = "below", max_height = 0.5,
  actions = {                              -- per-action overrides
    history_search = { height = 10, query = "line", input = "line" },             -- Ctrl-R
    history_up = { height = 35, reverse = true, numbers = true, marker = ">",
                   query = "prefix", input = "panel" },                           -- Up with text
  },
}
lesh.panels.directories{ height = 10 }             -- zi

lesh.keymap.set("emacs", "<Up>", "history_up")        -- opt-in; Up's default stays the walk
lesh.keymap.set("history", "<C-o>", "panel_view_next")  -- the panel's layer; the hint follows
lesh.theme.set{
  chrome = { border = "none", scrollbar = false, padding = { 0, 1 } },  -- all panels
  ["panel.detail"] = lesh.styles.fg(7),  -- one quiet role, recoloured by name
}
lesh.theme.kinds("nerd")                           -- the kind glyphs, every panel
lesh.panels.overlay{ border = "rounded" }          -- a per-panel chrome override
```

Ctrl-R (`history_search`, the existing action) and Up-with-text
(`history_up`, new) are two actions opening the same panel. With the same
options, as in the owner's own setup, they behave identically. The atuin-like
look is a layout of lesh's history panel, not a separate panel.

Both actions share the panel's layer, a `history` keymap created as a copy of
today's `picker` map so that additions do not reach `zi`. Its bindings:
- Esc exits;
- Tab edits;
- Enter runs;
- Ctrl-O inspects;
- Ctrl-R cycles the filter;
- Alt-1..9 pick when numbering is on.

Each built-in action carries its hint label, so the header follows a
rebinding.

**Data the duration and age columns need that lesh does not have.** The history `Record`
(`src/ui/history/history.fbs`) carries `cmd`, `when`, `cwd`, `exit_code` and
`session_id`. It has **no duration** and **no hostname**, and
`history_cursor::item` exposes only `text`, `cwd` and `own`. The duration
column needs `duration_ms` appended to `Record` (the schema's
append-at-the-end rule), recorded from the `before_prompt` duration the
session already measures. The picker index then needs per-entry `when`,
`exit_code` and `duration_ms` arrays for the occurrence it ranks. At 100k
entries that is about 1.6 MB, measured against `resident_bytes()`. atuin's
`host` filter would need a hostname field, which B8 declined.

**As built: UI styling** (#381 follow-up, owner 2026-12-21). Modelled on
Neovim's highlight groups as blink.cmp uses them, and on `winborder`.
`docs/lua/reference.md`, "UI styling", is the user's account; this is what
was decided and why.

- *Three tiers of roles.* Seventeen generic `ui.*` roles hold the pens; the
  `panel.*` roles link to them; each component's roles (`popup.*`,
  `history.*`, `dirs.*`, generated as `<component>.<panel suffix>`) link to
  `panel.*`; `menu.*` links to `ui.*`. `panel.*` stays because every theme
  written since step 3 names it, and putting the generic roles under it
  keeps those themes working with no migration. The defaults are today's
  pens, so the look did not change. `ui.ghost` links to `suggestion` rather
  than the other way round, because `suggestion` is the role the
  highlighter and the autosuggester already intern.
- *A catalogue with a perfect hash.* The 183 names (own pens, links,
  generated component names) are one constexpr table
  (`src/leshper/theme_roles.h`), with static_asserts that every link
  resolves and no name repeats. A name is found by FNV-1a and a
  multiply-shift with a searched seed, as the builtin table does: 7.2 ns
  per lookup in release against 43.2 ns for the scan it replaced. Draw time
  never looks a name up; it indexes the table of final pens.
- *Stored once.* `style_table` resolves links, derived colours and
  quantization in one pass when an input changes (a variable, the
  terminal's answer, the colour depth, a reload) and keeps a flat table of
  final pens. `shell_state` counts writes to the UI variables
  (`ui_settings_generation`), so a repaint with no write is one compare.
  Tests count resolutions: N keys and repaints resolve nothing, one
  assignment resolves once.
- *One grammar per thing, two doors.* Colours are the style grammar plus
  derived colours (`theme_spec.h`); chrome is space-separated words
  (`chrome_setting.h`). Lua compiles its tables to that text and writes the
  variable through the reload journal, so `.leshrc` and `init.lua` say the
  same thing. A session installs the validator into `shell_state`, which
  cannot link the editor, and a bad value is refused at the assignment the
  way a bad `SAVEHIST` is.
- *Chrome as one variable per scope*, not one per field: one read per scope
  and one variable per styled thing, as `LESH_COLOR_<ROLE>` is. Lua's home
  for it is `lesh.ui`, not `lesh.theme.chrome`, because a border is an
  option like `winborder`, not a colour scheme.
- *Layers.* Base, the component's default, the global setting, the
  component's setting. The popup's default is no border with one cell of
  padding left and right (the owner turned the rounded border off the same
  day); the global default stays no border.
  A definition's own code-level override still wins over all four (the full
  history look keeps its `>` marker).
- *Placement counts the chrome.* The popup's three-row floor counts list
  rows, and the border rows come on top; the reserve above holds them too;
  the popup never covers the last column; the scrollbar takes the right
  padding's last cell inside the border. The documentation window wears the
  popup's chrome and its placement counts it.
- *The terminal's colours.* OSC 10 and 11 ride the startup keyboard query's
  write, once a session, and are never waited for; OSC 4 is asked once, only
  when a pen in use derives from a palette slot. Until an answer arrives a
  derived colour keeps its fallback. Without truecolor a derived colour is
  quantized to 256 colours once; there is no 16-colour depth in lesh.
- *The adaptive default* (owner, 2026-12-21). Floats are flat cards a shade
  off the terminal's background, depth from colour and not from lines. A
  catalogue row may carry an adaptive spec beside its palette pen; it
  replaces the pen only when the terminal is truecolor, answered both
  colours, every colour the spec reads is known and nobody set the role, and
  it is all or nothing per role, so a half-adapted pen never shows. At 256
  colours the palette pens stay rather than quantizing subtle shades into
  the grey ramp. The new operator `elevate` steps in Okhsl's toe-corrected
  lightness because OKLab L crushes the bottom: 0.06 lifts `#1e1e2e` to
  `#2c2c3d` but black only to `#010101` in L, `#0b0b0b` with the toe. The
  accent is lesh's own `#4c7dff` mixed toward the foreground rather than
  palette slot 4: reading a slot would put the sixteen-slot OSC 4 query in
  every session's startup write, and the owner asked for lesh's own palette.
  `ui.menu.selection.text` and `.extra` exist because the label's pen
  carried the panel's background over a coloured band.
- *No theme event yet.* `lesh.on` events are command-lane (preexec, precmd,
  chpwd, exit); a theme change is not one. #410's `on_theme_change` is where
  it goes.

### 7. Migration

The built-ins in C++ first, the Lua door and the Elm loop last (owner). Each
step ships alone and is guarded so that the existing picture does not move:

1. **Core** in `src/leshper`:
   - configs, theme pens and chrome, `place_panels`;
   - box/list/text/input renderers, clip stack, z-order compositing;
   - panel actions and `want_panel`.

   There is no client yet. Guards: new `LeshperPanel*` cell-grid tests (each
   placement, flip, shrink, the above-reserve, clip, z-order, resize, reverse
   layout, numbers, hints, scale styles, ASCII glyph fallback),
   `LeshperLayoutReuse` extended to panels, and `AllocationTest` zero for each
   placement.
2. **The existing pager moves**: completion with `menu = "below"` becomes the
   `completion` panel. Guard: **every existing `LeshperPager*`,
   `LeshperLayout*` and `UiPty` completion case passes unchanged**. The cell
   grids are the contract, and `layout::page` and `pager_rows` keep their
   meaning through a compatibility accessor until their readers move.
3. **The completion popup** (`menu = "popup"`), the first float-at-cursor
   client: the `word_start` anchor, match positions out of the completer with
   per-character highlight, the kind column, the detail column, the doc box,
   live filtering, the above-reserve, and the as-you-type option. Guards:
   - `LeshperPanel*` grids for the popup above, below and flipped, and for the
     doc box on the right and on the left;
   - `UiPty` cases in both `LESH_EXECUTION` modes for: opening at the screen
     bottom without moving the prompt, opening mid-screen below, filtering
     live, Tab, Enter, Esc, accepting a line with the reserve made (no blank
     rows left), and a resize while open;
   - `AllocationTest` for a popup keystroke and an as-you-type keystroke.
4. **Ctrl-R and `zi`** become the `history` and `directories` panels, with
   `history_search` opening `history` with today's options (input on the edit
   line). Guard: every `LeshperPicker*`, `UiHistoryPicker*`,
   `UiDirectoryPicker*` and `UiPty` Ctrl-R/`zi` case unchanged, and
   `AllocationTest.ACtrlRKeystrokeOnAWarmPickerNeverReachesTheHeap`.
5. **The history panel's full option set and the `history_up` action**: the
   in-panel input, initial query modes, tabs, columns, reverse, numbers, the
   mode footer and action option sets, plus the `duration_ms` field (B8). The
   `above` placement lands here as an option. Guards:
   - grids for each option;
   - a test that `history_search` and `history_up` with equal option sets
     produce equal states and equal grids;
   - `UiPty` for Up with `c` opening prefilled, Alt-3 picking, Ctrl-O switching
     tabs, Tab editing, Enter running, and a resize with the cursor in the panel;
   - `UiHistoryPicker*` for the per-entry metadata.

   Up stays the walk (#378) unless bound to `history_up` (B1).
6. **The overlay and autosuggest**: `lesh_emit_overlay` becomes
   `lesh_emit_panel` on the `overlay` float, and the autosuggester's candidate
   view becomes the `suggestions` float. Guard: the existing #270 tests
   (`LeshperLayout*` overlay grids, the supersession and priority fake reactor,
   `UiPty` `lesh` logo / one key clears / Esc dismisses) unchanged.
7. **The Lua door**, after #316 (section 5): `lesh.ui.open` with `view` only.
   Guards: `LuaUi*`, ADR-0013's `AllocationTest` classes, and reload.
8. **The Elm loop**: `init` and `update` on the same `lesh.ui.open` (section 9).

Every step after 1 touches `src/ui/`, so each runs `Ui*:Leshper*` and then the
sweeps (CLAUDE.md). Step 1 alone is editor-only.

### 8. Performance budget

- **Nothing open costs nothing.** `lay_out` tests `panel_count == 0` once and
  takes today's path. No provider runs, no layer is pushed, no reactor
  subscribes until as-you-type is enabled. The `lesh_bench` keystroke and
  render rows and the loop's "keystroke wait" row must stay at base within
  noise after steps 1 and 2, measured as #374's merge was (release,
  instructions and cycles per keystroke against base).
- **Per key with a panel open**: zero allocations (asserted). The cost is
  dispatch plus one provider fill of the visible window (at most `height`
  rows) plus one layout. Budget: a migrated client is no slower than its
  pre-migration self at the same size, and Ctrl-R over 100k entries keeps
  #251's numbers. New `lesh_bench` rows: "panel below 10 rows", "panel below
  35 rows x 3 columns", "popup 8 rows + doc box", "three panels".
- **Layout cost per repaint**: linear in the visible cells of the open panels
  plus a constant per panel (placement tries at most 5 candidates, and
  compositing is one copy per cell under the clip). There is no per-cell
  allocation, no per-cell string, and no Lua in paint.

### 9. The Elm loop, last

The owner's end goal is a small Lua TUI framework on the Elm architecture, in
the style of Bubble Tea, written in the same single function:
`lesh.ui.open{ placement, view, init?, update? }` (section 5). The editor
already has this shape: `state` is the model, `step` is `update`, effects are
values, and `lay_out` is a pure `view` with a diff behind it. This ADR does
not design the Elm layer. It commits the core to three things so the layer
fits later without rework:

- **Components are data** (section 1). `view` returns a tree of plain tables,
  which the door copies into the panel's flat node array in one crossing
  (ADR-0013). C++ lays it out and diffs it. No callback is stored in a node.
  A list's rows can still come from a provider, so a large source never
  crosses into Lua.
- **A stable message type.** `lesh_panel_msg` is a tagged C struct with a
  `size` first, so it can grow at the end. Its kinds: `key` (the action name a
  panel keymap entry resolved to, with its count), `tick`, `job`, `data` (a
  provider answer landed), `resize`, `open`, `close`, `focus`. The built-in
  panel actions are the C handlers of the same messages.
- **Effects as values.** `update` returns effects, never calls. In C a
  `lesh_panel_effect` (`close`, `insert`, `replace`, `run`, `open`, `focus`,
  `fetch`, `job`, `timer`) is applied by the loop after `update` returns,
  through the staged-write commit actions already use (ADR-0008).

`view` runs only when the model changed, and on `resize`. Layout and diff stay
in C++, and the repaint stays allocation-free on lesh's side.

## Owner decisions (2026-12-21)

The questions below were put to the owner. The answers:

- **B15 (2026-12-21): ask the terminal once per prompt** with DECXCPR,
  only while `menu = "popup"`, never waited for. B3 is then placed by
  space: below if it fits, else above if it fits, else the larger side,
  shrunk. This relaxes #97 for that one query. A popup opened by the
  `complete_popup` action under another menu asks at its first paint.
- **B3 amended (owner, 2026-12-21): below by default.** The popup opens
  below the word. When the free rows under it do not hold it, it shrinks to
  them, but never under three rows (or its own height when shorter), and the
  frame grows past the screen's bottom by the rows still missing: the screen
  scrolls by that shortfall and no more. With the row unknown it opens whole
  below. `lesh.complete{ popup = { placement = "above" } }` keeps the rule
  below as an option.
- **The popup over the output (owner, 2026-12-21; #406 phase 1).** When the
  prompt sits at the screen's bottom and the popup does not fit below, it
  opens directly above the frame, over the previous output, and the output
  comes back exactly when it closes. Nothing scrolls. This needs a terminal
  that can be read back, and today that is Rex: lesh reads the rows above the
  prompt once per prompt (GHOSTSNP, falling back to `format vt`), paints the
  popup at absolute rows with DECSC/DECRC, as a frame of its own (inside
  `?2026` when the terminal takes it, #411), and on close reads
  the screen again to find the popup before restoring: in place, `k` rows
  higher if output scrolled meanwhile, or not at all if it is gone. A resize
  drops the saved rows. There is **no setting**: detection is automatic (the
  `REX_*` variables, a socket, no multiplexer or ssh in between, and the
  block confirmed to be this lesh's terminal at the first read), and any
  failure turns the path off for the session and leaves the placement above.
  The only switch is internal, for tests (`event_loop::install_save_under`).
  The code is `src/ui/rex/`.
- **Every frame is one synchronized update (#411).** When the terminal says
  it supports mode 2026, each frame lesh writes is wrapped in `CSI ? 2026 h`
  ... `CSI ? 2026 l`: the editor's redraw with its highlight, autosuggestion,
  menu, popup, panels and pickers, the clear-screen together with the prompt
  painted on it, the erase before a bound function or a picker's command, and
  each of the save-under's paints. The support comes from a DECRQM
  `CSI ? 2026 $ p` in the startup query batch, ahead of the kitty query and
  DA1, and its DECRPM answer is read asynchronously like the others: 1 or 2
  turns the bracket on, 0, 4 or no answer leaves it off. Both markers go in
  the frame's own buffer and the same `write(2)`, and a frame with nothing in
  it writes neither. The one flag and the one helper are
  `leshper::synchronized_output`, held by the mode stack (#410). The end
  marker also goes out with bracketed paste off whenever the terminal is
  handed to a command and on the exit and fatal-signal restore, so a frame cut
  short by a failed write never leaves the screen frozen.
- **One probe, one mode stack (#410).** The startup batch is the capability
  probe: OSC 10/11, XTVERSION `CSI > 0 q`, DA2 `CSI > c`, DECRQM for 2027,
  2031, 1004 and 1006, #411's DECRQM 2026, the kitty query and DA1, in one
  write and never waited for. Replies become `ui::terminal_caps`: the host
  (XTVERSION names it, the environment until then, and `REX_SERVER` keeps Rex
  Rex because it answers as libghostty) and yes/no/unknown per feature, with
  every feature off until it says yes. The host and its 24-bit colour reach the
  builtin context. Every mode the editor turns on goes through
  `ui::mode_stack` (src/ui/terminal_modes.h): set sequences in a fixed entry
  order with bracketed paste last, resets in one write in a fixed restore order
  (cursor shape, kitty pop, the other modes in reverse, 2026 end, paste off)
  before every command, and the same bytes on exit and in the fatal-signal
  handler, which a forked child does not write. The reset forms are what is
  restored; the terminal's original values are not asked. A cache of the
  probe across sessions is still open (where it would live).
- **B1, B3 and B8 decided as recommended.**
  - B1: the walk stays Up's default, and binding Up to the `history_up` action
    is the opt-in.
  - B3: the popup opens above when the prompt is near the screen bottom (a
    scroll), otherwise below; the prompt never moves mid-screen. Since
    amended to below by default (above).
  - B8: `duration_ms` is appended to `Record`, with no hostname and no host
    filter.
- **B11 decided differently from the recommendation.** Panel colours come
  from the shell's theme. Panel roles alias lesh's existing theme roles, and
  the background and selection use ANSI palette slots (8, and reverse video),
  with no hard-coded 236/239. Section 1, "Panels take their colours from the
  shell's theme", is the decision, including how it degrades under
  `NO_COLOR` and on 8-colour terminals. The default chrome stays as
  recommended: `border = "none"` and no scrollbar for the popup and the bands,
  and `rounded` for the overlay through its per-panel override.
- **One history panel** (owner correction). There is no separate Ctrl-R
  panel and no `history_up` panel. There is one `history` definition, opened by
  the `history_search` and `history_up` actions, each with its own option set
  (section 6).
- **B9** is reframed: the heights are default option values per action, not
  fixed sizes.
- **Everything else is accepted as recommended**, unless the owner objects
  later: B2, B4-B7, B9, B10, B12-B14 and E1-E5.

The questions are kept below as the record of what was decided.

## Questions put to the owner

### The built-ins

B1. **Up with text: panel or walk?** #378 just made Up a ranked walk; the atuin
    target opens a panel. *Recommend:* ship the `history_up` action, unbound
    by default, keep the walk as the default for
    zsh/fish parity, and let the owner flip the default after living with it.
B2. **Completion default: `menu = "below"` or `"popup"`.** *Recommend:*
    `below` stays the default until the popup has shipped and been lived with
    (it is today's behaviour, and the `UiPty` suite pins it). Then decide.
B3. **The popup's flip rule.** The owner's rule is "above, flipping below
    near the screen top". Inline, "above" is free only where the reserve is a
    scroll (section 3). *Recommend:* above when the prompt is within the
    popup's height of the screen bottom, or when rows above are already owned.
    Otherwise below, which also covers "near the top". Never move the prompt
    down mid-screen to make room above.
B4. **Kind markers: glyphs or letters.** *Recommend:* letters by default, in
    the narrow dim kind column of the reference look
    (`c` command, `f` file, `d` dir, `o` option, `v` variable, `b` branch). They
    render in every font and need no fallback. Nerd-font glyphs are a
    one-line theme switch (`lesh.theme.kinds("nerd")`, global to every
    panel), and their ASCII fallback is the letter set.
B5. **Doc box on by default?** *Recommend:* off by default, `doc = true` to
    enable. It needs #308's provider registry to have anything to show beyond
    the detail column, and it doubles the popup's footprint on a narrow
    terminal.
B6. **Popup as-you-type details.** *Recommend:*
    - `auto = false` by default (owner: Tab);
    - with `auto = true`, open after 2 typed characters of a word, with no
      timer (the async lane is the debounce). *Built with a pause instead,
      see below;*
    - two options (owner, 2026-12-21). `preselect` (default true) says
      whether the first row is highlighted on open; false is cmp's
      `select = false`: Down or Tab highlights the first entry, Up the last,
      and a typed re-list is on nothing in either case. `enter` (default `moved`):
      `moved` inserts only after the user moved the highlight, and a Tab or
      `complete_popup` that opened the popup on its first row is that move
      (owner, 2026-12-26; a re-list after typing is not), `accept`
      inserts the highlighted row if any, `line` always runs the line. With
      nothing highlighted Enter runs the line in every mode, so a habitual
      Enter never inserts an unseen candidate;
    - abort: Esc closes the popup and gives back the line as it was typed;
      Ctrl-Y takes the highlighted row; an inserted candidate is undone in one
      step. (The popup used to write nothing while moving. The owner changed
      that on 2026-12-28, see *The name in the line*;)
    - Tab accepts or cycles, and Esc closes until the next word.
    **Built: as you type (#453).** The popup is the one Tab opens, with a flag
    (`pager_state::automatic`). `step()` ends by looking at what the event did:
    a key that typed or erased and left the cursor at the end of a word raises
    `popup_pause`, and everything else closes an automatic popup. The loop keeps
    one deadline for it (`popup_open_pause`, 100 ms since #457) in its own poll timeout.
    - *A pause and not the async lane.* The completer runs on the loop, so a
      timer keeps it off every key of a run. The minimum is one character,
      since the pause is what limits the work.
    - *Order, not speed, decides what a key means.* The deadline does not fire
      while keys are unread. The popup gets its keymap (`pager_auto`) only after
      it was painted with no key waiting. So a key typed before the popup was
      visible is the line's, however slow the machine or the provider is.
    - *Sources.* `completion_query::automatic` leaves out what may block: a
      network directory, and a Lua function past its budget (10 ms of CPU,
      50 ms in all). Such an answer is Tab's.
    - *Scrolling.* At the bottom of the screen the popup scrolls once for its
      three-row floor. The frame never moves back down, so opening and closing
      again moves nothing.
    **Built: the open list follows each key (#457).** `follow_typing` asks the
    completer (`completer::refilter`) in the key's own turn. The completer keeps
    the word its rows were gathered for, and gives one of three answers.
    - *Rows.* The word is that word or a longer one, and nothing else changed.
      The held rows are filtered with the same matcher, and no text is copied.
      Nothing is allocated, no directory is read and no Lua runs. This is about
      6 us a key for 500 rows and 60 to 90 us for 5,000.
    - *At once.* The word got shorter than that, or fuzzy matching has to take
      over. The completer runs again in the same turn, but only if every
      directory it needs is in the cache. This is about 0.3 ms for 5,000 rows.
    - *Later.* The key changed the question, or a user function answers for this
      word. The rows stay and lesh asks again 50 ms later
      (`popup_refresh_pause`).
    - *One result.* The filtered list is the list a fresh query gives.
      `UiPopupRefilter` checks this after every key.
    - *Backspace.* It opens a closed popup only right after an accept, or after
      the last letter left nothing to show. Whether the popup had been painted
      does not matter, so a loaded machine behaves the same.
    - *Tab.* A Tab that inserts the common part opens this same popup on what is
      left (`lesh_pager_auto_ask`), on the row `preselect` says. It lives with `auto`
      off too. Its keymap is there at once and does not wait for the paint,
      because the user asked for this popup. So a second Tab moves in, however
      fast it follows.
    - *Placement.* The popup keeps its side while it has room there. Its width
      counts the rows a letter took out.
    **Built: the name in the line (owner, 2026-12-28).** The row a completion's
    list is on stands in the line, in every menu but `list`. So the first name is
    there when Tab opens the list, and each move swaps it. zsh 5.9 (`menu select`)
    and fish were driven over a pty, and their common behaviour was taken, but for
    one thing: their first Tab only shows the list, and the second writes a name.
    - *Suffix.* The name is written escaped and with its space or `/` at once, as
      in both shells. So Enter only closes the list.
    - *Typing.* A letter keeps the name, closes the list and follows the name, as
      in both. `cycle` and `select` narrowed the list before; now a list is
      narrowed only while no row is highlighted. A space or `/` that is already
      there is not doubled, and `;`, `&` and `|` replace the space. That is zsh's
      answer; fish doubles them and keeps the space.
    - *In front of a blank.* No space is added there, and the cursor goes behind
      the one that is there. zsh adds one that it takes away again when the line
      runs; lesh and fish leave one from the start. A character typed right there
      gets its own blank behind it, and Backspace only moves back to the name. So
      both give what zsh gives: `txt x zz` and `txt zz`.
    - *Undo.* All names passed through are one step. A swap undoes the last name
      and writes the next over the typed text, so the undo memory does not grow
      while Tab is held down, and Esc is that same undo.
    - *Suggestion.* None is drawn behind a name that can be swapped. Each name has
      another suggestion, and it would come one frame later (fish does that).
    - *Automatic popup.* It writes nothing by itself. A swap is not typing: it
      does not open, filter or ask.
    - *Folder.* After Tab completed the only match, a folder, its contents are
      listed on no row, so Enter runs `cd src/`.
    - *Late answers.* A list that comes in parts (#475) is asked about the text as
      typed, and keeps its row.
    - *Somebody else's edit.* If the line changed under the list by other hands,
      the next move closes the list and writes nothing.

B7. **Where the history query lives.** On the edit line (today's Ctrl-R) or in
    the panel (atuin). *Recommend:* an action option; `history_up` defaults to
    in the panel, `history_search` to the edit line.
B8. **History schema.** Approve appending `duration_ms` to `Record`. Hostname
    too? *Recommend:* duration yes. No hostname and no `host` filter: global,
    session and directory are what Ctrl-R cycles, and lesh has no multi-host
    sync for a host filter to mean anything.
B9. **Default heights**, as default option values per action. *Recommend:*
    `history_search` 10, `menu = "below"` half the screen, popup 10,
    `history_up` 35, each clamped to the screen.
B10. **`above` close.** When an `above` panel (not the popup reserve) closes,
     the edit line returns to the frame's origin or stays where it is.
     *Recommend:* use the popup's rule: keep the rows until the line ends, and
     collapse them at accept.
B11. **What the shipped default theme picks.** *(Decided otherwise: see
     "Owner decisions".)* Border is a theme value like any other, and the
     default theme needs one. *Recommend* the reference look:
     - `border = "none"`, no scrollbar, one cell of horizontal padding;
     - a `panel` background of 256-colour 236 and a `panel.selection` band of
       239.

     The catch: "a shade off the terminal's background" cannot be computed.
     #97 forbids asking the terminal its colours (OSC 11), so 236/239 is a
     dark-terminal guess, and a light-theme user overrides two pens. The
     alternative default is no background and a reverse-video selection, which
     is right on every terminal and plainer. The overlay keeps `rounded`
     through its per-panel override. Bands keep today's borderless look.
B12. **Quick-pick keys.** Alt-1..9 is emacs `digit-argument`. *Recommend:* bind
     them in the panel's layer only, so they shadow `digit-argument` only
     while the panel is focused.
B13. **Mouse.** *Recommend:* out of v1.
B14. **Fuzzy matching for the popup.** Today fuzzy is a greedy, unscored
     fallback stage behind prefix and substring (`settings.fuzzy`).
     *Recommend:* v1 keeps the three stages and only adds positions, so the
     highlight shows what matched. A scored fuzzy matcher (fzf/blink-style
     best positions and ranking) is a separate ticket, measured with
     `lesh_completion_bench`, because it changes the order Tab has always
     produced.
B15. **Where does the frame's screen row come from?** (Raised in step 3.)
     **Decided: ask the terminal once per prompt.** After a prompt's first
     paint the loop sends DECXCPR (`CSI ? 6 n`) and reads the answer
     `CSI ? row ; column R` asynchronously. Some terminals drop the `?`,
     so a plain `CSI row ; column R` is also read, but only while an
     answer is awaited and only with a row above 1: `CSI 1 ; m R` is a
     modified F3, and the key wins. Losing row 1 costs nothing, because
     the popup goes below there anyway. Nothing waits for the answer and
     the first paint never stalls. With no answer the row stays unknown,
     which degrades to below. A resize or a fresh paint forgets the row.
     **The query is sent only while `menu = "popup"`**, so the default
     menu sends nothing. **This relaxes #97's "no queries" for this one
     query only.** The options that were weighed:
     - a DECXCPR query (`CSI ?6n`) once per prompt, answered asynchronously.
       The `?` form avoids the clash between plain CPR and a modified F3,
       which both arrive as `CSI 1;nR`. The cost is #97's rule against
       querying the terminal, plus handling terminals that never answer;
     - tracking the row from what lesh writes (clear screen, output line
       counts). This is fragile under other programs' output;
     - accepting "below, scrolling at the bottom" as the popup's
       behaviour.
     The layout takes the row as `layout_input::frame_top`.

### The Lua door and the Elm loop (last)

E1. **Model change detection.** Identity (`update` returns a new table to mean
    "changed"), a deep compare, or an explicit flag. *Recommend:* identity. It
    costs nothing, and an `update` that mutates in place and returns the same
    table opts out of a redraw, which is documented.
E2. **Can `update` yield?** *Recommend:* no. Waiting is an effect (`job`,
    `timer`) whose answer comes back as a message, so the model is never seen
    half-updated.
E3. **v1 effect set.** *Recommend:* `close`, `insert`, `replace`, `run`,
    `fetch`, `timer`, `job`. Add `open`/`focus` of a second panel once two
    panels sharing a screen has a use.
E4. **Lua formatters.** *Recommend:* built-in formatters plus theme scales are
    the documented path. Lua formatters are allowed, run at fill time, and
    count in the per-keystroke budget.
E5. **Built-ins rewritten on the Elm loop.** *Recommend:* only once an Elm
    version is level with the C one on the `lesh_bench` rows, since completion
    and Ctrl-R are per-keystroke paths.

## Consequences

- One paint path for everything that is not the edit line. `render_pager`,
  `render_picker` and the overlay box become list and text renderers, and
  their tests become the panel's regression suite.
- `layout_input` and `layout` change shape (a fixed panel array and four kept
  surfaces). Memory per `layout` grows by the surfaces' capacity only once a
  panel has been shown.
- The ABI grows by the panel verbs. The pager, picker and overlay verbs stay,
  as wrappers.
- A panel with an in-panel input moves the terminal cursor off the edit line.
  Every frame computation already reads the cursor from the surface, but a
  `UiPty` resize case with the cursor in a panel is required before step 5
  ships the in-panel query.
- The history store gains a field (B8), and the picker
  index gains per-entry metadata, both measured against `resident_bytes()`.
- Rejected: an alt-screen mode (the owner: inline in scrollback), a
  retained widget tree with per-frame allocation (cpp-tui's model), a second
  dispatch system for panel keys, and Lua running during paint.
