#pragma once

// THE PANEL (ADR-0023, #381): one primitive for everything that is not the
// edit line. A window config (data) over a content component tree (data),
// placed by `lay_out`, rendered into a surface of its own, composited under a
// clip stack, and driven by a keymap layer of its own.
//
// WHAT IS HERE is the editor's half, pure: the types, the size rule, the
// placement rule, the theme's chrome and pen roles, the component renderers and
// the definitions table. No history, no `$PATH`, no Lua - `lesh_leshper` links
// `lesh_substrate` and nothing else. The state half is `panel_state.h`; the
// ABI verbs are registry.cpp's; the actions are panel_actions.cpp's.
//
// ALLOCATION. Everything below that runs per paint - measuring, placing,
// rendering, compositing - writes into storage the caller keeps (a `surface`
// the layout reuses, a fixed clip stack) and allocates nothing once warm. What
// allocates is config time: defining a panel, adding a node or a column.

#include "leshper/completion_settings.h"
#include "leshper/panel_state.h"
#include "leshper/surface.h"
#include "leshper/theme.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

class keymap;

// ===========================================================================
// Geometry: rects and the clip stack.
// ===========================================================================

// A rectangle of cells, in whichever surface's coordinates the caller means.
struct rect {
	std::uint16_t row = 0;
	std::uint16_t column = 0;
	std::uint16_t rows = 0;
	std::uint16_t columns = 0;

	[[nodiscard]] constexpr bool empty() const noexcept { return rows == 0 || columns == 0; }
	[[nodiscard]] constexpr int bottom() const noexcept { return row + rows; }
	[[nodiscard]] constexpr int right() const noexcept { return column + columns; }
	[[nodiscard]] constexpr bool contains(int r, int c) const noexcept {
		return r >= row && r < bottom() && c >= column && c < right();
	}

	friend constexpr bool operator==(const rect&, const rect&) noexcept = default;
};

// The overlap of two rects; empty (at `a`'s corner) when they do not meet.
[[nodiscard]] rect intersect(const rect& a, const rect& b) noexcept;

// A FIXED-DEPTH CLIP STACK (cpp-tui's push/pop shape without its allocation).
// The frame is the bottom; every push intersects with what is on top, so a
// component can only ever narrow where it may write. A push past the depth is
// refused and the caller draws nothing, which is the honest answer for a tree
// nested deeper than any panel has reason to be.
class clip_stack {
public:
	static constexpr std::size_t depth = 8;

	explicit clip_stack(const rect& frame) noexcept { _rects[0] = frame; }

	bool push(const rect& area) noexcept {
		if (_size >= depth)
			return false;
		_rects[_size] = intersect(_rects[_size - 1], area);
		++_size;
		return true;
	}
	void pop() noexcept {
		if (_size > 1)
			--_size;
	}
	[[nodiscard]] const rect& top() const noexcept { return _rects[_size - 1]; }
	[[nodiscard]] std::size_t size() const noexcept { return _size; }

private:
	std::array<rect, depth> _rects{};
	std::size_t _size = 1;
};

// `surface::write`, clipped on all four sides: clusters wholly inside `clip`
// are written in one call, a cluster cut by an edge is not drawn, and a row
// outside the clip writes nothing. Answers the column after the text, as
// though it had all been written, so a caller can lay out past the edge.
// `measure_cut` false skips measuring what the right edge cut and answers a
// column past the edge instead - for a caller that lays out only inside the
// clip, which a long history entry would otherwise pay a second walk for.
std::uint16_t clip_write(surface& into, cluster_pool& pool, const rect& clip, std::uint16_t row,
                         std::uint16_t column, std::string_view text, const style& pen,
                         const grapheme::width_policy& policy, bool measure_cut = true);

// Blanks `[from, to)` of `row` in `pen`, inside `clip`.
void clip_fill(surface& into, const rect& clip, std::uint16_t row, std::uint16_t from,
               std::uint16_t to, const style& pen) noexcept;

// ===========================================================================
// Size: one axis, cells or a fraction, min wins over max.
// ===========================================================================

// Cells, or a fraction of the screen in thousandths. Neither set is unset.
struct panel_extent {
	std::uint16_t cells = 0;
	std::uint16_t permille = 0;

