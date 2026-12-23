#include "leshper/panel.h"

#include "leshper/keymap.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <string_view>

namespace lesh::leshper {

namespace {

constexpr std::uint16_t clamp_u16(int value) noexcept {
	return static_cast<std::uint16_t>(std::clamp(value, 0, 0xFFFF));
}

// `v` under `axis`'s min and max, MIN WINNING.
std::uint16_t clamp_to(const panel_axis& axis, std::uint16_t total, std::uint16_t v) noexcept {
	if (axis.max.set())
		v = std::min(v, axis.max.of(total));
	if (axis.min.set())
		v = std::max(v, axis.min.of(total));
	return v;
}

int width_of(std::string_view text, const grapheme::width_policy& policy) {
	return grapheme::string_width(text, policy);
}

// The most children a box lays out, and the most columns a list has. A tree
// wider than this draws its first ones; the arrays below live on the stack.
constexpr std::size_t most_children = 16;

} // namespace

// ===========================================================================
// Geometry.
// ===========================================================================

rect intersect(const rect& a, const rect& b) noexcept {
	const int top = std::max<int>(a.row, b.row);
	const int left = std::max<int>(a.column, b.column);
	const int bottom = std::min(a.bottom(), b.bottom());
	const int right = std::min(a.right(), b.right());
	if (bottom <= top || right <= left)
		return rect{a.row, a.column, 0, 0};
	return rect{clamp_u16(top), clamp_u16(left), clamp_u16(bottom - top), clamp_u16(right - left)};
}

std::uint16_t clip_write(surface& into, cluster_pool& pool, const rect& clip, std::uint16_t row,
                         std::uint16_t column, std::string_view text, const style& pen,
                         const grapheme::width_policy& policy, bool measure_cut) {
	if (row < clip.row || row >= clip.bottom() || clip.empty())
		return clamp_u16(column + width_of(text, policy));
	// A clip that runs to the surface's right edge, entered inside it: the
	// surface cuts there by the same rule (a cluster that does not fit is not
	// drawn), so one walk does, rather than a fit walk and then the write's.
	// The picker's rows on a band are exactly this, every slice of every row.
	if (!measure_cut && column >= clip.column && clip.right() >= into.columns())
		return into.write(pool, row, column, text, pen, policy);
	int col = column;
	std::size_t at = 0;
	// Clusters left of the clip are skipped whole: a wide one cut by the left
	// edge leaves its visible half blank rather than drawing half a glyph.
	// Printable ASCII is one column and its own cluster (#301), the shortcut
	// `string_width` and `surface::write` take: a history entry is mostly that.
	while (at < text.size() && col < clip.column) {
		if (grapheme::is_lone_printable_ascii(text, at)) {
			++col;
			++at;
			continue;
		}
		const std::size_t next = grapheme::next_boundary(text, at);
		col += grapheme::cluster_width_general(text.substr(at, next - at), policy);
		at = next;
	}
	const std::size_t begin = at;
	const int begin_column = col;
	while (at < text.size()) {
		if (grapheme::is_lone_printable_ascii(text, at)) {
			if (col + 1 > clip.right())
				break;
			++col;
			++at;
			continue;
		}
		const std::size_t next = grapheme::next_boundary(text, at);
		const int one = grapheme::cluster_width_general(text.substr(at, next - at), policy);
		if (col + one > clip.right())
			break;
		col += one;
		at = next;
	}
	if (at > begin && begin_column < into.columns() && row < into.rows())
		(void)into.write(pool, row, static_cast<std::uint16_t>(begin_column),
		                 text.substr(begin, at - begin), pen, policy);
	if (at < text.size()) {
		// Cut at the right edge: past it, unmeasured, when the caller only
		// lays out inside the clip.
		if (!measure_cut)
			return clamp_u16(std::max(col + 1, clip.right()));
		col += width_of(text.substr(at), policy);
	}
	return clamp_u16(col);
}

void clip_fill(surface& into, const rect& clip, std::uint16_t row, std::uint16_t from,
               std::uint16_t to, const style& pen) noexcept {
	if (row < clip.row || row >= clip.bottom() || row >= into.rows())
		return;
	const int begin = std::max<int>(from, clip.column);
	const int end = std::min({static_cast<int>(to), clip.right(), static_cast<int>(into.columns())});
	if (begin >= end)
		return;
	cell* const line = into.touch_run(row, static_cast<std::uint16_t>(begin), static_cast<std::uint16_t>(end));
	for (int c = begin; c < end; ++c) {
		cell& one = line[c];
		one = blank_cell;
		one.pen = pen;
	}
}

// ===========================================================================
// Size.
// ===========================================================================

std::uint16_t resolve_axis(const panel_axis& axis, std::uint16_t total, std::uint16_t available,
                           std::uint16_t content, bool shrink) noexcept {
	std::uint16_t want = 0;
	if (axis.fixed.set())
		want = axis.fixed.of(total);
	else if (shrink)
		want = content;
	else if (axis.max.set())
		want = axis.max.of(total);
	else
		want = available;
	want = clamp_to(axis, total, want);
	return std::min(want, available);
}

void distribute(const panel_axis* sizes, const std::uint16_t* natural, const bool* flex,
                std::size_t count, std::uint16_t total, std::uint16_t room,
                std::uint16_t* out, const std::uint8_t* order) noexcept {
	count = std::min(count, most_children);
	std::array<bool, most_children> frozen{};
	for (std::size_t i = 0; i < count; ++i) {
		out[i] = 0;
		if (sizes[i].fixed.set()) {
			out[i] = clamp_to(sizes[i], total, sizes[i].fixed.of(total));
			frozen[i] = true;
		} else if (!flex[i]) {
			out[i] = clamp_to(sizes[i], total, natural[i]);
			frozen[i] = true;
		}
	}
	// The flex shares: split what is left, freeze any a min or max moved, and
	// split the rest again. Each pass freezes at least one child or ends.
	for (std::size_t pass = 0; pass <= count; ++pass) {
		int used = 0;
		std::size_t open = 0;
		for (std::size_t i = 0; i < count; ++i) {
			if (frozen[i])
				used += out[i];
			else
				++open;
		}
		if (open == 0)
			break;
		const int left = std::max(0, static_cast<int>(room) - used);
		const int share = left / static_cast<int>(open);
		int extra = left % static_cast<int>(open);
		bool moved = false;
		for (std::size_t i = 0; i < count; ++i) {
			if (frozen[i])
				continue;
			const int mine = share + (extra > 0 ? 1 : 0);
			if (extra > 0)
				--extra;
			const std::uint16_t clamped = clamp_to(sizes[i], total, clamp_u16(mine));
			out[i] = clamped;
			if (clamped != mine) {
				frozen[i] = true;
				moved = true;
			}
		}
		if (!moved)
			break;
	}
	// More than the room - mins that won, or naturals too wide - is taken back
	// from the last children first.
	int sum = 0;
	for (std::size_t i = 0; i < count; ++i)
		sum += out[i];
	for (std::size_t k = 0; k < count && sum > room; ++k) {
		const std::size_t i = order != nullptr ? order[k] : count - 1 - k;
		if (i >= count)
			continue;
		const int take = std::min<int>(out[i], sum - room);
		out[i] = static_cast<std::uint16_t>(out[i] - take);
		sum -= take;
	}
}

// ===========================================================================
// The theme.
// ===========================================================================

const panel_pens& default_panel_pens() noexcept {
	static const panel_pens made = [] {
		panel_pens out;
		for (std::size_t r = 0; r < panel_role_count; ++r) {
			const std::uint16_t row = role_row_of(ui_component::panel, static_cast<panel_role>(r));
			if (const style* pen = default_pen_of(row)) {
				out.pen[r] = *pen;
				continue;
			}
			out.pen[r] = r == 0 ? style{} : out[panel_roles[r].parent];
		}
		return out;
	}();
	return made;
}

void resolve_panel_pens(const style_table& theme,
                        const std::array<std::uint32_t, panel_role_count>& ids,
                        panel_pens& out) noexcept {
	const panel_pens& defaults = default_panel_pens();
	for (std::size_t r = 0; r < panel_role_count; ++r) {
		const std::uint32_t id = ids[r];
		if (id == 0)
			out.pen[r] = defaults.pen[r];
		else if (theme.knows(id))
			out.pen[r] = theme.over(id, style{});
		else
			out.pen[r] = r == 0 ? style{} : out[panel_roles[r].parent];
	}
}

const border_glyphs& border_glyphs_of(border_style which) noexcept {
	static constexpr border_glyphs single{
		{"┌", "+"}, {"─", "-"}, {"┐", "+"}, {"│", "|"}, {"│", "|"}, {"└", "+"}, {"─", "-"},
		{"┘", "+"}, {"├", "+"}, {"┤", "+"}, {"┬", "+"}, {"┴", "+"}};
	static constexpr border_glyphs rounded{
		{"╭", "+"}, {"─", "-"}, {"╮", "+"}, {"│", "|"}, {"│", "|"}, {"╰", "+"}, {"─", "-"},
		{"╯", "+"}, {"├", "+"}, {"┤", "+"}, {"┬", "+"}, {"┴", "+"}};
	static constexpr border_glyphs double_line{
		{"╔", "+"}, {"═", "="}, {"╗", "+"}, {"║", "|"}, {"║", "|"}, {"╚", "+"}, {"═", "="},
		{"╝", "+"}, {"╠", "+"}, {"╣", "+"}, {"╦", "+"}, {"╩", "+"}};
	static constexpr border_glyphs heavy{
		{"┏", "+"}, {"━", "-"}, {"┓", "+"}, {"┃", "|"}, {"┃", "|"}, {"┗", "+"}, {"━", "-"},
		{"┛", "+"}, {"┣", "+"}, {"┫", "+"}, {"┳", "+"}, {"┻", "+"}};
	switch (which) {
		case border_style::rounded: return rounded;
		case border_style::double_line: return double_line;
		case border_style::heavy: return heavy;
		case border_style::none:
		case border_style::single:
		case border_style::custom: break;
	}
	return single;
}

panel_role kind_role(panel_item_kind kind) noexcept {
	switch (kind) {
		case panel_item_kind::command: return panel_role::kind_command;
		case panel_item_kind::file: return panel_role::kind_file;
		case panel_item_kind::directory: return panel_role::kind_directory;
		case panel_item_kind::executable: return panel_role::kind_executable;
		case panel_item_kind::symlink: return panel_role::kind_symlink;
		case panel_item_kind::option: return panel_role::kind_option;
		case panel_item_kind::variable: return panel_role::kind_variable;
		case panel_item_kind::branch: return panel_role::kind_branch;
		case panel_item_kind::none:
		case panel_item_kind::count: break;
	}
	return panel_role::detail;
}

panel_chrome resolve_chrome(const panel_chrome& theme, const panel_chrome_override& over) noexcept {
	panel_chrome out = theme;
	const panel_chrome& v = over.values;
	if ((over.set & panel_chrome_override::border) != 0) {
		out.border = v.border;
		out.custom = v.custom;
	}
	if ((over.set & panel_chrome_override::padding) != 0)
		out.padding = v.padding;
	if ((over.set & panel_chrome_override::scrollbar) != 0)
		out.scrollbar = v.scrollbar;
	if ((over.set & panel_chrome_override::scrollbar_glyphs) != 0) {
		out.track = v.track;
		out.thumb = v.thumb;
	}
	if ((over.set & panel_chrome_override::marker) != 0)
		out.marker = v.marker;
	if ((over.set & panel_chrome_override::shadow) != 0)
		out.shadow = v.shadow;
	if ((over.set & panel_chrome_override::title_align) != 0)
		out.title_align = v.title_align;
	if ((over.set & panel_chrome_override::footer_align) != 0)
		out.footer_align = v.footer_align;
	return out;
}

// ===========================================================================
// Components.
// ===========================================================================

std::uint16_t panel_tree::add(const panel_node& node, std::uint16_t parent) {
	const auto index = static_cast<std::uint16_t>(_nodes.size());
	if (index == no_node)
		return no_node;
	if (parent == no_node) {
		if (!_nodes.empty())
			return no_node;
	} else {
		if (parent >= _nodes.size() || _nodes[parent].kind != panel_component::box)
			return no_node;
		panel_node& owner = _nodes[parent];
		if (owner.child_count == 0)
			owner.first_child = index;
		else if (owner.first_child + owner.child_count != index)
			return no_node;
		++owner.child_count;
	}
	panel_node& added = _nodes.emplace_back(node);
	added.parent = parent;
	added.first_child = 0;
	added.child_count = 0;
	added.first_column = 0;
	added.column_count = 0;
	return index;
}

bool panel_tree::add_column(std::uint16_t node, const panel_column& column) {
	if (node >= _nodes.size() || _nodes[node].kind != panel_component::list)
		return false;
	panel_node& list = _nodes[node];
	const auto at = static_cast<std::uint16_t>(_columns.size());
	if (list.column_count == 0)
		list.first_column = at;
	else if (list.first_column + list.column_count != at)
		return false;
	_columns.push_back(column);
	++list.column_count;
	return true;
}

// ===========================================================================
// Definitions and hints.
// ===========================================================================

std::string_view panel_action_hint(std::string_view action) noexcept {
	struct row {
		std::string_view action;
		std::string_view hint;
	};
	static constexpr row hints[] = {
		{"panel_close", "exit"},          {"panel_accept", "edit"},
		{"panel_accept_line", "run"},     {"panel_view_next", "view"},
		{"panel_cycle_filter", "filter"},
		// The picker keymaps' (#251), so a `history` header that shows hints
		// follows a rebinding of them as it does of the panel actions.
		{"picker_cancel", "exit"},        {"picker_accept", "edit"},
		{"picker_accept_line", "run"},    {"picker_cycle_filter", "filter"},
		{"panel_pick", "pick"},
	};
	for (const row& one : hints)
		if (one.action == action)
			return one.hint;
	return {};
}

void derive_hints(const keymap& map, tl::small_string& out) {
	out.clear();
	// ONE KEY PER LABEL, the first the keymap lists: Enter and Ctrl-J both
	// run, and the header says so once.
	// The key a label shows is its most nameable: Enter, Esc or Tab, then any
	// key without a modifier, then the first; the labels in the order their
	// first key is listed.
	struct chosen {
		std::string_view hint;
		tl::small_string key;
		int rank = 3;
	};
	std::array<chosen, 8> labels{};
	std::size_t count = 0;
	const auto rank_of = [](std::string_view key) {
		if (key == "<enter>" || key == "<esc>" || key == "<tab>")
			return 0;
		if (key.size() > 3 && key[0] == '<' && key[2] == '-')
			return 2;
		return key == "<nl>" ? 2 : 1;
	};
	for (const keymap::entry& one : map.entries()) {
		const std::string_view hint = panel_action_hint(one.action);
		if (hint.empty())
			continue;
		tl::small_string key = render_key_notation(one.keys);
		for (char& c : key)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		if (std::string_view{key} == "<c-m>" || std::string_view{key} == "<cr>")
			key.assign("<enter>");
		const int rank = rank_of(key);
		std::size_t at = 0;
		while (at < count && labels[at].hint != hint)
			++at;
		if (at == count) {
			if (count == labels.size())
				continue;
			labels[count++].hint = hint;
		}
		if (rank < labels[at].rank) {
			labels[at].rank = rank;
			labels[at].key = std::move(key);
		}
	}
	for (std::size_t i = 0; i < count; ++i) {
		if (!out.empty())
			out.append(", ");
		out.append(labels[i].key);
		out.append(": ");
		out.append(labels[i].hint);
	}
}

std::uint32_t panel_registry::define(std::string_view name, const panel_config& config) {
	std::uint32_t id = id_of(name);
	if (id == 0) {
		_defs.emplace_back();
		id = static_cast<std::uint32_t>(_defs.size());
	}
	panel_definition& made = _defs[id - 1];
	made = panel_definition{};
	made.name.assign(name);
	made.config = config;
	return id;
}

std::uint32_t panel_registry::id_of(std::string_view name) const noexcept {
	for (std::size_t i = 0; i < _defs.size(); ++i)
		if (std::string_view{_defs[i].name} == name)
			return static_cast<std::uint32_t>(i + 1);
	return 0;
}

void make_picker_panel(panel_definition& def) {
	def.config.background = false;
	def.views.clear();
	panel_node list;
	list.kind = panel_component::list;
	list.one_line = true;
	(void)def.views.emplace_back().tree.add(list);
	def.slots = {};
	def.slots[static_cast<std::size_t>(panel_slot::header_left)].kind = panel_slot_kind::status;
}

const panel_definition& default_picker_panel() {
	static const panel_definition made = [] {
		panel_definition def;
		make_picker_panel(def);
		return def;
	}();
	return made;
}

namespace {
// The list node's accept column, set after its columns are known.
void tree_value_column(panel_tree& tree, std::uint16_t node, std::uint16_t column) noexcept {
	tree.set_value_column(node, column);
}
} // namespace

// ===========================================================================
// The history panel's option set and full look (ADR-0023 step 5).
// ===========================================================================

namespace {

struct field_name {
	std::string_view name;
	panel_field field;
};
// The column names `lesh.panels.history{ columns = ... }` takes.
constexpr field_name field_names[] = {
	{"duration", panel_field::duration}, {"age", panel_field::age},
	{"exit", panel_field::status},       {"cwd", panel_field::path},
	{"command", panel_field::command},
};

constexpr std::string_view filter_names[] = {"global", "session", "directory"};
constexpr std::string_view query_names[] = {"empty", "line", "prefix"};

bool parse_bool(std::string_view value, bool& out) noexcept {
	if (value == "true") {
		out = true;
		return true;
	}
	if (value == "false") {
		out = false;
		return true;
	}
	return false;
}

// A decimal in [low, high].
bool parse_count(std::string_view value, std::uint32_t low, std::uint32_t high,
                 std::uint32_t& out) noexcept {
	const numeric_result parsed = parse_integer(value, numeric_site::panel_option);
	if (parsed.status != numeric_parse::ok || parsed.value < low || parsed.value > high)
		return false;
	out = static_cast<std::uint32_t>(parsed.value);
	return true;
}

// `0.35` or `1.0`: a fraction in (0, 1], as thousandths.
bool parse_fraction(std::string_view value, std::uint16_t& out) noexcept {
	const std::size_t dot = value.find('.');
	if (dot == std::string_view::npos || dot == 0 || value.size() > 8)
		return false;
	std::uint32_t whole = 0;
	if (!parse_count(value.substr(0, dot), 0, 1, whole))
		return false;
	// Thousandths: up to three digits after the point, padded on the right.
	const std::string_view digits = value.substr(dot + 1);
	if (digits.empty() || digits.size() > 3)
		return false;
	std::uint32_t part = 0;
	if (!parse_count(digits, 0, 999, part))
		return false;
	for (std::size_t i = digits.size(); i < 3; ++i)
		part *= 10;
	const std::uint32_t permille = whole * 1000 + part;
	if (permille == 0 || permille > 1000)
		return false;
	out = static_cast<std::uint16_t>(permille);
	return true;
}

void put_count(tl::small_string& out, std::uint32_t v) {
	char digits[12];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v != 0);
	while (n > 0)
		out.push_back(digits[--n]);
}

} // namespace

