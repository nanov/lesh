#pragma once

// THE COMPLETION SETTINGS (#371): what zsh users put in `zstyle ':completion:*'`
// and fish users get by default, as one plain struct.
//
// A FIELD LOAD AT TAB TIME. The struct lives on the registry
// (`lesh_registry::completion`), `lesh.complete{...}` writes it through the C
// ABI (`lesh_complete_setting_set`) at config time, and nothing on the Tab path
// reads anything else: the completer gets a pointer to it in its query, and the
// pager copies the menu mode into its own state when it opens. No Lua runs, no
// variable is looked up, no string is compared.
//
// THE DEFAULTS ARE FISH'S, which the owner named as the model (2026-12-20):
// smart case, a fuzzy fallback when nothing starts with what was typed, a
// navigable menu, the `LS_COLORS` palette, no group headers.

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

#include "leshper/row_template.h"
#include "substrate/numeric.h"

namespace lesh::leshper {

// How typed letters match names. ASCII letters only fold; a byte above 0x7F
// matches itself, which is the cheap answer and the one zsh's
// `m:{a-z}={A-Z}` gives too.
enum class complete_case : std::uint8_t {
	sensitive = 0,    // `Doc` finds `Documents`, `doc` does not
	insensitive = 1,  // either finds it
	smart = 2,        // insensitive until the typed text has an uppercase letter
};

// What an ambiguous Tab opens.
enum class complete_menu : std::uint8_t {
	select = 0,  // a navigable menu, the first entry selected (zsh `menu select`)
	cycle = 1,   // each Tab writes the next entry into the line (zsh `menu_complete`)
	list = 2,    // the list only, nothing selected; the next key closes it (bash)
	// A small float at the word being completed, nvim-cmp's and blink's look
	// (#381, ADR-0023 step 3). The three above are the menu BELOW the line, so
	// `below` is accepted as a spelling of `select`, the default.
	popup = 3,
};

// What Enter does in the completion popup (#381, ADR-0023 B6).
enum class complete_enter : std::uint8_t {
	moved = 0,   // inserts only after the user moved the highlight, else runs the line
	accept = 1,  // inserts the highlighted row if any, else runs the line
	line = 2,    // always closes the popup and runs the line as typed
};

// What paints a file-shaped candidate's name.
enum class complete_colors : std::uint8_t {
	ls = 0,    // `LS_COLORS`/`LSCOLORS`, or the index defaults (#229)
	none = 1,  // nothing
};

// ---------------------------------------------------------------------------
// THE POPUP'S LOOK (#381, owner 2026-12-21): its layout is configuration,
// blink.cmp's and nvim-cmp's way. `lesh.complete{ popup = { ... } }`.
// ---------------------------------------------------------------------------

// What one popup column shows.
enum class popup_field : std::uint8_t {
	kind = 0,         // the theme's kind glyph (`lesh.theme.kinds`)
	label = 1,        // the name, its matched letters highlighted
	description = 2,  // the candidate's description; until a source gives one, its origin
	source = 3,       // what produced it: command, builtin, directory, file ...
	origin = 4,       // the table a command name came from: builtin, function, alias
};

inline constexpr std::string_view popup_field_names[] = {
	"kind", "label", "description", "source", "origin",
};
inline constexpr std::size_t popup_field_count = std::size(popup_field_names);

// Where the popup goes (B3 as the owner settled it on 2026-12-21).
enum class popup_side : std::uint8_t {
	below = 0,  // below the word, shrunk to the free rows (at least 3), scrolling only the shortfall
	above = 1,  // step 3's rule: below when it fits, else above on a reserve, else the larger side
};

// One column: its field and its GROUP. The columns of one group are `gap`
// cells apart; one group is one cell from the next. Every column is its own
// aligned column on screen.
struct popup_column {
	popup_field field = popup_field::label;
	std::uint8_t group = 0;
	std::uint8_t gap = 1;

	friend constexpr bool operator==(const popup_column&, const popup_column&) noexcept = default;
};

struct popup_settings {
	static constexpr std::size_t most_columns = 8;
	// `{ {"kind"}, {"label", "description", gap = 1} }`: the kind glyph, the
	// label, a dim description.
	std::array<popup_column, most_columns> columns{{
		{popup_field::kind, 0, 1},
		{popup_field::label, 1, 1},
		{popup_field::description, 1, 1},
	}};
	std::uint8_t column_count = 3;
	// The widest the popup gets: a fraction of the screen in thousandths, or
	// cells when `max_width_cells` is set. Descriptions truncate first.
	std::uint16_t max_width_permille = 600;
	std::uint16_t max_width_cells = 0;
	// The most rows the list shows before it scrolls.
	std::uint16_t max_height = 10;
	popup_side placement = popup_side::below;
	// A one-column scrollbar when the list is longer than the popup.
	bool scrollbar = true;
	// THE DOCUMENTATION WINDOW: the selected candidate's whole description in
	// a box beside the popup. Off by default.
	bool doc = false;
	std::uint16_t doc_max_width = 60;
	std::uint16_t doc_max_height = 12;
	// THE ROW TEMPLATE (#414): what a row shows, in the prompt's template
	// language. Empty is the `columns` above as a template
	// (`row_from_columns`); a `columns` write empties it again.
	row_template row{};

