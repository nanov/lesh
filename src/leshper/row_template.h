#pragma once

// ROW TEMPLATES (#414): what one row of the completion popup, the history panel
// or the directories panel shows, written in the prompt's template language.
//
//   lesh.complete{ popup = { row = "{kind} {label:match} {description:extra}" } }
//   lesh.panels.history{ actions = { history_up = { row = "long" } } }
//
// THE GRAMMAR IS THE PROMPT'S (`ui/prompt/prompt.h`, `scan_template`): free
// literal runs, and placements of five colon-separated slots,
//
//   {name[:style[:type[:prefix[:postfix]]]]}     escapes \{ \} \( \) \: \n \t \\
//
// with an empty slot the default and a sixth slot refused. What differs is what
// the slots mean on a row:
//
//   name     a FIELD of the panel's row (`row_field_names`), or `literal`.
//   style    a ROLE (`match`, `extra`, `text`, `kind`, a panel role's suffix
//            such as `number` or `scale.3`, or a full name such as
//            `ui.menu.extra` or `popup.detail`), or an inline style in the
//            prompt's style grammar (`cyan.bold`). `match` is the field in the
//            row's text with the letters the query matched highlighted, which
//            is what the label has always drawn.
//   type     the column's WIDTH RULE (#431), blank-separated words:
//            `N` or `N%` a fixed width, `min=N[%]`, `max=N[%]`, `fill` (take
//            the room left), `ellipsis` or `cut` (how a narrowed value ends)
//            and `shrink=N` (1-9: which column gives first when the row is
//            too wide). A percentage is of the screen for the popup and of
//            the panel's width for a panel. `parse_row_type`.
//   prefix,  bytes drawn around the field, and only when the field has a value
//   postfix  on that row: `{source:extra::(:)}` draws `(file)` or nothing.
//
// A FIELD IS A COLUMN, aligned across the visible rows. A run of spaces between
// two placements is the gap between their columns; any other literal is a
// column of its own, the same on every row.
//
// GROUPS `( )` (#431) are the prompt's: a group shows on a row when a field
// inside it has a value there, and its literals and affixes go blank with it.
// The columns stay, so the rows still line up; a group shown on no row of the
// popup takes its literal columns out with it. Groups nest; each holds a field.
//
// PRESETS (owner, 2026-12-21). `minimal`, `short`, `medium` and `long` name a
// template each (`row_preset_spelling`), so a user can pick one by name and
// copy its spelling from the docs to tweak.
//
// COMPILED ONCE, at the setting's write, into a fixed-size value: no pointer
// into itself, comparable with `==`, and copied by the option sets and the
// state like any other option. A paint reads its items; nothing is parsed or
// allocated per row.

#include "leshper/style_grammar.h"
#include "leshper/surface.h"
#include "leshper/theme_roles.h"
#include "substrate/numeric.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::leshper {

// Whose fields a template names.
enum class row_fields : std::uint8_t { popup, history, directories };

// The fields, by index: the popup's are `popup_field`'s values
// (`completion_settings.h`), the history panel's `panel_field`'s
// (`panel_state.h`, spelled as its `columns` option spells them), and the
// directories panel's one field is the row's text, `panel_field::command`.
inline constexpr std::string_view popup_row_fields[] = {
	"kind", "label", "description", "source", "origin",
};
inline constexpr std::string_view history_row_fields[] = {
	"command", "duration", "age", "exit", "cwd",
};
inline constexpr std::string_view directories_row_fields[] = {
	"path",
};

[[nodiscard]] constexpr std::span<const std::string_view> row_field_names(row_fields fields) noexcept {
	switch (fields) {
		case row_fields::popup: return popup_row_fields;
		case row_fields::history: return history_row_fields;
		case row_fields::directories: return directories_row_fields;
	}
	return {};
}

// An item that is no field: its text is its prefix run.
inline constexpr std::uint8_t row_literal = 0xFFu;
// An item in no group, and a group at the top of the row.
inline constexpr std::uint8_t row_no_group = 0xFFu;
// The role a field wears when its style slot names none: the field's own.
inline constexpr std::uint8_t row_role_own = 0xFFu;
// The row's kind's role (`kind_role`), the kind glyph's colour.
inline constexpr std::uint8_t row_role_kind = 0xFEu;