std::uint32_t parse_panel_option(panel_options& into, std::string_view name,
                                 std::string_view value, bool* known, row_fields fields) noexcept {
	if (known != nullptr)
		*known = true;
	std::uint32_t n = 0;
	if (name == "row") {
		// A preset's name or a template (#414); one option with `columns`.
		row_template made;
		if (!compile_row_template(value, fields, made).ok)
			return 0;
		into.row = made;
		return option_columns;
	}
	if (name == "height") {
		if (!parse_count(value, 1, 1000, n))
			return 0;
		into.height = static_cast<std::uint16_t>(n);
		return option_height;
	}
	if (name == "max_height") {
		std::uint16_t permille = 0;
		if (parse_fraction(value, permille)) {
			into.max_cells = 0;
			into.max_permille = permille;
			return option_max_height;
		}
		if (!parse_count(value, 2, 1000, n))
			return 0;
		into.max_cells = static_cast<std::uint16_t>(n);
		into.max_permille = 0;
		return option_max_height;
	}
	if (name == "placement") {
		if (value != "below" && value != "above")
			return 0;
		into.above = value == "above";
		return option_placement;
	}
	if (name == "input") {
		if (value != "line" && value != "panel")
			return 0;
		into.input_on_line = value == "line";
		return option_input;
	}
	if (name == "filter") {
		for (std::size_t i = 0; i < std::size(filter_names); ++i)
			if (value == filter_names[i]) {
				into.filter = static_cast<std::uint32_t>(i);
				return option_filter;
			}
		return 0;
	}
	if (name == "query") {
		for (std::size_t i = 0; i < std::size(query_names); ++i)
			if (value == query_names[i]) {
				into.query = static_cast<panel_query>(i);
				return option_query;
			}
		return 0;
	}
	if (name == "columns") {
		// `duration,age,command`: each known, none twice, at least one.
		std::array<panel_field, panel_field_count> columns{};
		std::size_t count = 0;
		std::size_t at = 0;
		while (at <= value.size()) {
			const std::size_t comma = value.find(',', at);
			const std::string_view one =
				value.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
			bool found = false;
			for (const field_name& f : field_names) {
				if (f.name != one)
					continue;
				for (std::size_t i = 0; i < count; ++i)
					if (columns[i] == f.field)
						return 0;
				if (count == panel_field_count)
					return 0;
				columns[count++] = f.field;
				found = true;
			}
			if (!found)
				return 0;
			if (comma == std::string_view::npos)
				break;
			at = comma + 1;
		}
		if (count == 0)
			return 0;
		into.columns = columns;
		for (std::size_t i = count; i < panel_field_count; ++i)
			into.columns[i] = panel_field::command;
		into.column_count = static_cast<std::uint8_t>(count);
		into.row = row_template{};
		return option_columns;
	}
	struct flag {
		std::string_view name;
		bool panel_options::*field;
		std::uint32_t bit;
	};
	static constexpr flag flags[] = {
		{"reverse", &panel_options::reverse, option_reverse},
		{"numbers", &panel_options::numbers, option_numbers},
		{"hints", &panel_options::hints, option_hints},
		{"tabs", &panel_options::tabs, option_tabs},
	};
	for (const flag& one : flags) {
		if (name != one.name)
			continue;
		bool v = false;
		if (!parse_bool(value, v))
			return 0;
		into.*one.field = v;
		return one.bit;
	}
	if (known != nullptr)
		*known = false;
	return 0;
}