	[[nodiscard]] constexpr std::uint16_t width_cap(std::uint16_t screen) const noexcept {
		if (max_width_cells != 0)
			return max_width_cells < screen ? max_width_cells : screen;
		const std::uint32_t cap = static_cast<std::uint32_t>(screen) * max_width_permille / 1000u;
		return static_cast<std::uint16_t>(cap < 1 ? 1 : cap);
	}

	friend constexpr bool operator==(const popup_settings&, const popup_settings&) noexcept = default;
};

struct completion_settings {
	complete_case match_case = complete_case::smart;
	// When nothing STARTS with the typed text: names that contain it, and when
	// none do, names that contain its letters in order (fish's fallback order).
	bool fuzzy = true;
	complete_menu menu = complete_menu::select;
	// THE POPUP OPENS BY ITSELF while a word is typed (#453), whatever `menu`
	// says Tab opens. Off costs `step` one branch.
	bool auto_open = false;
	complete_colors colors = complete_colors::ls;
	// The popup opens with its first row highlighted (nvim-cmp `select`).
	bool preselect = true;
	complete_enter enter = complete_enter::moved;
	// A header row per kind (commands, builtins, directories, files ...),
	// zsh's `group-name ''` with a `format`.
	bool groups = false;
	// Directories before everything else, zsh's `list-dirs-first`.
	bool dirs_first = false;
	// The popup's columns, size, placement and documentation window.
	popup_settings popup{};

	// Whether a line may show the popup without a key asking for it by name.
	[[nodiscard]] constexpr bool expects_popup() const noexcept {
		return menu == complete_menu::popup || auto_open;
	}

	friend bool operator==(const completion_settings&, const completion_settings&) noexcept = default;
};

// What one setting write answers.
enum class setting_status : std::uint8_t {
	ok,
	unknown_name,
	bad_value,
};

// The settings' names, in the order `lesh.complete` documents them. The
// popup's are dotted: `lesh.complete{ popup = { doc = { enabled = true } } }`
// reaches the door as `popup.doc.enabled = true`.
inline constexpr std::string_view completion_setting_names[] = {
	"case", "fuzzy", "menu", "auto", "colors", "groups", "dirs_first", "preselect", "enter",
	"popup.columns", "popup.row", "popup.max_width", "popup.max_height", "popup.placement", "popup.scrollbar",
	"popup.doc.enabled", "popup.doc.max_width", "popup.doc.max_height",
};
inline constexpr std::size_t completion_setting_count = std::size(completion_setting_names);

// The longest value a setting spells (`popup.row` at its longest).
inline constexpr std::size_t completion_setting_most_bytes = 512;

// Where a spelled-out value is built when it is not a literal.
struct setting_scratch {
	char bytes[completion_setting_most_bytes]{};
	std::size_t length = 0;