	[[nodiscard]] constexpr bool set() const noexcept { return cells != 0 || permille != 0; }
	[[nodiscard]] constexpr std::uint16_t of(std::uint16_t total) const noexcept {
		return cells != 0 ? cells
		                  : static_cast<std::uint16_t>(static_cast<std::uint32_t>(total) * permille / 1000u);
	}

	friend constexpr bool operator==(const panel_extent&, const panel_extent&) noexcept = default;
};

// A constraint on one axis (ADR-0023 section 1: `height`/`min_height`/
// `max_height`). `fixed` fixes both ends.
struct panel_axis {
	panel_extent fixed{};
	panel_extent min{};
	panel_extent max{};

	friend constexpr bool operator==(const panel_axis&, const panel_axis&) noexcept = default;
};

// The size one axis gets. `total` is what fractions are of (the screen),
// `available` the room left, `content` the natural size.
//
// The want is `fixed`, else the content when shrinking (fzf's `~`), else
// `max`, else everything available. Then `max` caps it and `min` raises it -
// MIN WINS OVER MAX, cpp-tui's rule - and nothing gets more than is available.
[[nodiscard]] std::uint16_t resolve_axis(const panel_axis& axis, std::uint16_t total,
                                         std::uint16_t available, std::uint16_t content,
                                         bool shrink) noexcept;

// Shares `room` between `count` children along one axis (a box's layout pass,
// and a list's column widths). `sizes[i]` is child i's constraint, `natural[i]`
// its content, and `flex` whether it takes a share of what is left. The
// answers go to `out`. MULTI-PASS: fixed and natural children first, then the
// rest split evenly among the flex ones, a share clamped by its own min/max is
// frozen and the remainder re-split, until nothing moves. Min wins over max; a
// total past `room` is taken back from the last children first.
void distribute(const panel_axis* sizes, const std::uint16_t* natural, const bool* flex,
                std::size_t count, std::uint16_t total, std::uint16_t room,
                std::uint16_t* out) noexcept;

// ===========================================================================
// The theme: pen roles and chrome.
// ===========================================================================

// The pen roles (ADR-0023 section 1). ORDERED so that every role's parent comes
// before it: resolution is one pass.
enum class panel_role : std::uint8_t {
	panel,
	border,
	border_focus,
	header,
	title,
	footer,
	hint,
	mode,
	tab,
	tab_active,
	selection,
	marker,
	match,
	number,
	detail,
	kind_command,
	kind_file,
	kind_directory,
	kind_executable,
	kind_symlink,
	kind_option,
	kind_variable,
	kind_branch,
	doc,
	doc_border,
	scrollbar,
	scrollbar_thumb,
	shadow,
	scale_1,
	scale_2,
	scale_3,
	scale_4,
	scale_5,
	count,
};

inline constexpr std::size_t panel_role_count = static_cast<std::size_t>(panel_role::count);

struct panel_role_info {
	std::string_view name;
	panel_role parent;
};

// Names and fallbacks. A role with neither a pen nor an alias falls back to
// its parent, so a theme that sets only `panel` is complete.
inline constexpr std::array<panel_role_info, panel_role_count> panel_roles{{
	{"panel", panel_role::panel},
	{"panel.border", panel_role::panel},
	{"panel.border.focus", panel_role::border},
	{"panel.header", panel_role::panel},
	{"panel.title", panel_role::header},
	{"panel.footer", panel_role::panel},
	{"panel.hint", panel_role::panel},
	{"panel.mode", panel_role::panel},
	{"panel.tab", panel_role::header},
	{"panel.tab.active", panel_role::tab},
	{"panel.selection", panel_role::panel},
	{"panel.marker", panel_role::panel},
	{"panel.match", panel_role::panel},
	{"panel.number", panel_role::panel},
	{"panel.detail", panel_role::panel},
	{"panel.kind.command", panel_role::detail},
	{"panel.kind.file", panel_role::detail},
	{"panel.kind.directory", panel_role::detail},
	{"panel.kind.executable", panel_role::detail},
	{"panel.kind.symlink", panel_role::detail},
	{"panel.kind.option", panel_role::detail},
	{"panel.kind.variable", panel_role::detail},
	{"panel.kind.branch", panel_role::detail},
	{"panel.doc", panel_role::panel},
	{"panel.doc.border", panel_role::border},
	{"panel.scrollbar", panel_role::panel},
	{"panel.scrollbar.thumb", panel_role::scrollbar},
	{"panel.shadow", panel_role::panel},
	{"panel.scale.1", panel_role::panel},
	{"panel.scale.2", panel_role::scale_1},
	{"panel.scale.3", panel_role::panel},
	{"panel.scale.4", panel_role::scale_5},
	{"panel.scale.5", panel_role::panel},
}};