// One end of a width rule: cells, or a fraction in thousandths (`panel_extent`'s
// shape; this header does not see panel.h). Neither set is unset.
struct row_extent {
	std::uint16_t cells = 0;
	std::uint16_t permille = 0;

	[[nodiscard]] constexpr bool set() const noexcept { return cells != 0 || permille != 0; }
	[[nodiscard]] constexpr std::uint16_t of(std::uint16_t total) const noexcept {
		return cells != 0 ? cells
		                  : static_cast<std::uint16_t>(static_cast<std::uint32_t>(total) * permille / 1000u);
	}
	friend constexpr bool operator==(const row_extent&, const row_extent&) noexcept = default;
};

// How a value narrower than its column ends: the panel's own way, `…`, or cut.
enum class row_cut : std::uint8_t { own, ellipsis, cut };

// One column of the row: a field or a literal, its role or pen, the bytes
// around it and the blank cells after it.
struct row_item {
	std::uint8_t field = row_literal;
	std::uint8_t role = row_role_own;
	// Blank cells between this item's column and the next one's.
	std::uint8_t gap = 0;
	// Which items a dropped column's gap is shared with (the popup's
	// `columns` groups); every item of a template is a group of its own.
	std::uint8_t group = 0;
	// The query's matched letters in the match pen.
	bool match = false;
	// `pen` is drawn over the role's.
	bool styled = false;
	// Runs of the template's arena: the style slot as written (for spelling
	// it back), the prefix (a literal's text) and the postfix.
	std::uint8_t spec_at = 0;
	std::uint8_t spec_length = 0;
	std::uint8_t prefix_at = 0;
	std::uint8_t prefix_length = 0;
	std::uint8_t postfix_at = 0;
	std::uint8_t postfix_length = 0;
	style pen{};
	// THE TYPE SLOT (#431). `width` fixes the column, `min` and `max` bound
	// it; `fill` takes the room left. `shrink` 0 is the panel's own order.
	row_extent width{};
	row_extent min{};
	row_extent max{};
	bool fill = false;
	row_cut cut = row_cut::own;
	std::uint8_t shrink = 0;
	// The innermost group the item is in (#431), or `row_no_group`.
	std::uint8_t within = row_no_group;

	[[nodiscard]] constexpr bool literal() const noexcept { return field == row_literal; }
	// Whether the type slot said anything.
	[[nodiscard]] constexpr bool typed() const noexcept {
		return width.set() || min.set() || max.set() || fill || cut != row_cut::own || shrink != 0;
	}
	[[nodiscard]] constexpr bool affixed() const noexcept {
		return !literal() && (prefix_length != 0 || postfix_length != 0);
	}

	friend constexpr bool operator==(const row_item&, const row_item&) noexcept = default;
};

struct row_template {
	static constexpr std::size_t most_items = 8;
	static constexpr std::size_t most_bytes = 64;

	std::array<row_item, most_items> items{};
	std::array<char, most_bytes> arena{};
	// Each group's enclosing group (`row_no_group` at the top), in the order
	// the groups open; a group holds at least one field, so at most one per
	// item.
	std::array<std::uint8_t, most_items> outer{};
	std::uint8_t count = 0;
	std::uint8_t used = 0;
	std::uint8_t groups = 0;

	// No template: the owner's `columns` are the row (`row_from_columns`).
	[[nodiscard]] constexpr bool empty() const noexcept { return count == 0; }

	[[nodiscard]] constexpr std::string_view run(std::uint8_t at, std::uint8_t length) const noexcept {
		return length == 0 ? std::string_view{} : std::string_view{arena.data() + at, length};
	}
	[[nodiscard]] constexpr std::string_view prefix(const row_item& one) const noexcept {
		return run(one.prefix_at, one.prefix_length);
	}
	[[nodiscard]] constexpr std::string_view postfix(const row_item& one) const noexcept {
		return run(one.postfix_at, one.postfix_length);
	}
	[[nodiscard]] constexpr std::string_view spec(const row_item& one) const noexcept {
		return run(one.spec_at, one.spec_length);
	}
	// A literal item's text.
	[[nodiscard]] constexpr std::string_view text(const row_item& one) const noexcept {
		return prefix(one);
	}
	[[nodiscard]] constexpr bool shows(std::uint8_t field) const noexcept {
		for (std::size_t i = 0; i < count; ++i)
			if (items[i].field == field)
				return true;
		return false;
	}