bool format_panel_option(const panel_options& from, std::string_view name, tl::small_string& out,
                         row_fields fields) {
	out.clear();
	if (name == "row") {
		struct put_into {
			tl::small_string& out;
			void put(std::string_view bytes) { out.append(bytes); }
		} sink{out};
		spell_row_template(from.effective_row(), fields, sink);
	} else if (name == "columns" && !from.row.empty()) {
		// A template's fields, as `columns` names them.
		for (std::size_t i = 0; i < from.row.count; ++i) {
			const row_item& one = from.row.items[i];
			if (one.literal())
				continue;
			if (!out.empty())
				out.push_back(',');
			for (const field_name& f : field_names)
				if (static_cast<std::uint8_t>(f.field) == one.field)
					out.append(f.name);
		}
	} else if (name == "height") {
		put_count(out, from.height);
	} else if (name == "max_height") {
		if (from.max_cells != 0) {
			put_count(out, from.max_cells);
		} else {
			const std::uint32_t permille = from.max_permille == 0 ? 500 : from.max_permille;
			put_count(out, permille / 1000);
			out.push_back('.');
			const char digits[3] = {static_cast<char>('0' + permille / 100 % 10),
			                        static_cast<char>('0' + permille / 10 % 10),
			                        static_cast<char>('0' + permille % 10)};
			std::size_t keep = 3;
			while (keep > 1 && digits[keep - 1] == '0')
				--keep;
			out.append(std::string_view{digits, keep});
		}
	} else if (name == "placement") {
		out.append(from.above ? "above" : "below");
	} else if (name == "input") {
		out.append(from.input_on_line ? "line" : "panel");
	} else if (name == "filter") {
		if (from.filter < std::size(filter_names))
			out.append(filter_names[from.filter]);
		else
			put_count(out, from.filter);
	} else if (name == "query") {
		out.append(query_names[static_cast<std::size_t>(from.query)]);
	} else if (name == "columns") {
		for (std::size_t i = 0; i < from.column_count && i < panel_field_count; ++i) {
			if (i != 0)
				out.push_back(',');
			for (const field_name& f : field_names)
				if (f.field == from.columns[i])
					out.append(f.name);
		}
	} else if (name == "reverse" || name == "numbers" || name == "hints" || name == "tabs") {
		const bool v = name == "reverse"   ? from.reverse
		               : name == "numbers" ? from.numbers
		               : name == "hints"   ? from.hints
		                                   : from.tabs;
		out.append(v ? "true" : "false");
	} else {
		return false;
	}
	return true;
}

void copy_panel_options(panel_options& into, const panel_options& from, std::uint32_t bits) noexcept {
	if ((bits & option_height) != 0)
		into.height = from.height;
	if ((bits & option_max_height) != 0) {
		into.max_cells = from.max_cells;
		into.max_permille = from.max_permille;
	}
	if ((bits & option_placement) != 0)
		into.above = from.above;
	if ((bits & option_input) != 0)
		into.input_on_line = from.input_on_line;
	if ((bits & option_filter) != 0)
		into.filter = from.filter;
	if ((bits & option_reverse) != 0)
		into.reverse = from.reverse;
	if ((bits & option_numbers) != 0)
		into.numbers = from.numbers;
	if ((bits & option_hints) != 0)
		into.hints = from.hints;
	if ((bits & option_tabs) != 0)
		into.tabs = from.tabs;
	if ((bits & option_query) != 0)
		into.query = from.query;
	if ((bits & option_columns) != 0) {
		into.columns = from.columns;
		into.column_count = from.column_count;
		into.row = from.row;
	}
}

void panel_definition::resolve_options() noexcept {
	options = builtin_options;
	copy_panel_options(options, user, user_set);
	for (panel_action_options& one : actions) {
		one.resolved = one.builtin;
		copy_panel_options(one.resolved, user, user_set);
		copy_panel_options(one.resolved, one.own, one.own_set);
	}
}

std::uint16_t history_chrome_rows(const panel_options& options) noexcept {
	return options.chrome_rows();
}

void make_history_panel(panel_definition& def, const panel_definition& base,
                        const panel_options& options) {
	def.name.assign(base.name);
	def.config = base.config;
	def.config.chrome.set |= panel_chrome_override::marker;
	def.config.chrome.values.marker = glyph_pair{">", ">"};
	def.hints.assign(base.hints);
	def.options = options;
	def.picker_lane = base.picker_lane;
	def.slots = {};
	def.slots[static_cast<std::size_t>(panel_slot::header_left)].kind = panel_slot_kind::status;
	if (options.hints)
		def.slots[static_cast<std::size_t>(panel_slot::header_right)].kind = panel_slot_kind::hints;

	if (def.views.size() != 2)
		def.views.resize(2);
	def.views[0].name.assign("Search");
	def.views[1].name.assign("Inspect");
	for (std::size_t v = 0; v < 2; ++v) {
		panel_tree& tree = def.views[v].tree;
		tree.clear();
		panel_node root;
		root.kind = panel_component::box;
		root.axis = box_axis::vertical;
		const std::uint16_t top = tree.add(root);
		panel_node one_row;
		one_row.size.fixed.cells = 1;
		const bool input = !options.input_on_line;
		panel_node query = one_row;
		query.kind = panel_component::input;
		query.input_on_line = false;
		if (input && !options.reverse)
			(void)tree.add(query, top);
		if (options.tabs) {
			panel_node strip = one_row;
			strip.kind = panel_component::tabs;
			(void)tree.add(strip, top);
		}
		if (v == 0) {
			panel_node list;
			list.kind = panel_component::list;
			list.one_line = true;
			list.bottom = options.reverse;
			list.numbers = options.numbers;
			const std::uint16_t at = tree.add(list, top);
			// THE ROW TEMPLATE'S ITEMS ARE THE COLUMNS (#414): a field's width
			// rule and alignment are its own, its role the template's, and a
			// literal is a column as wide as its text.
			const row_template row = options.effective_row();
			for (std::size_t c = 0; c < row.count; ++c) {
				const row_item& item = row.items[c];
				panel_column column;
				column.gap = item.gap;
				column.styled = item.styled;
				column.pen = item.pen;
				const bool named = item.role != row_role_own && item.role != row_role_kind;
				const auto affixes = static_cast<std::uint16_t>(
					item.affixed() ? width_of(row.prefix(item), grapheme::width_policy{})
					                     + width_of(row.postfix(item), grapheme::width_policy{})
					               : 0);
				if (item.literal()) {
					column.width.fixed.cells =
						static_cast<std::uint16_t>(width_of(row.text(item), grapheme::width_policy{}));
					if (named)
						column.role = static_cast<panel_role>(item.role);
					(void)tree.add_column(at, column);
					continue;
				}
				switch (static_cast<panel_field>(item.field)) {
					case panel_field::command:
						list.value_column = static_cast<std::uint16_t>(c);
						break;
					case panel_field::duration:
						column.width.max.cells = static_cast<std::uint16_t>(7 + affixes);
						column.align = panel_align::right;
						column.format = panel_formatter::duration;
						column.scale = duration_scale;
						column.scaled = true;
						column.role = panel_role::scale_1;
						break;
					case panel_field::age:
						column.width.max.cells = static_cast<std::uint16_t>(8 + affixes);
						column.align = panel_align::right;
						column.format = panel_formatter::age;
						break;
					case panel_field::status:
						column.width.max.cells = static_cast<std::uint16_t>(4 + affixes);
						column.align = panel_align::right;
						column.format = panel_formatter::count;
						break;
					case panel_field::path:
						column.width.max.permille = 300;
						column.format = panel_formatter::path;
						break;
				}
				if (named) {
					column.role = static_cast<panel_role>(item.role);
					column.scaled = false;
				}
				// THE TYPE SLOT (#431) over the field's own rule: a fixed width
				// replaces it, `fill` drops its bounds and takes the room left,
				// and a `min` or `max` given replaces that bound. Widths count
				// the prefix and postfix.
				if (item.typed()) {
					const auto extent = [](const row_extent& e) { return panel_extent{e.cells, e.permille}; };
					if (item.width.set())
						column.width = panel_axis{extent(item.width), {}, {}};
					if (item.fill) {
						column.width = {};
						column.fill = true;
					}
					if (item.min.set())
						column.width.min = extent(item.min);
					if (item.max.set())
						column.width.max = extent(item.max);
					column.ellipsis = item.cut == row_cut::ellipsis;
					column.shrink = item.shrink;
				}
				(void)tree.add_column(at, column);
			}
			tree_value_column(tree, at, list.value_column);
		} else {
			panel_node text;
			text.kind = panel_component::text;
			(void)tree.add(text, top);
		}
		if (input && options.reverse)
			(void)tree.add(query, top);
	}
}

// ===========================================================================
// Formatters.
// ===========================================================================

namespace {

// Decimal digits of `v` (non-negative) onto `out`, zero-padded to `pad`. No
// printf: a format string is one more import for the release binary to carry.
void put(tl::small_string& out, long long v, int pad = 0) {
	char digits[24];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v != 0);
	for (; n < pad; ++n)
		digits[n] = '0';
	while (n > 0)
		out.push_back(digits[--n]);
}

void put(tl::small_string& out, std::string_view text) { out.append(text); }

// `whole`, then `.tenth` when `tenth` is given, then `unit`.
void number_unit(tl::small_string& out, long long whole, std::string_view unit, long long tenth = -1) {
	out.clear();
	put(out, whole);
	if (tenth >= 0) {
		out.push_back('.');
		put(out, tenth);
	}
	put(out, unit);
}

// `major` `unit1` `minor` (two digits) `unit2`: 2m05s, 1h07m.
void two_units(tl::small_string& out, long long major, char unit1, long long minor, char unit2) {
	out.clear();
	put(out, major);
	out.push_back(unit1);
	put(out, minor, 2);
	out.push_back(unit2);
}

} // namespace