// One resolved pen per role, NOT YET LAYERED: a role's own colours and
// attributes. The renderer layers each over the row it paints on
// (`layer_pen`), so a detail on the panel background keeps the background.
struct panel_pens {
	std::array<style, panel_role_count> pen{};

	[[nodiscard]] const style& operator[](panel_role role) const noexcept {
		return pen[static_cast<std::size_t>(role)];
	}
	[[nodiscard]] style& operator[](panel_role role) noexcept {
		return pen[static_cast<std::size_t>(role)];
	}

	friend bool operator==(const panel_pens&, const panel_pens&) noexcept = default;
};

// `top` over `base`: a colour `top` leaves at the terminal default is
// `base`'s, and the attributes add.
[[nodiscard]] constexpr style layer_pen(const style& top, const style& base) noexcept {
	style out = base;
	if (top.fg.kind != color_kind::terminal_default)
		out.fg = top.fg;
	if (top.bg.kind != color_kind::terminal_default)
		out.bg = top.bg;
	out.attrs |= top.attrs;
	return out;
}

// The default theme's pens, with no user theme over them: own rows, then
// aliases (to the aliased role's default row), then parents.
[[nodiscard]] const panel_pens& default_panel_pens() noexcept;

// The pens a theme gives the roles. `ids` are the interned ids of the role
// names (0 for one never interned, which takes the default). A known id is the
// theme's (aliases included, `style_table::over`); an interned but unknown one
// - a user unbound it and it aliases nothing - falls back to its parent.
void resolve_panel_pens(const style_table& theme,
                        const std::array<std::uint32_t, panel_role_count>& ids,
                        panel_pens& out) noexcept;

enum class border_style : std::uint8_t { none, single, rounded, double_line, heavy, custom };

// Eight corner and edge glyphs and the four junctions a title, a tab strip or
// a doc box needs where it meets the frame.
struct border_glyphs {
	glyph_pair top_left, top, top_right, left, right, bottom_left, bottom, bottom_right;
	glyph_pair tee_left, tee_right, tee_down, tee_up;

	friend constexpr bool operator==(const border_glyphs&, const border_glyphs&) noexcept = default;
};

// The glyphs of a named style; `custom` and `none` answer `single`'s, and a
// caller asks `border_style::none` before drawing any.
[[nodiscard]] const border_glyphs& border_glyphs_of(border_style style) noexcept;

enum class panel_align : std::uint8_t { left, center, right };

// What a row's kind column shows: the theme's kind table (`theme.h`,
// `kind_glyphs`), letters by default (B4).
using panel_item_kind = item_kind;
inline constexpr std::size_t panel_item_kind_count = item_kind_count;

// The role a kind's marker wears.
[[nodiscard]] panel_role kind_role(panel_item_kind kind) noexcept;

// THE CHROME: the theme's non-colour half (ADR-0023 section 1).
struct panel_chrome {
	border_style border = border_style::none;
	border_glyphs custom{};
	panel_align title_align = panel_align::left;
	panel_align footer_align = panel_align::left;
	// Top, right, bottom, left.
	std::array<std::uint8_t, 4> padding{};
	bool scrollbar = false;
	glyph_pair track{"│", "|"};
	glyph_pair thumb{"▐", "#"};
	// The selection marker; empty is the reverse-video bar alone.
	glyph_pair marker{};
	// A one-cell offset shadow, painted with `panel.shadow`.
	bool shadow = false;