	// THE GROUPS A ROW SHOWS (#431), one bit each: every group holding a field
	// `has(field)` says has a value on this row, and the groups around it.
	// Zero, and no call to `has`, for a template without groups.
	template <class Has>
	[[nodiscard]] constexpr std::uint8_t shown_groups(Has&& has) const noexcept {
		std::uint8_t mask = 0;
		if (groups == 0)
			return mask;
		for (std::size_t i = 0; i < count; ++i) {
			const row_item& one = items[i];
			if (one.literal() || one.within == row_no_group || !has(one.field))
				continue;
			for (std::uint8_t g = one.within; g != row_no_group && (mask & (1u << g)) == 0; g = outer[g])
				mask = static_cast<std::uint8_t>(mask | (1u << g));
		}
		return mask;
	}
	// Whether `one` is blank on a row that shows `mask`.
	[[nodiscard]] static constexpr bool hidden(const row_item& one, std::uint8_t mask) noexcept {
		return one.within != row_no_group && (mask & (1u << one.within)) == 0;
	}

	// Appends `bytes` to the arena; false when they do not fit.
	constexpr bool keep(std::string_view bytes, std::uint8_t& at, std::uint8_t& length) noexcept {
		if (bytes.size() > most_bytes - used)
			return false;
		at = bytes.empty() ? 0 : used;   // one spelling of "nothing", so == compares rows
		length = static_cast<std::uint8_t>(bytes.size());
		for (const char c : bytes)
			arena[used++] = c;
		return true;
	}

	friend constexpr bool operator==(const row_template&, const row_template&) noexcept = default;
};

// ---------------------------------------------------------------------------
// The presets.
// ---------------------------------------------------------------------------

inline constexpr std::string_view row_preset_names[] = {"minimal", "short", "medium", "long"};

// The template preset `name` spells for `fields`, or empty for no preset.
[[nodiscard]] constexpr std::string_view row_preset_spelling(row_fields fields,
                                                              std::string_view name) noexcept {
	std::size_t which = 0;
	while (which < std::size(row_preset_names) && row_preset_names[which] != name)
		++which;
	if (which == std::size(row_preset_names))
		return {};
	switch (fields) {
		case row_fields::popup: {
			constexpr std::string_view popup[] = {
				"{label:match}",
				"{kind} {label:match}",
				"{kind} {label:match} {description:extra}",
				"{kind} {label:match} {description:extra} {source:extra} {origin:extra}",
			};
			return popup[which];
		}
		case row_fields::history: {
			constexpr std::string_view history[] = {
				"{command:match}",
				"{command:match}",
				"{duration} {age:extra} {command:match}",
				"{command:match} {duration} {exit:extra} {age:extra} {cwd:extra}",
			};
			return history[which];
		}
		case row_fields::directories: return "{path:match}";
	}
	return {};
}

// ---------------------------------------------------------------------------
// The style slot.
// ---------------------------------------------------------------------------

struct row_style {
	bool ok = false;
	bool match = false;
	bool styled = false;
	std::uint8_t role = row_role_own;
	style pen{};
	std::size_t error_at = 0;
};

namespace row_template_detail {

// `panel<suffix>`'s role, for a suffix with its dot (`.detail`); count when none.
[[nodiscard]] constexpr std::size_t role_with_suffix(std::string_view suffix) noexcept {
	for (std::size_t r = 0; r < panel_role_count; ++r)
		if (panel_roles[r].name.substr(5) == suffix)
			return r;
	return panel_role_count;
}

[[nodiscard]] constexpr row_style as_role(std::size_t role) noexcept {
	row_style made;
	made.ok = true;
	if (role == static_cast<std::size_t>(panel_role::match))
		made.match = true;
	else
		made.role = static_cast<std::uint8_t>(role);
	return made;
}

} // namespace row_template_detail