void format_duration(std::int64_t ms, tl::small_string& out) {
	const long long v = ms < 0 ? 0 : ms;
	if (v < 1000)
		number_unit(out, v, "ms");
	else if (v < 60'000)
		number_unit(out, v / 1000, "s", (v % 1000) / 100);
	else if (v < 3'600'000)
		two_units(out, v / 60'000, 'm', (v % 60'000) / 1000, 's');
	else
		two_units(out, v / 3'600'000, 'h', (v % 3'600'000) / 60'000, 'm');
}

void format_age(std::int64_t seconds, tl::small_string& out) {
	const long long s = seconds < 0 ? 0 : seconds;
	if (s < 1) {
		out.clear();
		put(out, "now");
	} else if (s < 60)
		number_unit(out, s, "s ago");
	else if (s < 3600)
		number_unit(out, s / 60, "m ago");
	else if (s < 86'400)
		number_unit(out, s / 3600, "h ago");
	else if (s < 7 * 86'400)
		number_unit(out, s / 86'400, "d ago");
	else if (s < 365 * 86'400)
		number_unit(out, s / (7 * 86'400), "w ago");
	else
		number_unit(out, s / (365 * 86'400), "y ago");
}

void format_count(std::int64_t value, tl::small_string& out) {
	const long long v = value < 0 ? 0 : value;
	if (v < 1000)
		number_unit(out, v, "");
	else if (v < 10'000)
		number_unit(out, v / 1000, "k", (v % 1000) / 100);
	else if (v < 1'000'000)
		number_unit(out, v / 1000, "k");
	else if (v < 10'000'000)
		number_unit(out, v / 1'000'000, "M", (v % 1'000'000) / 100'000);
	else
		number_unit(out, v / 1'000'000, "M");
}

panel_role scale_role(const panel_column& column, std::int64_t value) noexcept {
	if (!column.scaled)
		return column.role;
	std::size_t step = 0;
	while (step < column.scale.size() && value >= column.scale[step])
		++step;
	return static_cast<panel_role>(static_cast<std::size_t>(panel_role::scale_1) + step);
}

// ===========================================================================
// Placement.
// ===========================================================================

std::uint16_t band_rows(const panel_config& config, std::uint16_t terminal_rows,
                        std::uint16_t available, std::uint16_t content) noexcept {
	return resolve_axis(config.height, terminal_rows, available, content, config.shrink);
}

float_placement place_float(const panel_config& config, std::uint16_t content_rows,
                            std::uint16_t content_columns, std::uint16_t anchor_row,
                            std::uint16_t anchor_column, std::uint16_t frame_rows,
                            std::uint16_t terminal_rows, std::uint16_t terminal_columns) noexcept {
	float_placement out;
	const std::uint16_t height =
		resolve_axis(config.height, terminal_rows, terminal_rows, content_rows, config.shrink);
	const std::uint16_t width = resolve_axis(config.width, terminal_columns, terminal_columns,
	                                         content_columns, config.shrink);
	if (height == 0 || width == 0)
		return out;
	const std::uint16_t least =
		std::max<std::uint16_t>(1, config.height.min.set()
		                               ? std::min(config.height.min.of(terminal_rows), height)
		                               : height);

	const bool down = config.anchor == panel_anchor::nw || config.anchor == panel_anchor::ne;
	// The anchor POINT: a grid line, the top-left corner of the anchor cell
	// moved by the offset. Flipping mirrors it about the anchor cell, so a
	// popup one row below the line flips to end one row above it.
	const int point = static_cast<int>(anchor_row) + config.row;
	const int mirrored = 2 * static_cast<int>(anchor_row) + 1 - point;

	// A candidate: `rows` tall, from `edge` going down (top edge) or up
	// (bottom edge). `limit` is the lowest row it may reach.
	const auto fits = [&](int edge, bool downward, int rows, int limit, int& top) {
		top = downward ? edge : edge - rows;
		return rows > 0 && top >= 0 && top + rows <= limit;
	};
	int top = 0;
	int rows = height;
	bool placed = false;
	if (fits(point, down, height, terminal_rows, top)) {
		placed = true;
	} else if (fits(mirrored, !down, height, frame_rows, top)) {
		placed = true;
		out.flipped = true;
	} else {
		const int room = down ? static_cast<int>(terminal_rows) - point : point;
		rows = std::min<int>(height, room);
		if (rows >= least && fits(point, down, rows, terminal_rows, top)) {
			placed = true;
		} else {
			const int flipped_room = !down ? static_cast<int>(frame_rows) - mirrored : mirrored;
			rows = std::min<int>(height, flipped_room);
			if (rows >= least && fits(mirrored, !down, rows, frame_rows, top)) {
				placed = true;
				out.flipped = true;
			}
		}
	}
	if (!placed)
		return float_placement{};

	const bool leftward = config.anchor == panel_anchor::ne || config.anchor == panel_anchor::se;
	const int point_column = static_cast<int>(anchor_column) + config.column;
	int left = leftward ? point_column - width : point_column;
	if (left + width > terminal_columns)
		left = static_cast<int>(terminal_columns) - width;
	if (left < 0)
		left = 0;

	out.shown = true;
	out.at = rect{clamp_u16(top), clamp_u16(left), clamp_u16(rows),
	              std::min(width, terminal_columns)};
	const int bottom = top + rows;
	out.grow = bottom > frame_rows ? clamp_u16(bottom - frame_rows) : 0;
	return out;
}

popup_placement place_popup(std::uint16_t height, std::uint16_t width, std::uint16_t anchor_row,
                            int left, std::uint16_t frame_rows, std::uint16_t frame_top,
                            std::uint16_t terminal_rows, std::uint16_t terminal_columns,
                            popup_side side, std::uint16_t over_rows,
                            std::uint16_t chrome_rows, popup_stands stands) noexcept {
	popup_placement out;
	if (height == 0 || width == 0 || terminal_rows == 0 || terminal_columns == 0)
		return out;
	const bool row_known = frame_top != no_frame_top && frame_top < terminal_rows;
	const int room_below = static_cast<int>(terminal_rows) - frame_top - (anchor_row + 1);
	const bool stays_below = stands == popup_stands::below && row_known
	                         && room_below >= std::min<int>(height, popup_min_rows + chrome_rows);
	// OVER THE OUTPUT (#406), either side's first choice after "below, whole":
	// the host saved the rows directly above the frame and can put them back,
	// so a popup the rows under the word cannot hold opens over them instead
	// of scrolling or shrinking. Never onto the last column - a glyph there is
	// what sets a row's soft-wrap flag, and the restore must not disturb it.
	if (over_rows != 0 && row_known && terminal_columns >= 2 && !stays_below) {
		if ((room_below < height || stands == popup_stands::over) && over_rows >= height && frame_top >= height) {
			const auto wide = static_cast<std::uint16_t>(
				std::min<int>(width, static_cast<int>(terminal_columns) - 1));
			int at = left;
			if (at + wide > terminal_columns - 1)
				at = static_cast<int>(terminal_columns) - 1 - wide;
			if (at < 0)
				at = 0;
			out.shown = true;
			out.over = true;
			out.at = rect{0, static_cast<std::uint16_t>(at), height, wide};
			return out;
		}
	}
	// NEVER THE LAST COLUMN (#381 follow-up): a cell written there leaves the
	// terminal's wrap pending, and a box edge there is the one a resize or a
	// narrower terminal's margin eats first.
	const std::uint16_t usable =
		terminal_columns > 1 ? static_cast<std::uint16_t>(terminal_columns - 1) : terminal_columns;
	const std::uint16_t wide = std::min(width, usable);
	if (left + wide > usable)
		left = static_cast<int>(usable) - wide;
	if (left < 0)
		left = 0;
	const auto column = static_cast<std::uint16_t>(left);
	const auto put_above = [&](std::uint16_t rows, std::uint16_t reserve) {
		out.shown = true;
		out.above = true;
		out.reserve = reserve;
		const auto anchor = static_cast<std::uint16_t>(anchor_row + reserve);
		out.at = rect{static_cast<std::uint16_t>(anchor - rows), column, rows, wide};
		return out;
	};

	const int below_top = anchor_row + 1;
	const auto put_below = [&](int rows) {
		out.shown = true;
		out.at = rect{static_cast<std::uint16_t>(below_top), column,
		              static_cast<std::uint16_t>(rows), wide};
		const int bottom = below_top + rows;
		out.grow = bottom > frame_rows ? static_cast<std::uint16_t>(bottom - frame_rows) : 0;
		return out;
	};

	// BELOW, THE DEFAULT (owner, 2026-12-21). Never more rows than fit under
	// the word with the frame scrolled to the screen's top.
	if (side == popup_side::below) {
		const int most = static_cast<int>(terminal_rows) - below_top;
		if (most < 1)
			return popup_placement{};
		int rows = std::min<int>(height, most);
		if (frame_top != no_frame_top && frame_top < terminal_rows) {
			// The free rows, and at least the floor: the shortfall scrolls.
			const int free_below = static_cast<int>(terminal_rows) - frame_top - below_top;
			const int floor = std::min<int>(height, popup_min_rows + chrome_rows);
			rows = std::min(rows, std::max(free_below, floor));
		}
		return put_below(rows);
	}

	// THE SCREEN ROW KNOWN (B3 as the owner settled it, B15): by the space on
	// each side of the word, on screen.
	//   1. below, when the rows under the word hold the whole popup;
	//   2. else above, when the rows above the word on screen hold it - the
	//      frame's own rows first, then a reserve the loop makes by scrolling
	//      the screen, so the prompt keeps its row;
	//   3. else the side with more rows, the popup shrunk to them.
	// Nothing scrolls to make room when either side fits.
	if (frame_top != no_frame_top && frame_top < terminal_rows) {
		const int free_below = static_cast<int>(terminal_rows) - frame_top - below_top;
		const int free_above = static_cast<int>(frame_top) + anchor_row;
		const auto above_with = [&](int rows) {
			const int reserve = std::max(0, rows - static_cast<int>(anchor_row));
			return put_above(static_cast<std::uint16_t>(rows), static_cast<std::uint16_t>(reserve));
		};
		if (stays_below)
			return put_below(std::min<int>(height, free_below));
		if (stands == popup_stands::above && free_above >= height)
			return above_with(height);
		if (free_below >= height)
			return put_below(height);
		if (free_above >= height)
			return above_with(height);
		if (free_below >= free_above && free_below >= 1)
			return put_below(free_below);
		if (free_above >= 1)
			return above_with(free_above);
		return popup_placement{};
	}

	// THE SCREEN ROW UNKNOWN: above only into rows the frame already owns,
	// else below, growing the frame (a scroll at the screen's bottom, as the
	// below menu does), shrunk to the screen.
	if (anchor_row >= height)
		return put_above(height, 0);
	const int rows = std::min<int>(height, static_cast<int>(terminal_rows) - below_top);
	if (rows >= 1)
		return put_below(rows);
	// The last resort: whatever the frame owns above.
	if (anchor_row >= 1)
		return put_above(anchor_row, 0);
	return popup_placement{};
}

// ===========================================================================
// Rendering.
// ===========================================================================

namespace {

// The rows the chrome takes from the top and the bottom, and the columns from
// each side.
struct chrome_box {
	std::uint16_t top = 0, bottom = 0, left = 0, right = 0;
	bool header_row = false;
	bool footer_row = false;
};

bool slots_used(const panel_definition& def, std::size_t from) noexcept {
	for (std::size_t i = from; i < from + 3; ++i)
		if (def.slots[i].kind != panel_slot_kind::none)
			return true;
	return false;
}

chrome_box chrome_of(const panel_definition& def, border_style border,
                     const std::array<std::uint8_t, 4>& padding) noexcept {
	chrome_box box;
	const bool framed = border != border_style::none;
	const bool header = slots_used(def, 0);
	const bool footer = slots_used(def, 3);
	box.top = static_cast<std::uint16_t>((framed ? 1 : 0) + padding[0]);
	box.right = static_cast<std::uint16_t>((framed ? 1 : 0) + padding[1]);
	box.bottom = static_cast<std::uint16_t>((framed ? 1 : 0) + padding[2]);
	box.left = static_cast<std::uint16_t>((framed ? 1 : 0) + padding[3]);
	// Unframed, a header or footer is a row of its own (ADR-0023: "drawn in
	// the border, or as rows when border = none").
	if (!framed && header) {
		++box.top;
		box.header_row = true;
	}
	if (!framed && footer) {
		++box.bottom;
		box.footer_row = true;
	}
	return box;
}

chrome_box chrome_of(const panel_definition& def, const panel_chrome& chrome) noexcept {
	return chrome_of(def, chrome.border, chrome.padding);
}

// The chrome fields that size and shape a panel, read from the theme's chrome
// and the definition's override where they are - `resolve_chrome` without the
// copy of every glyph, for the paths that run each paint.
struct chrome_fields {
	border_style border = border_style::none;
	std::array<std::uint8_t, 4> padding{};
	bool scrollbar = false;
	bool shadow = false;
	glyph_pair marker{};
};

chrome_fields chrome_fields_of(const panel_chrome& theme, const panel_chrome_override& over) noexcept {
	chrome_fields out{theme.border, theme.padding, theme.scrollbar, theme.shadow, theme.marker};
	const panel_chrome& v = over.values;
	if ((over.set & panel_chrome_override::border) != 0)
		out.border = v.border;
	if ((over.set & panel_chrome_override::padding) != 0)
		out.padding = v.padding;
	if ((over.set & panel_chrome_override::scrollbar) != 0)
		out.scrollbar = v.scrollbar;
	if ((over.set & panel_chrome_override::marker) != 0)
		out.marker = v.marker;
	if ((over.set & panel_chrome_override::shadow) != 0)
		out.shadow = v.shadow;
	return out;
}

// Decimal `v` at `out`; answers the end. No printf: this is every Ctrl-R
// repaint's header, and a format string's parse was a measurable share of it.
char* put_decimal(char* out, std::size_t v) noexcept {
	char digits[24];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v != 0);
	while (n > 0)
		*out++ = digits[--n];
	return out;
}

// The status slot's suffix: "  no matches", or "  N/T" with N the selection.
std::string_view status_text(char (&where)[64], const panel_paint& paint) noexcept {
	const std::size_t total = paint.window == nullptr ? 0 : paint.window->total;
	if (total == 0) {
		constexpr std::string_view none = "  no matches";
		std::memcpy(where, none.data(), none.size());
		return std::string_view{where, none.size()};
	}
	const std::size_t at = paint.slot == nullptr ? 0 : paint.slot->selected + 1;
	char* end = where;
	*end++ = ' ';
	*end++ = ' ';
	end = put_decimal(end, at);
	*end++ = '/';
	end = put_decimal(end, total);
	return std::string_view{where, static_cast<std::size_t>(end - where)};
}

const panel_view_def* view_of(const panel_paint& paint) noexcept {
	if (paint.definition == nullptr || paint.definition->views.empty())
		return nullptr;
	const std::uint16_t at = paint.slot == nullptr ? 0 : paint.slot->view;
	return &paint.definition->views[at < paint.definition->views.size() ? at : 0];
}

// One paint's worth of context, so the recursive renderers take one argument.
struct painter {
	surface& into;
	cluster_pool& pool;
	const panel_paint& paint;
	const panel_tree& tree;
	panel_pens pens;
	panel_chrome chrome;
	clip_stack clips;

	[[nodiscard]] style base() const noexcept { return pens[panel_role::panel]; }
	[[nodiscard]] style on(panel_role role, const style& under) const noexcept {
		return layer_pen(pens[role], under);
	}
	[[nodiscard]] const grapheme::width_policy& width() const noexcept { return paint.width; }

	// A cell's own pen: its style id through the theme over its column's role.
	[[nodiscard]] style cell_pen(std::uint32_t style_id, panel_role role, const style& row) const {
		style own = pens[role];
		if (style_id != 0 && paint.theme != nullptr)
			own = paint.theme->over(style_id, own);
		return layer_pen(own, row);
	}

	void write(std::uint16_t row, std::uint16_t column, std::string_view text, const style& pen) {
		(void)clip_write(into, pool, clips.top(), row, column, text, pen, width());
	}

	// One slice of a cell, all of it matched or none of it. With `newline`
	// set the row is one line whatever the slice holds (`one_line`, the
	// picker's rule): a newline is a `↵` in `newline` and a tab a space.
	std::uint16_t slice(std::uint16_t row, std::uint16_t at, std::string_view text,
	                    const style& pen, const style* newline) {
		// Laid out inside the cell's clip only, so a cut is not measured.
		const rect& clip = clips.top();
		if (newline == nullptr)
			return clip_write(into, pool, clip, row, at, text, pen, width(), false);
		while (!text.empty() && at < clip.right()) {
			std::size_t stop = 0;
			while (stop < text.size() && text[stop] != '\n' && text[stop] != '\t')
				++stop;
			if (stop > 0)
				at = clip_write(into, pool, clip, row, at, text.substr(0, stop), pen, width(), false);
			if (stop == text.size())
				break;
			at = text[stop] == '\n'
			         ? clip_write(into, pool, clip, row, at, "↵", *newline, width(), false)
			         : clip_write(into, pool, clip, row, at, " ", pen, width(), false);
			text.remove_prefix(stop + 1);
		}
		return at;
	}

	// `text` in `[column, column + room)`, aligned, its spans in the match pen.
	void cell_text(std::uint16_t row, std::uint16_t column, std::uint16_t room,
	               std::string_view text, const panel_span* spans, std::size_t span_count,
	               panel_align align, const style& pen, const style* newline = nullptr,
	               bool ellipsis = false) {
		if (room == 0)
			return;
		int start = column;
		// Measured only to align, or to know a cut: left needs no width.
		const int wide = align != panel_align::left || ellipsis ? width_of(text, width()) : 0;
		if (align != panel_align::left && wide < room)
			start += align == panel_align::right ? room - wide : (room - wide) / 2;
		// A CUT CELL ENDS IN AN ELLIPSIS: the text gets one cell less and the
		// last cell says there was more.
		if (ellipsis && wide > room && room >= 2) {
			write(row, static_cast<std::uint16_t>(column + room - 1), paint.ascii ? "." : "…", pen);
			--room;
		}
		if (!clips.push(rect{row, column, 1, room}))
			return;
		const style matched = on(panel_role::match, pen);
		std::uint16_t at = clamp_u16(start);
		std::size_t from = 0;
		const int right = clips.top().right();
		for (std::size_t s = 0; s < span_count && at < right; ++s) {
			const std::size_t begin = std::min<std::size_t>(spans[s].start, text.size());
			const std::size_t end = std::min<std::size_t>(spans[s].end, text.size());
			if (begin > from)
				at = slice(row, at, text.substr(from, begin - from), pen, newline);
			if (end > begin)
				at = slice(row, at, text.substr(begin, end - begin), matched, newline);
			from = std::max(from, end);
		}
		if (from < text.size() && at < right)
			(void)slice(row, at, text.substr(from), pen, newline);
		clips.pop();
	}

	void frame(const rect& area, panel_role role) {
		const border_glyphs& g = chrome.border == border_style::custom
		                             ? chrome.custom
		                             : border_glyphs_of(chrome.border);
		const bool ascii = paint.ascii;
		const style pen = on(role, base());
		if (area.rows < 2 || area.columns < 2)
			return;
		const auto last_row = static_cast<std::uint16_t>(area.bottom() - 1);
		const auto last_column = static_cast<std::uint16_t>(area.right() - 1);
		write(area.row, area.column, g.top_left.pick(ascii), pen);
		write(area.row, last_column, g.top_right.pick(ascii), pen);
		write(last_row, area.column, g.bottom_left.pick(ascii), pen);
		write(last_row, last_column, g.bottom_right.pick(ascii), pen);
		// AN EDGE IS ONE GLYPH REPEATED (#381 follow-up: the popup's default box
		// is drawn every key): segmented, measured and interned once, then the
		// cell copied along the edge - when it is one column wide and the whole
		// edge is inside the clip. Otherwise each cell is written.
		const rect& clip = clips.top();
		const auto edge = [&](std::uint16_t row, std::uint16_t column, std::uint16_t count, bool across,
		                      std::string_view glyph) {
			if (count == 0)
				return;
			write(row, column, glyph, pen);
			const auto end_row = static_cast<std::uint16_t>(across ? row + 1 : row + count);
			const auto end_column = static_cast<std::uint16_t>(across ? column + count : column + 1);
			const bool inside = row >= clip.row && end_row <= clip.bottom() && column >= clip.column
			                    && end_column <= clip.right() && end_column <= into.columns()
			                    && end_row <= into.rows();
			const cell first = into.at(row, column);
			if (!inside || first.width != 1) {
				for (std::uint16_t i = 1; i < count; ++i)
					write(across ? row : static_cast<std::uint16_t>(row + i),
					      across ? static_cast<std::uint16_t>(column + i) : column, glyph, pen);
				return;
			}
			for (std::uint16_t i = 1; i < count; ++i)
				into.at(across ? row : static_cast<std::uint16_t>(row + i),
				        across ? static_cast<std::uint16_t>(column + i) : column) = first;
		};
		const auto inner_columns = static_cast<std::uint16_t>(area.columns - 2);
		const auto inner_rows = static_cast<std::uint16_t>(area.rows - 2);
		edge(area.row, static_cast<std::uint16_t>(area.column + 1), inner_columns, true, g.top.pick(ascii));
		edge(last_row, static_cast<std::uint16_t>(area.column + 1), inner_columns, true, g.bottom.pick(ascii));
		edge(static_cast<std::uint16_t>(area.row + 1), area.column, inner_rows, false, g.left.pick(ascii));
		edge(static_cast<std::uint16_t>(area.row + 1), last_column, inner_rows, false, g.right.pick(ascii));
	}

	// The text of a slot, into `scratch` when it has to be made.
	std::string_view slot_text(const panel_slot_spec& spec, tl::small_string& scratch) const {
		switch (spec.kind) {
			case panel_slot_kind::none: return {};
			case panel_slot_kind::literal: return spec.text;
			case panel_slot_kind::label:
				return paint.window == nullptr ? std::string_view{} : std::string_view{paint.window->label};
			case panel_slot_kind::hints: return paint.definition->hints;
			case panel_slot_kind::position: {
				const std::size_t total = paint.window == nullptr ? 0 : paint.window->total;
				const std::size_t at = paint.slot == nullptr || total == 0 ? 0 : paint.slot->selected + 1;
				char text[48];
				const int length = std::snprintf(text, sizeof(text), "%zu/%zu", at, total);
				scratch.assign(text, length > 0 ? static_cast<std::size_t>(length) : 0);
				return scratch;
			}
			case panel_slot_kind::tabs:
			case panel_slot_kind::status: break;
		}
		return {};
	}

	// THE PICKER'S HEADER (#251): the label, then `  N/T` or `  no matches`,
	// the second half formatted into `where` - every keystroke's repaint, so
	// a stack buffer and two writes, never a string.
	std::string_view status_suffix(char (&where)[64]) const { return status_text(where, paint); }

	[[nodiscard]] static panel_role slot_role(panel_slot_kind kind, bool header) noexcept {
		switch (kind) {
			case panel_slot_kind::label: return panel_role::mode;
			case panel_slot_kind::hints: return panel_role::hint;
			case panel_slot_kind::position: return panel_role::number;
			case panel_slot_kind::tabs: return panel_role::tab;
			case panel_slot_kind::status: return panel_role::header;
			case panel_slot_kind::literal:
			case panel_slot_kind::none: break;
		}
		return header ? panel_role::title : panel_role::footer;
	}

	// The tab strip: every view's name, the active one in `tab.active`.
	void tabs(std::uint16_t row, std::uint16_t column, std::uint16_t right) {
		const panel_definition& def = *paint.definition;
		const std::uint16_t active = paint.slot == nullptr ? 0 : paint.slot->view;
		std::uint16_t at = column;
		for (std::size_t v = 0; v < def.views.size() && at < right; ++v) {
			if (v != 0)
				at = clip_write(into, pool, clips.top(), row, at, " | ", on(panel_role::tab, base()),
				                width());
			const panel_role role = v == active ? panel_role::tab_active : panel_role::tab;
			at = clip_write(into, pool, clips.top(), row, at, def.views[v].name,
			                on(role, base()), width());
		}
	}

	// Three slots on `row`, between `left` and `right`.
	void slots(std::uint16_t row, std::uint16_t left, std::uint16_t right, std::size_t first,
	           bool header) {
		if (right <= left)
			return;
		const panel_definition& def = *paint.definition;
		const std::uint16_t room = static_cast<std::uint16_t>(right - left);
		if (!clips.push(rect{row, left, 1, room}))
			return;
		// The column after the left slot's text: a right slot that would
		// reach it is cut back to the items that fit (ADR-0023 step 5).
		std::uint16_t used = left;
		for (std::size_t i = 0; i < 3; ++i) {
			const panel_slot_spec& spec = def.slots[first + i];
			if (spec.kind == panel_slot_kind::none)
				continue;
			if (spec.kind == panel_slot_kind::tabs) {
				tabs(row, left, right);
				continue;
			}
			if (spec.kind == panel_slot_kind::status) {
				const std::string_view label =
					paint.window == nullptr ? std::string_view{} : std::string_view{paint.window->label};
				char where[64];
				const std::string_view suffix = status_suffix(where);
				// Measured only to centre or right-align: the picker's header is
				// the left slot, drawn every frame, and its label is not ASCII
				// (`history · global`).
				int at = left;
				if (i != 0) {
					const int wide = width_of(label, width()) + width_of(suffix, width());
					at = i == 1 ? left + std::max(0, (room - wide) / 2)
					            : std::max<int>(left, right - wide);
				}
				const style pen = on(panel_role::header, base());
				const std::uint16_t after = clip_write(into, pool, clips.top(), row, clamp_u16(at),
				                                       label, pen, width(), false);
				const std::uint16_t end =
					clip_write(into, pool, clips.top(), row, after, suffix, pen, width(), false);
				if (i == 0)
					used = end;
				continue;
			}
			tl::small_string scratch;
			std::string_view text = slot_text(spec, scratch);
			int wide = width_of(text, width());
			int at = left;
			if (i == 1) {
				at = left + std::max(0, (room - wide) / 2);
			} else if (i == 2) {
				// HINTS ARE A LIST: drop whole items from its end until it fits
				// two columns clear of the left slot, or drop it all.
				const int floor = used == left ? left : used + 2;
				while (wide > right - floor && spec.kind == panel_slot_kind::hints) {
					const std::size_t comma = text.rfind(", ");
					text = comma == std::string_view::npos ? std::string_view{} : text.substr(0, comma);
					wide = width_of(text, width());
				}
				at = std::max<int>(floor, right - wide);
			}
			const style pen = on(slot_role(spec.kind, header), base());
			const std::uint16_t end = clip_write(into, pool, clips.top(), row, clamp_u16(at), text, pen,
			                                     width(), false);
			if (i == 0)
				used = end;
		}
		clips.pop();
	}

	// A cell's link (OSC 8, #410): the columns of a `width`-wide column at
	// `at` that `text` takes as `align` places it, under the clip.
	void link_cell(std::uint16_t line, std::uint16_t at, std::uint16_t width, std::string_view text,
	               panel_align align, std::string_view uri) {
		const int taken = std::min<int>(width, width_of(text, this->width()));
		int begin = at;
		if (align == panel_align::right)
			begin = at + width - taken;
		else if (align == panel_align::center)
			begin = at + (width - taken) / 2;
		const rect& clip = clips.top();
		if (line < clip.row || line >= clip.bottom())
			return;
		const int from = std::max<int>(begin, clip.column);
		const int to = std::min<int>(begin + taken, clip.right());
		if (to > from)
			into.add_link(line, static_cast<std::uint16_t>(from), static_cast<std::uint16_t>(to), uri);
	}

	// THE LIST: rows of columns, or the pager's grid.
	void list(const panel_node& node, const rect& area) {
		const panel_window* window = paint.window;
		if (window == nullptr || area.empty())
			return;
		if (node.multi_column) {
			grid(area);
			return;
		}
		rect body = area;
		// The scrollbar takes the last column when the list is longer than it.
		const bool bar = chrome.scrollbar && window->total > body.rows && body.columns > 1;
		if (bar)
			--body.columns;

		const std::string_view marker = chrome.marker.pick(paint.ascii);
		const std::uint16_t marker_width =
			marker.empty() ? 0 : clamp_u16(width_of(marker, width()) + 1);
		const std::uint16_t number_width = node.numbers ? 2 : 0;
		const std::uint16_t kind_width = node.kinds ? 2 : 0;
		const std::uint16_t prefix = static_cast<std::uint16_t>(marker_width + number_width + kind_width);

		// The column widths, from what the visible rows hold.
		const std::size_t shown =
			std::min<std::size_t>(window->row_count(), static_cast<std::size_t>(body.rows));
		const std::size_t count = std::min<std::size_t>(std::max<std::size_t>(node.column_count, 1), most_children);
		std::array<panel_axis, most_children> sizes{};
		std::array<std::uint16_t, most_children> natural{};
		std::array<bool, most_children> flex{};
		std::array<std::uint16_t, most_children> widths{};
		const panel_column* columns =
			node.column_count == 0 ? nullptr : &tree.columns()[node.first_column];
		for (std::size_t c = 0; c < count; ++c) {
			if (columns != nullptr) {
				sizes[c] = columns[c].width;
				flex[c] = columns[c].fill
				          || (!columns[c].width.fixed.set() && !columns[c].width.min.set()
				              && !columns[c].width.max.set());
			} else {
				flex[c] = true;
			}
		}
		// Only a column sized by its content reads its natural width: a flex
		// or fixed one never does (`distribute`), and measuring every row of a
		// one-column list was the picker's repaint paying for nothing.
		std::array<bool, most_children> measured{};
		bool any_measured = false;
		for (std::size_t c = 0; c < count; ++c) {
			measured[c] = !flex[c] && !sizes[c].fixed.set();
			any_measured = any_measured || measured[c];
		}
		for (std::size_t r = 0; any_measured && r < shown; ++r) {
			const panel_row& row = window->row(r);
			if (row.header)
				continue;
			for (std::size_t c = 0; c < count; ++c)
				if (const panel_cell* one = measured[c] ? window->cell(row, c) : nullptr)
					natural[c] = std::max(natural[c], clamp_u16(width_of(one->text, width())));
		}
		const int content = static_cast<int>(body.columns) - prefix;
		int gutters = 0;
		for (std::size_t c = 0; c + 1 < count; ++c)
			gutters += columns == nullptr ? 1 : columns[c].gap;
		// A row template's `shrink` ranks (#431) give first, in rank order;
		// the rest give last column first, as without them.
		std::array<std::uint8_t, most_children> order{};
		bool ranked = false;
		for (std::size_t c = 0; columns != nullptr && c < count; ++c)
			ranked = ranked || columns[c].shrink != 0;
		if (ranked) {
			std::size_t n = 0;
			for (std::uint8_t rank = 1; rank <= 9; ++rank)
				for (std::size_t c = 0; c < count; ++c)
					if (columns[c].shrink == rank)
						order[n++] = static_cast<std::uint8_t>(c);
			for (std::size_t c = count; c > 0; --c)
				if (columns[c - 1].shrink == 0)
					order[n++] = static_cast<std::uint8_t>(c - 1);
		}
		distribute(sizes.data(), natural.data(), flex.data(), count, body.columns,
		           clamp_u16(content - gutters), widths.data(), ranked ? order.data() : nullptr);

		const std::size_t selected = paint.slot == nullptr ? static_cast<std::size_t>(-1)
		                                                   : paint.slot->selected;
		for (std::size_t r = 0; r < shown; ++r) {
			const auto line = static_cast<std::uint16_t>(
				node.bottom ? body.row + body.rows - 1 - r : body.row + r);
			const panel_row& row = window->row(r);
			if (row.header) {
				if (const panel_cell* title = window->cell(row, 0))
					write(line, body.column, title->text, on(panel_role::header, base()));
				continue;
			}
			const bool is_selected = window->first + r == selected;
			const style row_pen = is_selected ? on(panel_role::selection, base()) : base();
			// The whole row wears the row's pen: the selection is a full-width
			// band, never a ragged highlight the width of the text. Any other
			// row's pen is the base the whole panel was filled with.
			if (is_selected)
				clip_fill(into, clips.top(), line, body.column, clamp_u16(body.right()), row_pen);
			std::uint16_t at = body.column;
			if (marker_width != 0) {
				if (is_selected)
					write(line, at, marker, on(panel_role::marker, row_pen));
				at = static_cast<std::uint16_t>(at + marker_width);
			}
			if (number_width != 0) {
				if (r < 9) {
					const char digit[2] = {static_cast<char>('1' + r), '\0'};
					write(line, at, std::string_view{digit, 1}, on(panel_role::number, row_pen));
				}
				at = static_cast<std::uint16_t>(at + number_width);
			}
			if (kind_width != 0) {
				const auto kind = static_cast<panel_item_kind>(
					row.kind < panel_item_kind_count ? row.kind : 0);
				const kind_glyphs& kinds = paint.kinds == nullptr ? default_kind_glyphs() : *paint.kinds;
				write(line, at, kinds.glyph(kind).pick(paint.ascii), on(kind_role(kind), row_pen));
				at = static_cast<std::uint16_t>(at + kind_width);
			}
			for (std::size_t c = 0; c < count; ++c) {
				const panel_cell* one = window->cell(row, c);
				if (one != nullptr) {
					const panel_role role =
						one->role != no_role ? static_cast<panel_role>(one->role)
						: columns == nullptr ? panel_role::panel
						                     : columns[c].role;
					const panel_align align = columns == nullptr ? panel_align::left : columns[c].align;
					// THE SELECTED ROW'S TEXT AND ITS QUIET COLUMNS wear their
					// own roles (`ui.menu.selection.text`, `.extra`), so a
					// selection band with a colour keeps it under the label.
					const panel_role worn = !is_selected                ? role
					                        : role == panel_role::panel  ? panel_role::selection_text
					                        : role == panel_role::detail ? panel_role::selection_extra
					                                                     : role;
					style pen = cell_pen(one->style_id, worn, row_pen);
					if (columns != nullptr && columns[c].styled)
						pen = layer_pen(columns[c].pen, pen);
					// A one-line row's `↵` is dim, except on the selection bar.
					style newline = pen;
					if (!is_selected)
						newline.attrs = newline.attrs | attribute::dim;
					cell_text(line, at, widths[c], one->text, window->spans_of(*one), one->span_count,
					          align, pen, node.one_line ? &newline : nullptr,
					          columns != nullptr && columns[c].ellipsis);
					// ITS LINK (#410) over the cells its text took, inside the clip.
					if (one->link_size != 0)
						link_cell(line, at, widths[c], one->text, align, window->link_of(*one));
				}
				at = clamp_u16(at + widths[c] + (columns == nullptr ? 1 : columns[c].gap));
			}
		}

		if (bar) {
			const auto column = static_cast<std::uint16_t>(body.right());
			const std::size_t total = window->total;
			const std::size_t visible = body.rows;
			const std::size_t thumb = std::max<std::size_t>(1, visible * visible / total);
			const std::size_t travel = visible - std::min(thumb, visible);
			// Rounded, so a list scrolled part of the way shows the thumb moved.
			const std::size_t top =
				total > visible
					? std::min(travel, (2 * window->first * travel + (total - visible)) / (2 * (total - visible)))
					: 0;
			// Each glyph is measured and interned once: a later row of the same
			// glyph copies the first one's cell (a one-column cell inside the
			// clip), which is what keeps the bar off the popup's per-key cost.
			int drawn[2] = {-1, -1};   // track, thumb: the row each was first written on
			const rect& clip = clips.top();
			const style track_pen = on(panel_role::scrollbar, base());
			const style thumb_pen = on(panel_role::scrollbar_thumb, base());
			for (std::size_t r = 0; r < visible; ++r) {
				const bool on_thumb = r >= top && r < top + thumb;
				const auto line = static_cast<std::uint16_t>(
					node.bottom ? body.row + body.rows - 1 - r : body.row + r);
				int& first = drawn[on_thumb ? 1 : 0];
				const bool inside = line >= clip.row && line < clip.bottom() && column >= clip.column
				                    && column < clip.right() && column < into.columns();
				if (first >= 0 && inside) {
					into.at(line, column) = into.at(static_cast<std::uint16_t>(first), column);
					continue;
				}
				write(line, column, on_thumb ? chrome.thumb.pick(paint.ascii) : chrome.track.pick(paint.ascii),
				      on_thumb ? thumb_pen : track_pen);
				if (inside && into.at(line, column).width == 1)
					first = line;
			}
		}
	}

	// The pager's shape on a window: first cells row-major across columns as
	// wide as the widest entry plus a two-cell gutter.
	void grid(const rect& area) {
		const panel_window& window = *paint.window;
		int widest = 1;
		for (std::size_t r = 0; r < window.row_count(); ++r)
			if (const panel_cell* one = window.cell(window.row(r), 0))
				widest = std::max(widest, width_of(one->text, width()));
		const int column_width = std::min<int>(widest, area.columns) + 2;
		const int across = std::max(1, (static_cast<int>(area.columns) + 2) / column_width);
		const std::size_t selected =
			paint.slot == nullptr ? static_cast<std::size_t>(-1) : paint.slot->selected;
		for (std::size_t r = 0; r < window.row_count(); ++r) {
			const auto line = static_cast<std::uint16_t>(area.row + r / static_cast<std::size_t>(across));
			if (line >= area.bottom())
				break;
			const auto column = static_cast<std::uint16_t>(
				area.column + (r % static_cast<std::size_t>(across)) * column_width);
			const panel_cell* one = window.cell(window.row(r), 0);
			const bool is_selected = window.first + r == selected;
			const style pen = is_selected ? on(panel_role::selection, base()) : base();
			clip_fill(into, clips.top(), line, column, clamp_u16(column + column_width - 2), pen);
			if (one != nullptr)
				cell_text(line, column, clamp_u16(column_width - 2), one->text, window.spans_of(*one),
				          one->span_count, panel_align::left,
				          cell_pen(one->style_id, is_selected ? panel_role::selection_text : panel_role::panel, pen));
		}
	}

	// THE TEXT: the window's first cells as lines, clipped or wrapped.
	void text(const panel_node& node, const rect& area) {
		const panel_window* window = paint.window;
		if (window == nullptr || area.empty())
			return;
		std::uint16_t line = area.row;
		for (std::size_t r = 0; r < window->row_count() && line < area.bottom(); ++r) {
			const panel_cell* one = window->cell(window->row(r), 0);
			if (one == nullptr) {
				++line;
				continue;
			}
			const style pen = cell_pen(
				one->style_id, one->role != no_role ? static_cast<panel_role>(one->role) : node.text_role,
				base());
			const std::string_view all = one->text;
			if (!node.wrap) {
				write(line++, area.column, all, pen);
				continue;
			}
			std::size_t at = 0;
			do {
				const wrap_cut cut = wrap_line(all, at, area.columns, width(), node.wrap_words);
				write(line++, area.column, all.substr(at, cut.end - at), pen);
				at = cut.next;
			} while (at < all.size() && line < area.bottom());
		}
	}

	// THE QUERY ROW (ADR-0023 step 5): `[ GLOBAL ] query`, the filter's short
	// name in `panel.mode`, and the terminal cursor at the query's cursor -
	// into the surface's cursor, which the layout moves the screen's to.
	void input(const panel_node& node, const rect& area) {
		if (node.input_on_line || paint.slot == nullptr || area.empty())
			return;
		std::uint16_t at = area.column;
		const std::string_view mode =
			paint.window == nullptr ? std::string_view{} : std::string_view{paint.window->mode};
		if (!mode.empty()) {
			const style pen = on(panel_role::mode, base());
			at = clip_write(into, pool, clips.top(), area.row, at, "[ ", pen, width(), false);
			at = clip_write(into, pool, clips.top(), area.row, at, mode, pen, width(), false);
			at = clip_write(into, pool, clips.top(), area.row, at, " ]", pen, width(), false);
			at = static_cast<std::uint16_t>(at + 1);
		}
		const std::string_view query{paint.slot->query};
		const std::size_t cursor = std::min(paint.slot->query_cursor, query.size());
		const std::uint16_t caret =
			clip_write(into, pool, clips.top(), area.row, at, query.substr(0, cursor), base(), width(), false);
		(void)clip_write(into, pool, clips.top(), area.row, caret, query.substr(cursor), base(), width(),
		                 false);
		into.cursor().row = area.row;
		into.cursor().column =
			std::min<std::uint16_t>(caret, static_cast<std::uint16_t>(clips.top().right() - 1));
		into.cursor().visible = true;
	}

	void node(std::uint16_t index, const rect& area) {
		if (index >= tree.nodes().size() || area.empty())
			return;
		const panel_node& one = tree.nodes()[index];
		if (!clips.push(area))
			return;
		switch (one.kind) {
			case panel_component::box: box(one, area); break;
			case panel_component::list: list(one, area); break;
			case panel_component::text: text(one, area); break;
			case panel_component::input: input(one, area); break;
			case panel_component::tabs: tabs(area.row, area.column, clamp_u16(area.right())); break;
		}
		clips.pop();
	}

	void box(const panel_node& one, rect area) {
		if (one.border) {
			frame(area, paint.focused ? panel_role::border_focus : panel_role::border);
			if (area.rows < 2 || area.columns < 2)
				return;
			area = rect{static_cast<std::uint16_t>(area.row + 1), static_cast<std::uint16_t>(area.column + 1),
			            static_cast<std::uint16_t>(area.rows - 2), static_cast<std::uint16_t>(area.columns - 2)};
		}
		const std::size_t count = std::min<std::size_t>(one.child_count, most_children);
		if (one.axis == box_axis::stack) {
			for (std::size_t c = 0; c < count; ++c)
				node(static_cast<std::uint16_t>(one.first_child + c), area);
			return;
		}
		const bool vertical = one.axis == box_axis::vertical;
		std::array<panel_axis, most_children> sizes{};
		std::array<std::uint16_t, most_children> natural{};
		std::array<bool, most_children> flex{};
		std::array<std::uint16_t, most_children> out{};
		for (std::size_t c = 0; c < count; ++c) {
			sizes[c] = tree.nodes()[one.first_child + c].size;
			flex[c] = true;
		}
		const std::uint16_t room = vertical ? area.rows : area.columns;
		distribute(sizes.data(), natural.data(), flex.data(), count, room, room, out.data());
		std::uint16_t at = vertical ? area.row : area.column;
		for (std::size_t c = 0; c < count; ++c) {
			const rect child = vertical ? rect{at, area.column, out[c], area.columns}
			                            : rect{area.row, at, area.rows, out[c]};
			node(static_cast<std::uint16_t>(one.first_child + c), child);
			at = static_cast<std::uint16_t>(at + out[c]);
		}
	}
};

panel_pens pens_for(const panel_paint& paint) {
	panel_pens pens = paint.pens == nullptr ? default_panel_pens() : *paint.pens;
	// `winhighlight`: the definition's own style per role, over the theme's.
	if (paint.definition != nullptr && paint.theme != nullptr)
		for (std::size_t r = 0; r < panel_role_count; ++r)
			if (const std::uint32_t id = paint.definition->config.styles[r]; id != 0)
				pens.pen[r] = paint.theme->over(id, pens.pen[r]);
	// No background: every role wearing the panel's goes back to the
	// terminal's, so a role that fell back to `panel` loses it too.
	if (paint.definition != nullptr && !paint.definition->config.background) {
		const color under = pens[panel_role::panel].bg;
		for (style& one : pens.pen)
			if (one.bg == under)
				one.bg = color::of_default();
	}
	return pens;
}

panel_chrome chrome_for(const panel_paint& paint) {
	const panel_chrome& theme = paint.chrome == nullptr ? default_panel_chrome : *paint.chrome;
	return paint.definition == nullptr ? theme : resolve_chrome(theme, paint.definition->config.chrome);
}

// A node's natural size.
panel_size natural_of(const panel_paint& paint, const panel_tree& tree, const panel_chrome& chrome,
                      std::uint16_t index) {
	panel_size out;
	if (index >= tree.nodes().size())
		return out;
	const panel_node& one = tree.nodes()[index];
	const panel_window* window = paint.window;
	switch (one.kind) {
		case panel_component::list: {
			if (window == nullptr)
				return out;
			out.rows = clamp_u16(static_cast<int>(std::max(window->total, window->row_count())));
			const std::string_view marker = chrome.marker.pick(paint.ascii);
			int prefix = (marker.empty() ? 0 : width_of(marker, paint.width) + 1)
			             + (one.numbers ? 2 : 0) + (one.kinds ? 2 : 0);
			int widest = 0;
			for (std::size_t r = 0; r < window->row_count(); ++r) {
				const panel_row& row = window->row(r);
				int wide = 0;
				for (std::size_t c = 0; c < row.cell_count; ++c)
					wide += width_of(window->cell(row, c)->text, paint.width) + (c == 0 ? 0 : 1);
				widest = std::max(widest, wide);
			}
			out.columns = clamp_u16(prefix + widest + (chrome.scrollbar ? 1 : 0));
			return out;
		}
		case panel_component::text: {
			if (window == nullptr)
				return out;
			out.rows = clamp_u16(static_cast<int>(window->row_count()));
			for (std::size_t r = 0; r < window->row_count(); ++r)
				if (const panel_cell* cell = window->cell(window->row(r), 0))
					out.columns = std::max(out.columns, clamp_u16(width_of(cell->text, paint.width)));
			return out;
		}
		case panel_component::tabs:
			out.rows = 1;
			if (paint.definition != nullptr)
				for (const panel_view_def& v : paint.definition->views)
					out.columns = clamp_u16(out.columns + width_of(v.name, paint.width) + 3);
			return out;
		case panel_component::input:
			out.rows = one.input_on_line ? 0 : 1;
			out.columns = paint.slot == nullptr ? 1 : clamp_u16(width_of(paint.slot->query, paint.width) + 1);
			return out;
		case panel_component::box: {
			const bool vertical = one.axis == box_axis::vertical;
			const bool stacked = one.axis == box_axis::stack;
			for (std::size_t c = 0; c < one.child_count; ++c) {
				const std::uint16_t child = static_cast<std::uint16_t>(one.first_child + c);
				panel_size size = natural_of(paint, tree, chrome, child);
				const panel_axis& own = tree.nodes()[child].size;
				if (own.fixed.set()) {
					if (vertical)
						size.rows = own.fixed.cells;
					else if (!stacked)
						size.columns = own.fixed.cells;
				}
				if (stacked) {
					out.rows = std::max(out.rows, size.rows);
					out.columns = std::max(out.columns, size.columns);
				} else if (vertical) {
					out.rows = clamp_u16(out.rows + size.rows);
					out.columns = std::max(out.columns, size.columns);
				} else {
					out.rows = std::max(out.rows, size.rows);
					out.columns = clamp_u16(out.columns + size.columns);
				}
			}
			if (one.border) {
				out.rows = clamp_u16(out.rows + 2);
				out.columns = clamp_u16(out.columns + 2);
			}
			return out;
		}
	}
	return out;
}

// ---------------------------------------------------------------------------
// THE PLAIN ONE-LINE LIST (ADR-0023 step 4): the picker's shape - one list of
// one-line rows, one column, under a status header, with no frame, padding,
// scrollbar, shadow or marker. Drawn every keystroke of a Ctrl-R, so it is
// painted directly: the four pens it uses rather than every role's, the
// chrome's few fields read where they are rather than the whole chrome copied,
// and each slice straight onto the surface, whose right edge is the clip.
// Cell for cell what the general painter draws for the same panel - the
// oracle test in leshper_picker_tests.cpp holds both to #251's picture.
// ---------------------------------------------------------------------------

// One role's pen as `pens_for` resolves it: the theme's, the definition's own
// style over it, and back to the terminal's background when the panel has
// none and the role wears the panel's. `under` is the panel role's background
// before that last step.
style role_pen(const panel_paint& paint, panel_role role, bool clear, const color& under) {
	const panel_pens& from = paint.pens == nullptr ? default_panel_pens() : *paint.pens;
	style pen = from[role];
	if (paint.theme != nullptr)
		if (const std::uint32_t id = paint.definition->config.styles[static_cast<std::size_t>(role)];
		    id != 0)
			pen = paint.theme->over(id, pen);
	if (clear && pen.bg == under)
		pen.bg = color::of_default();
	return pen;
}

bool is_plain_list(const panel_paint& paint) noexcept {
	const panel_definition& def = *paint.definition;
	if (paint.window == nullptr || def.views.empty())
		return false;
	const panel_view_def* view = view_of(paint);
	if (view == nullptr || view->tree.nodes().size() != 1)
		return false;
	const panel_node& list = view->tree.nodes()[0];
	if (list.kind != panel_component::list || !list.one_line || list.column_count != 0
	    || list.numbers || list.kinds || list.multi_column || list.bottom)
		return false;
	if (def.slots[0].kind != panel_slot_kind::status)
		return false;
	for (std::size_t i = 1; i < def.slots.size(); ++i)
		if (def.slots[i].kind != panel_slot_kind::none)
			return false;
	const chrome_fields fields = chrome_fields_of(
		paint.chrome == nullptr ? default_panel_chrome : *paint.chrome, def.config.chrome);
	return fields.border == border_style::none && fields.padding == std::array<std::uint8_t, 4>{}
	       && !fields.scrollbar && !fields.shadow && fields.marker.pick(paint.ascii).empty();
}

void paint_plain_list(surface& into, cluster_pool& pool, const panel_paint& paint,
                      std::uint16_t rows, std::uint16_t columns) {
	const panel_definition& def = *paint.definition;
	const panel_window& window = *paint.window;
	const grapheme::width_policy& width = paint.width;
	const bool clear = !def.config.background;
	const color under = role_pen(paint, panel_role::panel, false, color{}).bg;
	const style own = role_pen(paint, panel_role::panel, clear, under);
	const style base = own;
	if (!(base == blank_cell.pen))
		for (std::uint16_t r = 0; r < rows; ++r)
			clip_fill(into, rect{0, 0, rows, columns}, r, 0, columns, base);

	const style header = layer_pen(role_pen(paint, panel_role::header, clear, under), base);
	char where[64];
	const std::string_view suffix = status_text(where, paint);
	const std::uint16_t after = into.write(pool, 0, 0, window.label, header, width);
	(void)into.write(pool, 0, after, suffix, header, width);

	const std::size_t shown = std::min<std::size_t>(window.row_count(), rows - 1u);
	if (shown == 0)
		return;
	const style selection = layer_pen(role_pen(paint, panel_role::selection, clear, under), base);
	const style selection_text = role_pen(paint, panel_role::selection_text, clear, under);
	const style match = role_pen(paint, panel_role::match, clear, under);
	const std::size_t selected =
		paint.slot == nullptr ? static_cast<std::size_t>(-1) : paint.slot->selected;
	for (std::size_t r = 0; r < shown; ++r) {
		const auto line = static_cast<std::uint16_t>(1 + r);
		const panel_row& row = window.row(r);
		const panel_cell* cell = window.cell(row, 0);
		if (row.header) {
			if (cell != nullptr)
				(void)into.write(pool, line, 0, cell->text, header, width);
			continue;
		}
		const bool is_selected = window.first + r == selected;
		const style& row_pen = is_selected ? selection : base;
		if (is_selected)
			clip_fill(into, rect{0, 0, rows, columns}, line, 0, columns, row_pen);
		if (cell == nullptr)
			continue;
		style mine = is_selected ? selection_text : own;
		if (cell->style_id != 0 && paint.theme != nullptr)
			mine = paint.theme->over(cell->style_id, mine);
		const style pen = layer_pen(mine, row_pen);
		style newline = pen;
		if (!is_selected)
			newline.attrs = newline.attrs | attribute::dim;
		const style matched = layer_pen(match, pen);

		// One line whatever the slice holds: a newline is a `↵`, a tab a space.
		std::uint16_t at = 0;
		const auto slice = [&](std::string_view text, const style& with) {
			while (!text.empty() && at < columns) {
				std::size_t stop = 0;
				while (stop < text.size() && text[stop] != '\n' && text[stop] != '\t')
					++stop;
				if (stop > 0)
					at = into.write(pool, line, at, text.substr(0, stop), with, width);
				if (stop == text.size())
					break;
				at = text[stop] == '\n' ? into.write(pool, line, at, "↵", newline, width)
				                        : into.write(pool, line, at, " ", with, width);
				text.remove_prefix(stop + 1);
			}
		};
		const std::string_view text{cell->text};
		const panel_span* spans = window.spans_of(*cell);
		std::size_t from = 0;
		for (std::size_t s = 0; s < cell->span_count && at < columns; ++s) {
			const std::size_t begin = std::min<std::size_t>(spans[s].start, text.size());
			const std::size_t end = std::min<std::size_t>(spans[s].end, text.size());
			if (begin > from)
				slice(text.substr(from, begin - from), pen);
			if (end > begin)
				slice(text.substr(begin, end - begin), matched);
			from = std::max(from, end);
		}
		if (from < text.size() && at < columns)
			slice(text.substr(from), pen);
	}
}

} // namespace

wrap_cut wrap_line(std::string_view text, std::size_t at, int columns,
                   const grapheme::width_policy& policy, bool words) {
	std::size_t end = at;
	std::size_t space = std::string_view::npos;
	int used = 0;
	while (end < text.size()) {
		const std::size_t next = grapheme::next_boundary(text, end);
		const int one = grapheme::cluster_width(text.substr(end, next - end), policy);
		if (used + one > columns && end > at)
			break;
		if (text[end] == ' ')
			space = end;
		used += one;
		end = next;
	}
	if (end < text.size() && words) {
		// The break falls on a space: the line ends there and the next skips it.
		if (text[end] == ' ')
			return wrap_cut{end, end + 1};
		if (space != std::string_view::npos && space > at)
			return wrap_cut{space, space + 1};
	}
	return wrap_cut{end, end};
}

panel_size measure_panel(const panel_paint& paint, std::uint16_t max_columns) {
	panel_size out;
	if (paint.definition == nullptr)
		return out;
	const panel_chrome chrome = chrome_for(paint);
	const chrome_box box = chrome_of(*paint.definition, chrome);
	if (const panel_view_def* view = view_of(paint); view != nullptr && !view->tree.empty())
		out = natural_of(paint, view->tree, chrome, 0);
	out.rows = clamp_u16(out.rows + box.top + box.bottom + (chrome.shadow ? 1 : 0));
	out.columns = clamp_u16(out.columns + box.left + box.right + (chrome.shadow ? 1 : 0));
	out.columns = std::min(out.columns, max_columns);
	return out;
}

panel_size panel_chrome_size(const panel_definition& definition,
                             const panel_chrome& theme) noexcept {
	// The fields alone, not the whole chrome: the layout asks every paint.
	const chrome_fields fields = chrome_fields_of(theme, definition.config.chrome);
	const chrome_box box = chrome_of(definition, fields.border, fields.padding);
	const int shadow = fields.shadow ? 1 : 0;
	return panel_size{clamp_u16(box.top + box.bottom + shadow),
	                  clamp_u16(box.left + box.right + shadow)};
}

std::uint16_t panel_list_rows(const panel_definition& definition, const panel_chrome& chrome,
                              std::uint16_t rows) noexcept {
	const panel_chrome resolved = resolve_chrome(chrome, definition.config.chrome);
	const chrome_box box = chrome_of(definition, resolved);
	const int taken = box.top + box.bottom + (resolved.shadow ? 1 : 0);
	return clamp_u16(static_cast<int>(rows) - taken);
}

void render_panel(surface& into, cluster_pool& pool, const panel_paint& paint, std::uint16_t rows,
                  std::uint16_t columns) {
	into.cursor() = cursor_placement{};
	into.resize(columns, rows);
	if (paint.definition == nullptr || rows == 0 || columns == 0)
		return;
	if (is_plain_list(paint)) {
		paint_plain_list(into, pool, paint, rows, columns);
		return;
	}
	static const panel_tree no_tree;
	const panel_view_def* view = view_of(paint);
	painter p{into, pool, paint, view == nullptr ? no_tree : view->tree, pens_for(paint),
	          chrome_for(paint), clip_stack{rect{0, 0, rows, columns}}};

	rect area{0, 0, rows, columns};
	if (p.chrome.shadow && rows > 1 && columns > 1) {
		area.rows = static_cast<std::uint16_t>(rows - 1);
		area.columns = static_cast<std::uint16_t>(columns - 1);
		const style shadow = p.pens[panel_role::shadow];
		for (std::uint16_t r = 1; r < rows; ++r)
			clip_fill(into, p.clips.top(), r, area.columns, columns, shadow);
		clip_fill(into, p.clips.top(), area.rows, 1, columns, shadow);
	}
	// `resize` left every cell blank, so a base in the blank cell's pen (a
	// panel with no background) is already painted.
	const style base = p.base();
	if (!(base == blank_cell.pen))
		for (std::uint16_t r = area.row; r < area.bottom(); ++r)
			clip_fill(into, p.clips.top(), r, area.column, clamp_u16(area.right()), base);

	const chrome_box box = chrome_of(*paint.definition, p.chrome);
	const bool framed = p.chrome.border != border_style::none;
	if (framed)
		p.frame(area, paint.focused ? panel_role::border_focus : panel_role::border);
	// The header and footer: in the frame's rule, or on a row of their own.
	if (area.rows >= 1) {
		const std::uint16_t inset = framed ? 1 : 0;
		const auto left = static_cast<std::uint16_t>(area.column + inset);
		const auto right = static_cast<std::uint16_t>(area.right() - inset);
		if (framed || box.header_row)
			p.slots(area.row, left, right, 0, true);
		if (framed || box.footer_row)
			p.slots(static_cast<std::uint16_t>(area.bottom() - 1), left, right, 3, false);
	}
	const int inner_rows = static_cast<int>(area.rows) - box.top - box.bottom;
	const int inner_columns = static_cast<int>(area.columns) - box.left - box.right;
	if (inner_rows <= 0 || inner_columns <= 0 || view == nullptr || view->tree.empty())
		return;
	p.node(0, rect{static_cast<std::uint16_t>(area.row + box.top),
	               static_cast<std::uint16_t>(area.column + box.left), clamp_u16(inner_rows),
	               clamp_u16(inner_columns)});
}

void composite(surface& into, const surface& from, const rect& at, const rect& clip,
               bool repair_edges) noexcept {
	const rect target = intersect(intersect(at, clip),
	                              rect{0, 0, into.rows(), into.columns()});
	if (target.empty())
		return;
	for (std::uint16_t r = target.row; r < target.bottom(); ++r) {
		const auto source_row = static_cast<std::uint16_t>(r - at.row);
		if (source_row >= from.rows())
			break;
		// The run that has a source column, copied under one touch mark.
		const int stop = std::min<int>(target.right(), at.column + from.columns());
		if (stop > target.column) {
			cell* const line = into.touch_run(r, target.column, static_cast<std::uint16_t>(stop));
			const cell* const source = &from.at(source_row, 0);
			for (int c = target.column; c < stop; ++c)
				line[c] = source[c - at.column];
		}
		if (!repair_edges)
			continue;
		// A wide cluster half-covered at either edge: blank the orphan, keeping
		// its pen, as the overlay's box does.
		cell& first = into.at(r, target.column);
		if (first.glyph.is_continuation()) {
			first.glyph = grapheme_ref::blank();
			first.width = 1;
		}
		if (target.column > 0) {
			cell& before = into.at(r, static_cast<std::uint16_t>(target.column - 1));
			if (before.width > 1) {
				before.glyph = grapheme_ref::blank();
				before.width = 1;
			}
		}
		const int last = target.right() - 1;
		cell& end = into.at(r, static_cast<std::uint16_t>(last));
		if (end.width > 1) {
			end.glyph = grapheme_ref::blank();
			end.width = 1;
		}
		if (target.right() < into.columns()) {
			cell& after = into.at(r, static_cast<std::uint16_t>(target.right()));
			if (after.glyph.is_continuation()) {
				after.glyph = grapheme_ref::blank();
				after.width = 1;
			}
		}
	}
	// THE LINKS (#410) go where their cells went, cut to the same target.
	for (std::size_t i = 0; i < from.link_count(); ++i) {
		const cell_link& one = from.link(i);
		const int row = at.row + one.row;
		if (row < target.row || row >= target.bottom())
			continue;
		const int begin = std::max<int>(at.column + one.begin, target.column);
		const int end = std::min<int>(at.column + one.end, target.right());
		if (end > begin)
			into.add_link(static_cast<std::uint16_t>(row), static_cast<std::uint16_t>(begin),
			              static_cast<std::uint16_t>(end), from.link_uri(one));
	}
}

} // namespace lesh::leshper