	friend constexpr bool operator==(const panel_chrome&, const panel_chrome&) noexcept = default;
};

// The theme's chrome when nothing overrides it: B11's default, no border and
// no scrollbar.
inline constexpr panel_chrome default_panel_chrome{};

// A PER-PANEL OVERRIDE (Neovim's border + winhighlight model): the fields
// whose bit is set replace the theme's for this panel only.
struct panel_chrome_override {
	enum field : std::uint32_t {
		border = 1u << 0,
		padding = 1u << 1,
		scrollbar = 1u << 2,
		marker = 1u << 3,
		shadow = 1u << 4,
		title_align = 1u << 5,
		footer_align = 1u << 6,
	};
	std::uint32_t set = 0;
	panel_chrome values{};

	friend constexpr bool operator==(const panel_chrome_override&,
	                                 const panel_chrome_override&) noexcept = default;
};

[[nodiscard]] panel_chrome resolve_chrome(const panel_chrome& theme,
                                          const panel_chrome_override& over) noexcept;

// ===========================================================================
// The window config.
// ===========================================================================

enum class panel_placement : std::uint8_t { below, above, floating };
enum class panel_relative : std::uint8_t { cursor, word_start, line, prompt };
enum class panel_anchor : std::uint8_t { nw, ne, sw, se };

// What a header or footer slot shows.
// `status` is the picker's header (#251): the label, two spaces and `N/T`, or
// `no matches`, in `panel.header`.
enum class panel_slot_kind : std::uint8_t { none, literal, label, tabs, position, hints, status };

struct panel_slot_spec {
	panel_slot_kind kind = panel_slot_kind::none;
	tl::small_string text;   // a literal's bytes
};

// The slots, left/centre/right of the header then of the footer.
enum class panel_slot : std::uint8_t {
	header_left,
	header_center,
	header_right,
	footer_left,
	footer_center,
	footer_right,
	count,
};

inline constexpr std::size_t panel_slot_count = static_cast<std::size_t>(panel_slot::count);

// THE WINDOW CONFIG IS DATA (ADR-0023 section 1), named after `nvim_open_win`.
struct panel_config {
	panel_placement placement = panel_placement::below;
	panel_relative relative = panel_relative::cursor;
	panel_anchor anchor = panel_anchor::nw;
	std::int16_t row = 0;
	std::int16_t column = 0;
	// The band default: half the screen at most (`pager_row_budget`'s rule).
	panel_axis height{{}, {}, {0, 500}};
	panel_axis width{};
	bool shrink = true;
	panel_chrome_override chrome{};
	std::int16_t zindex = 50;
	bool focusable = true;
	bool modal = false;
	bool transient = true;
	// The keymap pushed while the panel is focused; empty is none.
	tl::small_string keys;
	// `winhighlight`: an interned style id per role, 0 for the theme's.
	std::array<std::uint32_t, panel_role_count> styles{};
	// Whether the panel wears the `panel` pen's background. False is the
	// terminal's own background under every role that would have worn it: the
	// look the bands below the line have always had (the pager's and the
	// picker's, #138 and #251), kept for the built-in `history` and
	// `directories` panels.
	bool background = true;
	// What the rows are; the host interprets it. 0 is a static panel.
	std::uint32_t source = 0;
};

// ===========================================================================
// Components: a tree stored as a flat node array.
// ===========================================================================

// `tabs` is the view strip on a row of its own (the history panel's
// `Search | Inspect`, ADR-0023 step 5); the `tabs` slot draws the same strip
// in a header or footer.
enum class panel_component : std::uint8_t { box, list, text, input, tabs };
enum class box_axis : std::uint8_t { vertical, horizontal, stack };
enum class panel_formatter : std::uint8_t { text, duration, age, count, path };

inline constexpr std::uint16_t no_node = 0xFFFFu;