// A style slot: a role's name, or an inline style. Empty is the field's own.
[[nodiscard]] constexpr row_style resolve_row_style(std::string_view spec) noexcept {
	using namespace row_template_detail;
	row_style made;
	if (spec.empty()) {
		made.ok = true;
		return made;
	}
	struct alias {
		std::string_view name;
		std::uint8_t role;
		bool match;
	};
	constexpr alias aliases[] = {
		{"match", row_role_own, true},
		{"ui.menu.match", row_role_own, true},
		{"text", static_cast<std::uint8_t>(panel_role::panel), false},
		{"ui.menu", static_cast<std::uint8_t>(panel_role::panel), false},
		{"extra", static_cast<std::uint8_t>(panel_role::detail), false},
		{"ui.menu.extra", static_cast<std::uint8_t>(panel_role::detail), false},
		{"kind", row_role_kind, false},
		{"ui.menu.kind", row_role_kind, false},
	};
	for (const alias& one : aliases)
		if (one.name == spec) {
			made.ok = true;
			made.match = one.match;
			made.role = one.role;
			return made;
		}
	// A component's role (`panel.detail`, `popup.scale.2`): the row wears its
	// own component's, so the prefix only names the family.
	for (const std::string_view prefix : ui_component_prefixes) {
		if (spec == prefix)
			return as_role(static_cast<std::size_t>(panel_role::panel));
		if (spec.size() > prefix.size() && spec.substr(0, prefix.size()) == prefix
		    && spec[prefix.size()] == '.') {
			const std::size_t role = role_with_suffix(spec.substr(prefix.size()));
			if (role != panel_role_count)
				return as_role(role);
		}
	}
	// A bare suffix: `number`, `scale.3`, `kind.directory`.
	for (std::size_t r = 1; r < panel_role_count; ++r)
		if (panel_roles[r].name.substr(6) == spec)
			return as_role(r);
	const style_parse parsed = parse_style(spec);
	if (!parsed.ok) {
		made.error_at = parsed.error_at;
		return made;
	}
	made.ok = true;
	made.styled = true;
	made.pen = parsed.value;
	return made;
}

// ---------------------------------------------------------------------------
// Compiling.
// ---------------------------------------------------------------------------

enum class row_error : std::uint8_t {
	none,
	unclosed_placement,
	too_many_fields,   // a sixth slot
	empty_name,
	unknown_field,
	field_twice,
	bad_style,
	bad_escape,
	bad_type,
	literal_needs_text,
	literal_takes_no_type,
	unbalanced_group,
	unclosed_group,
	empty_group,
	too_many_items,
	too_long,
	no_field,
	needs_label,
};

// `at` is a byte offset into the template as written (for a preset, into its
// spelling).
struct row_check {
	bool ok = true;
	std::size_t at = 0;
	row_error error = row_error::none;
};

namespace row_template_detail {

// The prompt's eight escapes.
[[nodiscard]] constexpr bool escape_byte(char spelled, char& out) noexcept {
	switch (spelled) {
		case '{': case '}': case '(': case ')': case ':': case '\\':
			out = spelled;
			return true;
		case 'n': out = '\n'; return true;
		case 't': out = '\t'; return true;
		default: return false;
	}
}

// Unescaped bytes, at most a template's arena.
struct buffer {
	std::array<char, row_template::most_bytes> bytes{};
	std::size_t length = 0;
	bool overflowed = false;

	constexpr void push(char c) noexcept {
		if (length == bytes.size()) {
			overflowed = true;
			return;
		}
		bytes[length++] = c;
	}
	[[nodiscard]] constexpr std::string_view view() const noexcept { return {bytes.data(), length}; }
};

// `raw` (already checked) unescaped onto `out`.
constexpr void unescape(std::string_view raw, buffer& out) noexcept {
	for (std::size_t i = 0; i < raw.size(); ++i) {
		char decoded = 0;
		if (raw[i] == '\\' && i + 1 < raw.size() && escape_byte(raw[i + 1], decoded)) {
			out.push(decoded);
			++i;
			continue;
		}
		out.push(raw[i]);
	}
}

[[nodiscard]] constexpr std::uint8_t add_gap(std::uint8_t gap, std::size_t more) noexcept {
	const std::size_t sum = gap + more;
	return static_cast<std::uint8_t>(sum > 255 ? 255 : sum);
}

} // namespace row_template_detail