	constexpr void put(std::string_view text) noexcept {
		for (const char c : text)
			if (length < completion_setting_most_bytes)
				bytes[length++] = c;
	}
	constexpr void put_number(std::uint32_t value) noexcept {
		char digits[10]{};
		std::size_t count = 0;
		do {
			digits[count++] = static_cast<char>('0' + value % 10);
			value /= 10;
		} while (value != 0 && count < sizeof digits);
		while (count > 0)
			put(std::string_view{&digits[--count], 1});
	}
	[[nodiscard]] constexpr std::string_view view() const noexcept { return {bytes, length}; }
};

namespace detail {

// A decimal in [low, high].
[[nodiscard]] constexpr bool parse_setting_count(std::string_view text, std::uint32_t low,
                                                 std::uint32_t high, std::uint16_t& out) noexcept {
	const numeric_result parsed = parse_integer(text, numeric_site::completion_setting);
	if (parsed.status != numeric_parse::ok || parsed.value < low || parsed.value > high)
		return false;
	out = static_cast<std::uint16_t>(parsed.value);
	return true;
}

// `0.6`, `.65` or `1`: a fraction in (0, 1], as thousandths. Digits past the
// third decimal are refused rather than rounded.
[[nodiscard]] constexpr bool parse_setting_fraction(std::string_view text,
                                                    std::uint16_t& out) noexcept {
	const std::size_t dot = text.find('.');
	const std::string_view whole_digits = text.substr(0, dot);
	const std::string_view decimals =
		dot == std::string_view::npos ? std::string_view{} : text.substr(dot + 1);
	if (whole_digits.empty() && decimals.empty())
		return false;
	if (decimals.size() > 3)
		return false;
	std::uint16_t whole = 0;
	if (!whole_digits.empty() && !parse_setting_count(whole_digits, 0, 1, whole))
		return false;
	std::uint16_t part = 0;
	if (!decimals.empty() && !parse_setting_count(decimals, 0, 999, part))
		return false;
	for (std::size_t i = decimals.size(); i < 3 && !decimals.empty(); ++i)
		part = static_cast<std::uint16_t>(part * 10);
	const std::uint32_t v = std::uint32_t{whole} * 1000 + part;
	if (v == 0 || v > 1000)
		return false;
	out = static_cast<std::uint16_t>(v);
	return true;
}

// `kind;label,description:2`: groups split by `;`, a group's columns by `,`,
// and a group's gap as `:N` after its last column. Every field at most once,
// `label` among them.
[[nodiscard]] constexpr bool parse_popup_columns(std::string_view text,
                                                 popup_settings& into) noexcept {
	std::array<popup_column, popup_settings::most_columns> made{};
	std::size_t count = 0;
	std::uint8_t group = 0;
	bool label = false;
	while (true) {
		const std::size_t end = text.find(';');
		std::string_view one = text.substr(0, end);
		std::uint16_t gap = 1;
		if (const std::size_t colon = one.find(':'); colon != std::string_view::npos) {
			if (!parse_setting_count(one.substr(colon + 1), 0, 8, gap))
				return false;
			one = one.substr(0, colon);
		}
		while (true) {
			const std::size_t comma = one.find(',');
			const std::string_view name = one.substr(0, comma);
			std::size_t field = 0;
			while (field < popup_field_count && popup_field_names[field] != name)
				++field;
			if (field == popup_field_count || count == made.size())
				return false;
			for (std::size_t i = 0; i < count; ++i)
				if (made[i].field == static_cast<popup_field>(field))
					return false;
			label = label || static_cast<popup_field>(field) == popup_field::label;
			made[count++] = popup_column{static_cast<popup_field>(field), group,
			                             static_cast<std::uint8_t>(gap)};
			if (comma == std::string_view::npos)
				break;
			one = one.substr(comma + 1);
		}
		if (end == std::string_view::npos)
			break;
		text = text.substr(end + 1);
		++group;
	}
	if (!label)
		return false;
	into.columns = made;
	into.column_count = static_cast<std::uint8_t>(count);
	return true;
}

constexpr void spell_popup_columns(const popup_settings& from, setting_scratch& out) noexcept {
	for (std::size_t i = 0; i < from.column_count; ++i) {
		const popup_column& one = from.columns[i];
		if (i > 0)
			out.put(from.columns[i - 1].group == one.group ? "," : ";");
		out.put(popup_field_names[static_cast<std::size_t>(one.field)]);
		const bool last = i + 1 == from.column_count || from.columns[i + 1].group != one.group;
		if (last && one.gap != 1) {
			out.put(":");
			out.put_number(one.gap);
		}
	}
}

} // namespace detail

// THE COLUMNS AS A ROW TEMPLATE (#414): `columns` is sugar for the template
// that draws the same row. Each column a field: the kind in its kind's role,
// the label with its matched letters, the rest in `extra`; a group's gap
// between its columns, one cell between groups.
[[nodiscard]] constexpr row_template row_from_columns(const popup_settings& look) noexcept {
	row_template made;
	const std::size_t count =
		look.column_count < popup_settings::most_columns ? look.column_count : popup_settings::most_columns;
	for (std::size_t c = 0; c < count && c < row_template::most_items; ++c) {
		const popup_column& column = look.columns[c];
		row_item one;
		one.field = static_cast<std::uint8_t>(column.field);
		one.group = column.group;
		std::string_view spec;
		if (column.field == popup_field::label) {
			one.match = true;
			spec = "match";
		} else if (column.field != popup_field::kind) {
			one.role = static_cast<std::uint8_t>(panel_role::detail);
			spec = "extra";
		}
		(void)made.keep(spec, one.spec_at, one.spec_length);
		if (c + 1 < count)
			one.gap = look.columns[c + 1].group == column.group ? column.gap : std::uint8_t{1};
		made.items[made.count++] = one;
	}
	return made;
}

// Writes `name = value` into `into`. Booleans are spelled `true` and `false`.
// Nothing is written unless the answer is `ok`. Pure, and the one parser both
// the ABI's check and its set go through.
[[nodiscard]] constexpr setting_status set_completion_setting(completion_settings& into,
                                                              std::string_view name,
                                                              std::string_view value) noexcept {
	const auto boolean = [&](bool& field) {
		if (value == "true")
			field = true;
		else if (value == "false")
			field = false;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	};
	const auto count = [&](std::uint16_t& field, std::uint32_t low, std::uint32_t high) {
		return detail::parse_setting_count(value, low, high, field) ? setting_status::ok
		                                                            : setting_status::bad_value;
	};
	if (name == "case") {
		if (value == "sensitive")
			into.match_case = complete_case::sensitive;
		else if (value == "insensitive")
			into.match_case = complete_case::insensitive;
		else if (value == "smart")
			into.match_case = complete_case::smart;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	}
	if (name == "menu") {
		if (value == "select" || value == "below")
			into.menu = complete_menu::select;
		else if (value == "popup")
			into.menu = complete_menu::popup;
		else if (value == "cycle")
			into.menu = complete_menu::cycle;
		else if (value == "list")
			into.menu = complete_menu::list;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	}
	if (name == "enter") {
		if (value == "moved")
			into.enter = complete_enter::moved;
		else if (value == "accept")
			into.enter = complete_enter::accept;
		else if (value == "line")
			into.enter = complete_enter::line;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	}
	if (name == "colors") {
		if (value == "ls")
			into.colors = complete_colors::ls;
		else if (value == "none")
			into.colors = complete_colors::none;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	}
	if (name == "auto")
		return boolean(into.auto_open);
	if (name == "fuzzy")
		return boolean(into.fuzzy);
	if (name == "groups")
		return boolean(into.groups);
	if (name == "dirs_first")
		return boolean(into.dirs_first);
	if (name == "preselect")
		return boolean(into.preselect);
	popup_settings& popup = into.popup;
	if (name == "popup.columns") {
		if (!detail::parse_popup_columns(value, popup))
			return setting_status::bad_value;
		popup.row = row_template{};
		return setting_status::ok;
	}
	if (name == "popup.row") {
		row_template made;
		if (!compile_row_template(value, row_fields::popup, made).ok)
			return setting_status::bad_value;
		// The columns' own template is no template: the columns stay the row,
		// and `popup.columns` reads back as they were written. A reload's
		// restore writes `popup.row` after `popup.columns` and relies on it.
		setting_scratch wrote;
		spell_row_template(made, row_fields::popup, wrote);
		setting_scratch columns;
		spell_row_template(row_from_columns(popup), row_fields::popup, columns);
		popup.row = wrote.view() == columns.view() ? row_template{} : made;
		return setting_status::ok;
	}
	if (name == "popup.max_width") {
		// A fraction of the screen (`0.6`) or cells (`40`).
		std::uint16_t v = 0;
		if (value.find('.') == std::string_view::npos && value != "1") {
			if (!detail::parse_setting_count(value, 2, 1000, v))
				return setting_status::bad_value;
			popup.max_width_cells = v;
			popup.max_width_permille = 0;
			return setting_status::ok;
		}
		if (!detail::parse_setting_fraction(value, v))
			return setting_status::bad_value;
		popup.max_width_permille = v;
		popup.max_width_cells = 0;
		return setting_status::ok;
	}
	if (name == "popup.max_height")
		return count(popup.max_height, 1, 100);
	if (name == "popup.placement") {
		if (value == "below")
			popup.placement = popup_side::below;
		else if (value == "above")
			popup.placement = popup_side::above;
		else
			return setting_status::bad_value;
		return setting_status::ok;
	}
	if (name == "popup.scrollbar")
		return boolean(popup.scrollbar);
	if (name == "popup.doc.enabled")
		return boolean(popup.doc);
	if (name == "popup.doc.max_width")
		return count(popup.doc_max_width, 8, 500);
	if (name == "popup.doc.max_height")
		return count(popup.doc_max_height, 1, 100);
	return setting_status::unknown_name;
}

// The value `name` holds, spelled as `set_completion_setting` takes it; empty
// for an unknown name. A value that is no literal is built in `scratch`, which
// the answer points into.
[[nodiscard]] constexpr std::string_view completion_setting(const completion_settings& from,
                                                            std::string_view name,
                                                            setting_scratch& scratch) noexcept {
	const auto boolean = [](bool on) { return on ? std::string_view{"true"} : std::string_view{"false"}; };
	const auto number = [&](std::uint32_t v) {
		scratch.length = 0;
		scratch.put_number(v);
		return scratch.view();
	};
	if (name == "case") {
		switch (from.match_case) {
			case complete_case::sensitive: return "sensitive";
			case complete_case::insensitive: return "insensitive";
			case complete_case::smart: return "smart";
		}
	}
	if (name == "menu") {
		switch (from.menu) {
			case complete_menu::select: return "select";
			case complete_menu::cycle: return "cycle";
			case complete_menu::list: return "list";
			case complete_menu::popup: return "popup";
		}
	}
	if (name == "enter") {
		switch (from.enter) {
			case complete_enter::moved: return "moved";
			case complete_enter::accept: return "accept";
			case complete_enter::line: return "line";
		}
	}
	if (name == "colors")
		return from.colors == complete_colors::ls ? "ls" : "none";
	if (name == "auto")
		return boolean(from.auto_open);
	if (name == "fuzzy")
		return boolean(from.fuzzy);
	if (name == "groups")
		return boolean(from.groups);
	if (name == "dirs_first")
		return boolean(from.dirs_first);
	if (name == "preselect")
		return boolean(from.preselect);
	const popup_settings& popup = from.popup;
	if (name == "popup.columns") {
		scratch.length = 0;
		if (popup.row.empty()) {
			detail::spell_popup_columns(popup, scratch);
			return scratch.view();
		}
		// A template's fields, each a group of its own.
		for (std::size_t i = 0; i < popup.row.count; ++i) {
			const row_item& one = popup.row.items[i];
			if (one.literal() || one.field >= popup_field_count)
				continue;
			if (scratch.length != 0)
				scratch.put(";");
			scratch.put(popup_field_names[one.field]);
		}
		return scratch.view();
	}
	if (name == "popup.row") {
		scratch.length = 0;
		if (popup.row.empty())
			spell_row_template(row_from_columns(popup), row_fields::popup, scratch);
		else
			spell_row_template(popup.row, row_fields::popup, scratch);
		return scratch.view();
	}
	if (name == "popup.max_width") {
		if (popup.max_width_cells != 0)
			return number(popup.max_width_cells);
		if (popup.max_width_permille >= 1000)
			return "1.0";
		scratch.length = 0;
		scratch.put("0.");
		std::uint32_t v = popup.max_width_permille;
		const char digits[3] = {static_cast<char>('0' + v / 100), static_cast<char>('0' + v / 10 % 10),
		                        static_cast<char>('0' + v % 10)};
		std::size_t keep = 3;
		while (keep > 1 && digits[keep - 1] == '0')
			--keep;
		scratch.put(std::string_view{digits, keep});
		return scratch.view();
	}
	if (name == "popup.max_height")
		return number(popup.max_height);
	if (name == "popup.placement")
		return popup.placement == popup_side::above ? "above" : "below";
	if (name == "popup.scrollbar")
		return boolean(popup.scrollbar);
	if (name == "popup.doc.enabled")
		return boolean(popup.doc);
	if (name == "popup.doc.max_width")
		return number(popup.doc_max_width);
	if (name == "popup.doc.max_height")
		return number(popup.doc_max_height);
	return {};
}

// The values a setting accepts, for an error message.
[[nodiscard]] constexpr std::string_view completion_setting_values(std::string_view name) noexcept {
	if (name == "case")
		return "'sensitive', 'insensitive' or 'smart'";
	if (name == "menu")
		return "'select', 'cycle', 'list', 'below' or 'popup'";
	if (name == "colors")
		return "'ls' or 'none'";
	if (name == "enter")
		return "'moved', 'accept' or 'line'";
	if (name == "fuzzy" || name == "groups" || name == "dirs_first" || name == "preselect"
	    || name == "popup.scrollbar" || name == "popup.doc.enabled")
		return "true or false";
	if (name == "popup.columns")
		return "a list of column groups of 'kind', 'label', 'description', 'source' and 'origin', "
		       "each at most once, 'label' among them";
	if (name == "popup.row")
		return "a preset ('minimal', 'short', 'medium' or 'long') or a row template of 'kind', "
		       "'label', 'description', 'source' and 'origin', 'label' among them";
	if (name == "popup.max_width")
		return "a fraction of the screen in (0, 1] or a number of cells from 2 to 1000";
	if (name == "popup.max_height" || name == "popup.doc.max_height")
		return "a number from 1 to 100";
	if (name == "popup.placement")
		return "'below' or 'above'";
	if (name == "popup.doc.max_width")
		return "a number from 8 to 500";
	return {};
}

} // namespace lesh::leshper