// One list column: a width rule (fixed, min/max, or flex when neither is set),
// an alignment, the formatter the host fills it through, and a theme scale.
struct panel_column {
	panel_axis width{};
	panel_align align = panel_align::left;
	panel_formatter format = panel_formatter::text;
	// Thresholds mapping a value to `panel.scale.1`..`.5`; unused when `scaled`
	// is false.
	std::array<std::int64_t, 4> scale{};
	bool scaled = false;
	// The role the cell wears under its own style id.
	panel_role role = panel_role::panel;
	// The cells between this column and the next (the completion popup's
	// group gap, #381). One is every other panel's gutter.
	std::uint8_t gap = 1;
	// A cell wider than the column ends in `…` (`.` in ASCII) rather than
	// being cut: the popup sets it on a column it narrowed.
	bool ellipsis = false;
};

// One node: a kind, its options, its parent and a child range. Children are
// CONTIGUOUS (`panel_tree::add` refuses otherwise), so a box reads its
// children as one run.
struct panel_node {
	panel_component kind = panel_component::box;
	std::uint16_t parent = no_node;
	std::uint16_t first_child = 0;
	std::uint16_t child_count = 0;
	// The node's size along its parent box's axis; neither end set is flex.
	panel_axis size{};

	// box
	box_axis axis = box_axis::vertical;
	bool border = false;

	// list
	std::uint16_t first_column = 0;
	std::uint16_t column_count = 0;
	bool bottom = false;      // `layout = bottom`: row 0 next to the input
	bool numbers = false;     // quick-pick labels 1..9 on the nearest rows
	bool kinds = false;       // the kind column
	bool multi_column = false; // the pager's row-major grid
	// A row is ONE line on screen whatever its cell holds (the picker's rule,
	// #251): a newline is drawn as a dim `↵` and a tab as a space.
	bool one_line = false;
	// Which column's text an accept takes.
	std::uint16_t value_column = 0;

	// text
	bool wrap = false;
	// Wrapped at the last space that fits rather than mid-word (the popup's
	// documentation window); a word longer than the line is still cut.
	bool wrap_words = false;
	panel_role text_role = panel_role::panel;

	// input
	bool input_on_line = true;  // on the edit line; else inside the panel
};

// A component tree plus its list columns.
class panel_tree {
public:
	// Appends a node under `parent` (`no_node` for the root, which must be
	// first). Refused - `no_node` answered - when the parent is not a box,
	// when the root is added twice, or when the parent's children would stop
	// being contiguous.
	std::uint16_t add(const panel_node& node, std::uint16_t parent = no_node);

	// Appends a column to list `node`; refused (false) for a node that is not a
	// list or whose columns would stop being contiguous.
	bool add_column(std::uint16_t node, const panel_column& column);
	// Which column an accept takes, on list `node`.
	void set_value_column(std::uint16_t node, std::uint16_t column) noexcept {
		if (node < _nodes.size())
			_nodes[node].value_column = column;
	}
	// Empties the tree and keeps its storage, for a tree rebuilt every paint
	// (the completion popup's, whose column widths follow its candidates).
	void clear() noexcept {
		_nodes.clear();
		_columns.clear();
	}

	[[nodiscard]] const tl::vector<panel_node>& nodes() const noexcept { return _nodes; }
	[[nodiscard]] const tl::vector<panel_column>& columns() const noexcept { return _columns; }
	[[nodiscard]] bool empty() const noexcept { return _nodes.empty(); }

private:
	tl::vector<panel_node> _nodes;
	tl::vector<panel_column> _columns;
};

// A view (atuin's tabs): a tree plus a source. `name` is its tab label.
struct panel_view_def {
	tl::small_string name;
	panel_tree tree;
	std::uint32_t source = 0;
};

// ===========================================================================
// Definitions: config time, on the registry.
// ===========================================================================

// ONE ACTION'S OPTION SET (ADR-0023 section 6, step 5): `history_search` and
// `history_up` open the same panel with sets of their own. `builtin` is B9's
// for the action, `own` what the user gave the action (`own_set` says which
// options), and `resolved` the three layered - built-in, then the user's
// defaults for the panel, then the action's own - which is what an open reads.
struct panel_action_options {
	tl::small_string action;
	panel_options builtin;
	panel_options own;
	std::uint32_t own_set = 0;
	panel_options resolved;
};