// ---------------------------------------------------------------------------
// The type slot: a column's width rule (#431).
// ---------------------------------------------------------------------------

namespace row_template_detail {

// `N` (cells, 1-999) or `N%` (1-100) into `out`; false for anything else.
[[nodiscard]] constexpr bool parse_extent(std::string_view word, row_extent& out) noexcept {
	const bool percent = !word.empty() && word.back() == '%';
	if (percent)
		word.remove_suffix(1);
	// The template is a completion or panel setting: that site's digits.
	const numeric_result parsed = parse_integer(word, numeric_site::completion_setting);
	if (parsed.status != numeric_parse::ok || parsed.value < 1 || parsed.value > (percent ? 100 : 999))
		return false;
	const auto value = static_cast<unsigned>(parsed.value);
	out = {};
	if (percent)
		out.permille = static_cast<std::uint16_t>(value * 10);
	else
		out.cells = static_cast<std::uint16_t>(value);
	return true;
}

} // namespace row_template_detail

// A type slot's words onto `into`. False with `error_at` the failing word's
// offset in `type`. Each word at most once; `ellipsis` and `cut` exclude each
// other, and a fixed width excludes `fill`, `min` and `max`.
[[nodiscard]] constexpr bool parse_row_type(std::string_view type, row_item& into,
                                            std::size_t& error_at) noexcept {
	using namespace row_template_detail;
	row_item made = into;
	std::size_t i = 0;
	while (i < type.size()) {
		if (type[i] == ' ') {
			++i;
			continue;
		}
		std::size_t end = i;
		while (end < type.size() && type[end] != ' ')
			++end;
		const std::string_view word = type.substr(i, end - i);
		error_at = i;
		const auto bounded = [&](std::string_view key, row_extent& slot) {
			return word.size() > key.size() && word.substr(0, key.size()) == key && !slot.set()
			    && parse_extent(word.substr(key.size()), slot);
		};
		bool ok = false;
		if (word == "fill") {
			ok = !made.fill;
			made.fill = true;
		} else if (word == "ellipsis" || word == "cut") {
			ok = made.cut == row_cut::own;
			made.cut = word == "cut" ? row_cut::cut : row_cut::ellipsis;
		} else if (word.substr(0, 4) == "min=") {
			ok = bounded("min=", made.min);
		} else if (word.substr(0, 4) == "max=") {
			ok = bounded("max=", made.max);
		} else if (word.substr(0, 7) == "shrink=") {
			ok = word.size() == 8 && word[7] >= '1' && word[7] <= '9' && made.shrink == 0;
			made.shrink = static_cast<std::uint8_t>(ok ? word[7] - '0' : 0);
		} else {
			ok = !made.width.set() && parse_extent(word, made.width);
		}
		if (!ok)
			return false;
		i = end;
	}
	if (made.width.set() && (made.fill || made.min.set() || made.max.set())) {
		error_at = 0;
		return false;
	}
	into = made;
	return true;
}

// `one`'s type slot as `parse_row_type` reads it, canonical: the width, min,
// max, fill, the ending and shrink, in that order.
template <class Out>
constexpr void spell_row_type(const row_item& one, Out& out) {
	bool first = true;
	const auto word = [&](std::string_view text) {
		if (!first)
			out.put(" ");
		first = false;
		out.put(text);
	};
	const auto extent = [&](std::string_view key, const row_extent& e) {
		if (!e.set())
			return;
		word(key);
		unsigned value = e.cells != 0 ? e.cells : e.permille / 10u;
		char digits[4] = {};
		std::size_t n = 0;
		do {
			digits[n++] = static_cast<char>('0' + value % 10);
			value /= 10;
		} while (value != 0 && n < 3);
		while (n > 0)
			out.put(std::string_view{&digits[--n], 1});
		if (e.cells == 0)
			out.put("%");
	};
	extent("", one.width);
	extent("min=", one.min);
	extent("max=", one.max);
	if (one.fill)
		word("fill");
	if (one.cut != row_cut::own)
		word(one.cut == row_cut::cut ? "cut" : "ellipsis");
	if (one.shrink != 0) {
		word("shrink=");
		const char digit = static_cast<char>('0' + one.shrink);
		out.put(std::string_view{&digit, 1});
	}
}