struct panel_definition {
	tl::small_string name;
	panel_config config;
	tl::vector<panel_view_def> views;
	std::array<panel_slot_spec, panel_slot_count> slots{};
	// KEY HINTS, derived when the keymap or the definition changes and never at
	// paint: `<key>: label, ...` for every entry of the panel's keymap whose
	// action has a hint label.
	tl::small_string hints;
	// The option set an open gets when its action brings none of its own
	// (ADR-0023 section 6): `builtin_options` under the user's defaults.
	panel_options options;
	panel_options builtin_options;
	// The user's defaults for every action (`lesh.panels.history{...}`'s
	// top level), the options `user_set` names.
	panel_options user;
	std::uint32_t user_set = 0;
	tl::vector<panel_action_options> actions;

	// The set `action` opens with: its own entry's, else `options`.
	[[nodiscard]] const panel_options& options_for(std::string_view action) const noexcept {
		for (const panel_action_options& one : actions)
			if (std::string_view{one.action} == action)
				return one.resolved;
		return options;
	}
	[[nodiscard]] panel_action_options* action_entry(std::string_view action) noexcept {
		for (panel_action_options& one : actions)
			if (std::string_view{one.action} == action)
				return &one;
		return nullptr;
	}
	// `options` and every action's `resolved`, from the layers.
	void resolve_options() noexcept;
	// ROWS THROUGH THE PICKER'S LANE (#251): `want_picker`, one text per row,
	// into `state::picker`, which is this panel's slot. The built-in `history`
	// and `directories` panels, until their hosts answer `want_panel`.
	bool picker_lane = false;
};

// THE PICKER'S LOOK AS A PANEL (#251, ADR-0023 step 4): a header row with the
// `status` slot and one list of one column, one line per row, on the
// terminal's own background. Into `def`'s views and slots; its config is the
// caller's. The `history` and `directories` definitions are made with it.
void make_picker_panel(panel_definition& def);

// That look under the default config: what a picker draws as when the layout
// was handed no definition (a test's input, a state whose definition is gone).
[[nodiscard]] const panel_definition& default_picker_panel();

// THE HISTORY PANEL'S FULL LOOK (ADR-0023 step 5), for an option set that is
// not Ctrl-R's plain list: `base`'s config and hints, then
//   - a header row, the status on the left and, with `hints`, the key hints
//     on the right;
//   - with `tabs`, the `Search | Inspect` strip;
//   - the list: `options.columns`, a `>` marker, numbers 1-9 with `numbers`,
//     row 0 at the bottom with `reverse`;
//   - with the query in the panel, a query row, `[ GLOBAL ] query`, nearest
//     the list's row 0: under the list when reversed, over it otherwise.
// View 1 (Inspect) keeps the header, the strip and the query row and puts a
// text node where the list was. Config time for the layout: rebuilt only
// when the options change, never per paint.
void make_history_panel(panel_definition& def, const panel_definition& base,
                        const panel_options& options);

// The rows the history panel's chrome takes under `options` (header, strip,
// query row): what a band's height adds to its list rows.
[[nodiscard]] std::uint16_t history_chrome_rows(const panel_options& options) noexcept;

// The theme scale for a duration column: under 1s, 10s, 1m, 5m, and past.
inline constexpr std::array<std::int64_t, 4> duration_scale{1'000, 10'000, 60'000, 300'000};

// The hint label an action carries (`exit`, `run`, ...), or empty.
[[nodiscard]] std::string_view panel_action_hint(std::string_view action) noexcept;

// `<key>: label, <key>: label` for `map`'s entries whose action has a hint,
// in the keymap's order. Into `out`, cleared first.
void derive_hints(const keymap& map, tl::small_string& out);

// The definitions, by id (index + 1). Redefining a name keeps its id.
class panel_registry {
public:
	// Defines (or redefines) `name`; answers its id.
	std::uint32_t define(std::string_view name, const panel_config& config);

	[[nodiscard]] panel_definition* find(std::uint32_t id) noexcept {
		return id == 0 || id > _defs.size() ? nullptr : &_defs[id - 1];
	}
	[[nodiscard]] const panel_definition* find(std::uint32_t id) const noexcept {
		return id == 0 || id > _defs.size() ? nullptr : &_defs[id - 1];
	}
	[[nodiscard]] std::uint32_t id_of(std::string_view name) const noexcept;
	[[nodiscard]] std::size_t size() const noexcept { return _defs.size(); }

	// The interned ids of the role names, filled on the first define.
	std::array<std::uint32_t, panel_role_count> role_ids{};
	bool roles_interned = false;

private:
	tl::vector<panel_definition> _defs;
};

// ===========================================================================
// Formatters: run when the window is FILLED, never at paint.
// ===========================================================================

// `1.2s`, `350ms`, `2m05s`, `1h02m`. Into `out`, cleared first.
void format_duration(std::int64_t milliseconds, tl::small_string& out);
// `now`, `45s ago`, `3m ago`, `5h ago`, `3d ago`, `2w ago`, `1y ago`.
void format_age(std::int64_t seconds, tl::small_string& out);
// `999`, `1.2k`, `34k`, `1.2M`.
void format_count(std::int64_t value, tl::small_string& out);

// The scale role `value` lands on under `column`'s thresholds: `scale.1`
// below the first, `scale.5` at or past the last. `column.role` when the
// column is not scaled.
[[nodiscard]] panel_role scale_role(const panel_column& column, std::int64_t value) noexcept;

// ===========================================================================
// Placement (ADR-0023 section 3).
// ===========================================================================

// The most rows a band may take: `height` against the screen, with `available`
// rows left (the edit line keeps one). Shrinking bands are measured first and
// rendered at most this tall.
[[nodiscard]] std::uint16_t band_rows(const panel_config& config, std::uint16_t terminal_rows,
                                      std::uint16_t available, std::uint16_t content) noexcept;

// Where a float goes.
struct float_placement {
	bool shown = false;
	rect at{};                // screen coordinates
	std::uint16_t grow = 0;   // rows past `frame_rows` the frame must grow by
	bool flipped = false;
};

// THE FLOAT RULE, the overlay's generalised by anchor and constraint. The
// anchor point is the TOP-LEFT CORNER of cell (`anchor_row`, `anchor_column`)
// moved by the config's `row`/`col`; the config's corner sits on it. Tried in
// order:
//   1. the requested corner, which may grow the frame downward (never past the
//      terminal's height);
//   2. the same size, flipped vertically, into rows the frame already owns;
//   3. shrunk toward `min_height` in the requested direction;
//   4. shrunk in the flipped direction, into owned rows;
//   5. not shown.
// Horizontally it shifts left to stay on screen. It never goes above row 0:
// rows above the frame's origin are scrollback.
[[nodiscard]] float_placement place_float(const panel_config& config, std::uint16_t content_rows,
                                          std::uint16_t content_columns, std::uint16_t anchor_row,
                                          std::uint16_t anchor_column, std::uint16_t frame_rows,
                                          std::uint16_t terminal_rows,
                                          std::uint16_t terminal_columns) noexcept;

// ===========================================================================
// Rendering a panel into a surface of its own.
// ===========================================================================

// One wrapped line of `text` from byte `at`, at most `columns` cells: whole
// clusters, and with `words` up to the last space that fits when the rest does
// not (a word longer than the line is cut). `end` is where the line's bytes
// stop, `next` where the following line starts (past that space).
struct wrap_cut {
	std::size_t end = 0;
	std::size_t next = 0;
};
[[nodiscard]] wrap_cut wrap_line(std::string_view text, std::size_t at, int columns,
                                 const grapheme::width_policy& policy, bool words);

// Everything a panel's picture depends on, borrowed for one paint.
struct panel_paint {
	const panel_definition* definition = nullptr;
	const panel_slot_state* slot = nullptr;
	const panel_window* window = nullptr;
	const panel_pens* pens = nullptr;          // null: the default pens
	const panel_chrome* chrome = nullptr;      // null: the default chrome
	const style_table* theme = nullptr;        // a cell's style id; null: none
	const kind_glyphs* kinds = nullptr;        // the theme's kind table; null: letters
	bool ascii = false;
	bool focused = false;
	grapheme::width_policy width{};
};

struct panel_size {
	std::uint16_t rows = 0;
	std::uint16_t columns = 0;
};