// Compiles `text` - a preset's name or a template - into `out`, which is
// written only when the answer is ok.
[[nodiscard]] constexpr row_check compile_row_template(std::string_view text, row_fields fields,
                                                       row_template& out) noexcept {
	using namespace row_template_detail;
	if (const std::string_view preset = row_preset_spelling(fields, text); !preset.empty())
		text = preset;
	const std::span<const std::string_view> names = row_field_names(fields);
	row_template made;
	row_check answer;
	const auto fail = [&](row_error which, std::size_t at) {
		answer.ok = false;
		answer.error = which;
		answer.at = at;
		return answer;
	};
	// The group being filled (#431), where each opened, and whether it holds
	// a field yet.
	std::uint8_t current = row_no_group;
	std::array<std::size_t, row_template::most_items> opened_at{};
	std::array<bool, row_template::most_items> holds_field{};
	// A new item at the end, in a gap group of its own and the open group.
	const auto add = [&](row_item& into) -> bool {
		if (made.count == row_template::most_items)
			return false;
		into.group = made.count;
		into.within = current;
		made.items[made.count++] = into;
		return true;
	};
	// A free literal run: its spaces are gaps, anything else a literal column.
	const auto literal_run = [&](std::string_view run, std::size_t at) -> bool {
		std::size_t lead = 0;
		while (lead < run.size() && run[lead] == ' ')
			++lead;
		if (lead == run.size() && made.count != 0) {
			made.items[made.count - 1].gap = add_gap(made.items[made.count - 1].gap, lead);
			return true;
		}
		std::size_t trail = 0;
		while (trail < run.size() - lead && run[run.size() - 1 - trail] == ' ')
			++trail;
		std::size_t from = 0;
		if (made.count != 0) {
			made.items[made.count - 1].gap = add_gap(made.items[made.count - 1].gap, lead);
			from = lead;
		}
		if (lead == run.size())
			trail = 0;   // all blanks, first in the row: a column of blanks
		row_item one;
		if (!made.keep(run.substr(from, run.size() - from - trail), one.prefix_at, one.prefix_length)) {
			(void)fail(row_error::too_long, at);
			return false;
		}
		one.gap = static_cast<std::uint8_t>(trail > 255 ? 255 : trail);
		if (!add(one)) {
			(void)fail(row_error::too_many_items, at);
			return false;
		}
		return true;
	};

	std::array<bool, 8> seen{};
	bool any_field = false;
	std::size_t i = 0;
	while (i < text.size()) {
		// --- a literal run ---
		const std::size_t run_start = i;
		std::size_t run_end = text.size();
		while (true) {
			const std::size_t at = text.find_first_of("{()\\", i);
			if (at == std::string_view::npos) {
				i = text.size();
				break;
			}
			if (text[at] != '\\') {
				run_end = at;
				i = at;
				break;
			}
			char decoded = 0;
			if (at + 1 >= text.size() || !escape_byte(text[at + 1], decoded))
				return fail(row_error::bad_escape, at);
			i = at + 2;
		}
		if (run_end > run_start) {
			buffer run;
			unescape(text.substr(run_start, run_end - run_start), run);
			if (run.overflowed)
				return fail(row_error::too_long, run_start);
			if (!literal_run(run.view(), run_start))
				return answer;
		}
		if (i >= text.size())
			break;
		if (text[i] == '(') {
			// A group per field at most, so `most_items` of them.
			if (made.groups == row_template::most_items)
				return fail(row_error::too_many_items, i);
			const std::uint8_t id = made.groups++;
			made.outer[id] = current;
			opened_at[id] = i;
			current = id;
			++i;
			continue;
		}
		if (text[i] == ')') {
			if (current == row_no_group)
				return fail(row_error::unbalanced_group, i);
			if (!holds_field[current])
				return fail(row_error::empty_group, opened_at[current]);
			current = made.outer[current];
			++i;
			continue;
		}

		// --- a placement ---
		const std::size_t open_at = i;
		std::array<std::string_view, 5> slot{};
		std::array<std::size_t, 5> slot_at{};
		std::size_t filled = 0;
		std::size_t start = open_at + 1;
		bool closed = false;
		std::size_t k = start;
		while (k < text.size()) {
			const char one = text[k];
			if (one == '\\') {
				char decoded = 0;
				if (k + 1 >= text.size() || !escape_byte(text[k + 1], decoded))
					return fail(row_error::bad_escape, k);
				k += 2;
				continue;
			}
			if (one != ':' && one != '}') {
				++k;
				continue;
			}
			if (filled < 5) {
				slot[filled] = text.substr(start, k - start);
				slot_at[filled] = start;
				++filled;
			} else if (k > start || one == ':') {
				return fail(row_error::too_many_fields, start - 1);
			}
			start = k + 1;
			++k;
			if (one == '}') {
				closed = true;
				break;
			}
		}
		if (!closed)
			return fail(row_error::unclosed_placement, open_at);
		i = k;

		const std::string_view name = slot[0];
		if (name.empty())
			return fail(row_error::empty_name, slot_at[0]);
		const row_style looks = resolve_row_style(slot[1]);
		if (!looks.ok)
			return fail(row_error::bad_style, slot_at[1] + looks.error_at);
		buffer prefix;
		unescape(slot[3], prefix);
		buffer postfix;
		unescape(slot[4], postfix);
		if (prefix.overflowed || postfix.overflowed)
			return fail(row_error::too_long, open_at);

		row_item one;
		one.role = looks.role;
		one.match = looks.match;
		one.styled = looks.styled;
		one.pen = looks.pen;
		if (name == "literal") {
			if (!slot[2].empty())
				return fail(row_error::literal_takes_no_type, slot_at[2]);
			if (prefix.length + postfix.length == 0)
				return fail(row_error::literal_needs_text, slot_at[0]);
			for (std::size_t b = 0; b < postfix.length; ++b)
				prefix.push(postfix.bytes[b]);
			if (prefix.overflowed || !made.keep(prefix.view(), one.prefix_at, one.prefix_length))
				return fail(row_error::too_long, open_at);
		} else {
			std::size_t field = 0;
			while (field < names.size() && names[field] != name)
				++field;
			if (field == names.size())
				return fail(row_error::unknown_field, slot_at[0]);
			std::size_t type_at = 0;
			if (!parse_row_type(slot[2], one, type_at))
				return fail(row_error::bad_type, slot_at[2] + type_at);
			if (seen[field])
				return fail(row_error::field_twice, slot_at[0]);
			seen[field] = true;
			any_field = true;
			for (std::uint8_t g = current; g != row_no_group; g = made.outer[g])
				holds_field[g] = true;
			// The directories panel's `path` is the row's text.
			one.field = static_cast<std::uint8_t>(field);
			if (!made.keep(prefix.view(), one.prefix_at, one.prefix_length)
			    || !made.keep(postfix.view(), one.postfix_at, one.postfix_length))
				return fail(row_error::too_long, open_at);
		}
		if (!made.keep(slot[1], one.spec_at, one.spec_length))
			return fail(row_error::too_long, open_at);
		if (!add(one))
			return fail(row_error::too_many_items, open_at);
	}
	if (current != row_no_group)
		return fail(row_error::unclosed_group, opened_at[current]);
	if (!any_field)
		return fail(row_error::no_field, 0);
	// THE POPUP SHOWS ITS LABEL: it is what goes under the word being completed.
	if (fields == row_fields::popup && !seen[1])
		return fail(row_error::needs_label, 0);
	out = made;
	return answer;
}