// The panel's natural size, chrome included, no wider than `max_columns`.
[[nodiscard]] panel_size measure_panel(const panel_paint& paint, std::uint16_t max_columns);

// The picture, `rows` x `columns` (the shadow, when on, inside that), into
// `into`, which is resized and cleared - its cells reused (#293).
void render_panel(surface& into, cluster_pool& pool, const panel_paint& paint,
                  std::uint16_t rows, std::uint16_t columns);

// How many list rows a panel `rows` tall shows once its chrome is paid for:
// the window the editor asks the host for.
[[nodiscard]] std::uint16_t panel_list_rows(const panel_definition& definition,
                                            const panel_chrome& chrome, std::uint16_t rows) noexcept;

// Copies `from` into `into` at `at`'s corner, under `clip`. A float's copy
// also blanks a wide cluster it cut in half at either edge, so every row stays
// a well-formed grid.
// The rows and columns `definition`'s chrome takes under `theme` (border,
// padding, header and footer rows, shadow): what a client that sizes its own
// content adds to get the panel's outer size.
[[nodiscard]] panel_size panel_chrome_size(const panel_definition& definition,
                                           const panel_chrome& theme) noexcept;

// THE COMPLETION POPUP'S PLACEMENT (#381, ADR-0023 section 3 and B3). Frame
// coordinates throughout: `anchor_row` is the frame row of the completed
// word, `left` the column the popup's left edge wants, `frame_rows` the frame
// before the popup.
//
// `popup_side::below`, THE DEFAULT (owner, 2026-12-21): always under the word.
// With the frame's screen row known (`frame_top`, B15), the whole popup when
// the free rows below hold it; else shrunk to those rows, but never under
// `popup_min_rows` (or its own height when shorter) - the frame grows past
// the screen's bottom by the shortfall, which scrolls the screen by exactly
// that and no more. With the row unknown, the whole popup, which may scroll
// the screen by all of it.
//
// `popup_side::above`, step 3's rule (B3 and B15 as decided then), by the
// space on screen on each side of the word:
// 1. BELOW when the rows under the word hold the whole popup;
// 2. else ABOVE when the rows above it on screen do. Rows the frame owns go
//    first (a multi-line buffer, a reserve made earlier in the line); the
//    rest is a RESERVE, `reserve` rows the caller adds above the edit line
//    by scrolling the screen that much, so the prompt keeps its row;
// 3. else the side with more rows, the popup shrunk to them.
// Nothing scrolls to make room when either side fits. With the row unknown:
// above only into rows the frame owns, else below, growing the frame and
// shrunk to the screen.
//
// OVER THE OUTPUT (#406), before either rule: `over_rows` is how many rows
// directly above the frame's top the host has saved and can restore (a
// save-under, `src/ui/rex/save_under.h`). When the rows under the word cannot
// hold the whole popup and `over_rows` can, it goes there, `over` set: `at` is
// then `{0, column, height, width}` with the row meaning nothing - the popup's
// bottom row is the screen row just above the frame's top - and the popup is
// NOT part of the frame: the host paints it. Its width stops one column short
// of the screen's last.
inline constexpr std::uint16_t popup_min_rows = 3;
inline constexpr std::uint16_t no_frame_top = 0xFFFFu;
struct popup_placement {
	bool shown = false;
	bool above = false;
	bool over = false;          // over the saved rows above the frame (#406)
	rect at{};                  // frame coordinates, AFTER the reserve is added
	std::uint16_t grow = 0;     // rows past `frame_rows` below
	std::uint16_t reserve = 0;  // rows to add above the edit line
	friend constexpr bool operator==(const popup_placement&, const popup_placement&) noexcept = default;
};
[[nodiscard]] popup_placement place_popup(std::uint16_t height, std::uint16_t width,
                                          std::uint16_t anchor_row, int left,
                                          std::uint16_t frame_rows, std::uint16_t frame_top,
                                          std::uint16_t terminal_rows,
                                          std::uint16_t terminal_columns,
                                          popup_side side = popup_side::below,
                                          std::uint16_t over_rows = 0) noexcept;

void composite(surface& into, const surface& from, const rect& at, const rect& clip,
               bool repair_edges) noexcept;

} // namespace lesh::leshper