// What a refusal means, for a message.
[[nodiscard]] constexpr std::string_view row_error_text(row_error error) noexcept {
	switch (error) {
		case row_error::none: return "";
		case row_error::unclosed_placement: return "a '{' is not closed";
		case row_error::too_many_fields: return "a placement has at most five slots";
		case row_error::empty_name: return "a placement names no field";
		case row_error::unknown_field: return "no such field";
		case row_error::field_twice: return "a field is shown twice";
		case row_error::bad_style: return "not a role or a style";
		case row_error::bad_escape: return "not an escape";
		case row_error::bad_type:
			return "not a width rule (N, N%, min=N, max=N, fill, ellipsis, cut, shrink=1-9)";
		case row_error::literal_needs_text: return "a literal needs text";
		case row_error::literal_takes_no_type: return "a literal takes no type";
		case row_error::unbalanced_group: return "a ')' closes no group";
		case row_error::unclosed_group: return "a '(' is not closed";
		case row_error::empty_group: return "a group shows no field";
		case row_error::too_many_items: return "more than eight columns";
		case row_error::too_long: return "more than 64 bytes of text";
		case row_error::no_field: return "it shows no field";
		case row_error::needs_label: return "a popup row shows the label";
	}
	return "";
}

// ---------------------------------------------------------------------------
// Spelling one back.
// ---------------------------------------------------------------------------

// `from` as a template `compile_row_template` takes, onto `out` (anything with
// `put(std::string_view)`). Canonical: the slots as compiled, each gap as that
// many spaces.
template <class Out>
constexpr void spell_row_template(const row_template& from, row_fields fields, Out& out) {
	const std::span<const std::string_view> names = row_field_names(fields);
	const auto escaped = [&](std::string_view bytes, std::string_view specials) {
		for (const char c : bytes) {
			if (c == '\n') {
				out.put("\\n");
			} else if (c == '\t') {
				out.put("\\t");
			} else {
				if (specials.find(c) != std::string_view::npos)
					out.put("\\");
				out.put(std::string_view{&c, 1});
			}
		}
	};
	// The groups open around the item being spelled, outermost first (#431).
	// An item's groups open after the gap before it and close before the gap
	// after it.
	using chain = std::array<std::uint8_t, row_template::most_items>;
	chain open{};
	std::size_t depth = 0;
	const auto chain_of = [&](std::uint8_t within, chain& links) {
		std::size_t n = 0;
		for (std::uint8_t g = within; g != row_no_group && n < links.size(); g = from.outer[g])
			links[n++] = g;
		for (std::size_t a = 0; a < n / 2; ++a) {
			const std::uint8_t t = links[a];
			links[a] = links[n - 1 - a];
			links[n - 1 - a] = t;
		}
		return n;
	};
	const auto common = [&](const chain& links, std::size_t n) {
		std::size_t k = 0;
		while (k < depth && k < n && open[k] == links[k])
			++k;
		return k;
	};
	for (std::size_t i = 0; i < from.count; ++i) {
		const row_item& one = from.items[i];
		const std::string_view spec = from.spec(one);
		chain mine{};
		const std::size_t links = chain_of(one.within, mine);
		for (std::size_t k = common(mine, links); k < links; ++k) {
			out.put("(");
			open[k] = mine[k];
			depth = k + 1;
		}
		if (one.literal() && spec.empty()) {
			escaped(from.text(one), "{()\\");
		} else if (one.literal()) {
			out.put("{literal:");
			out.put(spec);
			out.put("::");
			escaped(from.text(one), "{}:\\");
			out.put("}");
		} else {
			out.put("{");
			out.put(one.field < names.size() ? names[one.field] : std::string_view{"?"});
			if (!spec.empty() || one.typed() || one.affixed()) {
				out.put(":");
				out.put(spec);
			}
			if (one.typed() || one.affixed()) {
				out.put(":");
				spell_row_type(one, out);
			}
			if (one.affixed()) {
				out.put(":");
				escaped(from.prefix(one), "{}:\\");
				if (one.postfix_length != 0) {
					out.put(":");
					escaped(from.postfix(one), "{}:\\");
				}
			}
			out.put("}");
		}
		// What the next item is not in closes before the gap.
		chain next{};
		const std::size_t next_links = i + 1 < from.count ? chain_of(from.items[i + 1].within, next) : 0;
		for (const std::size_t keep = common(next, next_links); depth > keep; --depth)
			out.put(")");
		for (std::size_t g = 0; g < one.gap; ++g)
			out.put(" ");
	}
}

} // namespace lesh::leshper
