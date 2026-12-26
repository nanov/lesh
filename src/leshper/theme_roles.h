#pragma once

// THE ROLE CATALOGUE (#381 follow-up, ADR-0023 "UI styling"): every style name
// lesh itself defines, in one compile-time table, each with its default pen or
// the role it LINKS to, and a perfect hash from name to row.
//
// THREE TIERS, Neovim's and blink.cmp's model:
//
//   ui.*        THE GENERIC LAYER (Neovim's Pmenu / NormalFloat family). The
//               defaults live here: the float's palette-8 background, the dim
//               quiet text, the reverse selection, the bold+underline match -
//               the palette look, until the adaptive defaults below apply.
//   panel.*     every panel's roles, as they were before this layer existed.
//               Each LINKS to its `ui.*` role, so a theme that set `panel.*`
//               keeps working and one that sets `ui.*` reaches every panel.
//   popup.*,    one component's roles (blink's `BlinkCmp*`): the completion
//   history.*,  popup, the history panel, the directories panel. Generated:
//   dirs.*      `<component><suffix>` for every panel role's suffix, linked
//               to `panel<suffix>`. `menu.*` is the menu below the line.
//
// THE ADAPTIVE DEFAULTS (owner, 2026-12-21): the floats look like a card a
// shade off the terminal's own background, with depth from colour rather than
// lines. A row's `adaptive` is a theme spec (`theme_spec.h`) made from the
// terminal's colours, the OSC 10/11 answer; it replaces the row's default pen
// while ALL of these hold:
//   - the terminal answered both colours,
//   - it draws truecolor (at 256 colours, or under NO_COLOR, the palette pens
//     below are the look, exactly as before),
//   - every colour the spec reads is known,
//   - and nobody set the role (an explicit pen, a link's or a spec, wins).
// The accent is lesh's own blue, #4c7dff, pulled toward the terminal's
// foreground so it reads on a dark and on a light background alike: no
// palette slot is read, so the default asks no OSC 4.
//
// A LINK IS NOT A COPY. A role with no pen of its own wears its link's, and
// follows it when the link is recoloured; an explicit pen on the role wins;
// unbinding it goes back to the link. Chains are resolved when the theme
// changes (`style_table`), never at paint.
//
// THE PERFECT HASH is the builtin table's (`runtime/builtins.cpp`): FNV-1a of
// the whole name, multiply-shift by a seed searched for at compile time until
// no two names share a slot. A lookup is one hash, one byte read and one string
// compare. It runs at set time - an intern, a `LESH_COLOR_*` name, a
// derivation's `from` - and never at paint, where a role is an array index.

#include "leshper/surface.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// One row of a default table: a name, its pen, and the adaptive spec that
// replaces the pen once the terminal's colours are known (empty for none).
struct theme_entry {
	std::string_view name;
	style pen;
	std::string_view adaptive{};
};

// The syntax vocabulary's defaults (#124, #133, #270). MINIMAL on purpose:
// several names share a pen, every pen names a palette slot, and no pen sets
// a background - legibility is the user's terminal palette's.
inline constexpr theme_entry default_theme[] = {
	{"command.path", style{color::of_index(2)}},
	{"command.builtin", style{color::of_index(2)}},
	{"command.function", style{color::of_index(2)}},
	{"command.alias", style{color::of_index(2)}},
	{"command.unknown", style{color::of_index(1)}},
	// Its own slot rather than yellow's (strings) or green's (commands).
	{"keyword", style{color::of_index(5)}},
	{"comment", style{color::of_index(8)}},
	{"string.single", style{color::of_index(3)}},
	{"string.double", style{color::of_index(3)}},
	{"string.ansi_c", style{color::of_index(3)}},
	{"expansion.parameter", style{color::of_index(6)}},
	{"expansion.command", style{color::of_index(6)}},
	{"expansion.arithmetic", style{color::of_index(6)}},
	{"expansion.tilde", style{color::of_index(6)}},
	{"redirect.target", style{color::of_index(4)}},
	// The undercurl separates "cannot parse" from "cannot find" (#97).
	{"error.syntax", style{color::of_index(1), color::of_default(), attribute::undercurl}},
	// A Lua builtin's argument its spec refuses (#422): red like a command
	// that cannot be found, underlined, since the line still parses.
	{"error.argument", style{color::of_index(1), color::of_default(), attribute::underline}},
	// #133's: unobtrusive, zsh-autosuggestions' `fg=8` and fish's `brblack`.
	// `ui.ghost` links here, so the generic name and today's both work.
	{"suggestion", style{color::of_index(8)}, "mix(fg,bg,0.55)"},
	// #270's overlay box: the terminal's default, so the box reads as output.
	{"overlay", style{}},
};

// THE GENERIC LAYER AND THE PATH ROLES: the pens that are not a colour of some
// other role (ADR-0023 B11). `ui.float` is the one default with a BACKGROUND
// (palette 8, the slot every scheme makes a grey off its background); the
// selection and the match are attributes with no colour, the pens that survive
// `NO_COLOR`. The quiet text is the default foreground DIMMED, not `comment`'s
// palette 8, which is the float's own background (#381).
//
// The path roles (owner, amending B11): a file kind's colour is the theme's
// `path.*`, ls's own defaults as palette slots; `LS_COLORS` is the opt-in.
inline constexpr theme_entry default_panel_theme[] = {
	{"ui.float", style{color::of_default(), color::of_index(8)}, "+elevate(bg,0.06)"},
	{"ui.float.border", style{color::of_default(), color::of_default(), attribute::dim}},
	{"ui.float.footer", style{color::of_default(), color::of_default(), attribute::dim}},
	{"ui.menu.selection", style{color::of_default(), color::of_default(), attribute::reverse},
	 "bold.+elevate(mix(ui.float.bg,#4c7dff,0.22),0.02)"},
	{"ui.menu.extra", style{color::of_default(), color::of_default(), attribute::dim},
	 "mix(fg,ui.float.bg,0.4)"},
	{"ui.menu.match",
	 style{color::of_default(), color::of_default(), attribute::bold | attribute::underline},
	 "bold.mix(#4c7dff,fg,0.35)"},
	{"ui.scrollbar.gutter", style{color::of_default(), color::of_default(), attribute::dim}},
	{"ui.hint", style{color::of_default(), color::of_default(), attribute::dim}},
	{"ui.number", style{color::of_default(), color::of_default(), attribute::dim}},
	{"ui.header", style{color::of_default(), color::of_default(), attribute::dim}},
	// The menu below the line: its entries on the terminal's own background,
	// as they always were - not `ui.menu`, which wears the float's.
	{"menu", style{}},
	{"path.directory", style{color::of_index(4), color::of_default(), attribute::bold}},
	{"path.file", style{}},
	{"path.executable", style{color::of_index(2), color::of_default(), attribute::bold}},
	{"path.link", style{color::of_index(6), color::of_default(), attribute::bold}},
};

// A ROLE THAT MEANS SOMETHING ANOTHER ROLE ALREADY THEMES IS A LINK to it
// (ADR-0023 B11; blink's `default = true` links). Chains are allowed and
// resolved in one pass when the theme changes; a link's target is interned
// before the role (`lesh_style_intern`), so it always has the lower id.
struct theme_alias {
	std::string_view name;
	std::string_view target;
	// As `theme_entry::adaptive`: replaces the link once the terminal's
	// colours are known.
	std::string_view adaptive{};
};

inline constexpr theme_alias default_theme_aliases[] = {
	// The generic layer's own links.
	{"ui.float.title", "ui.header"},
	{"ui.menu", "ui.float"},
	{"ui.menu.kind", "ui.menu.extra"},
	// The selected row's text and its description and source columns.
	{"ui.menu.selection.text", "ui.menu.selection"},
	{"ui.menu.selection.extra", "ui.menu.extra", "mix(fg,ui.menu.selection.bg,0.25)"},
	{"ui.scrollbar.thumb", "ui.scrollbar.gutter", "mix(fg,ui.float.bg,0.6)"},
	{"ui.ghost", "suggestion"},
	// The panel family onto the generic layer.
	{"panel", "ui.menu"},
	{"panel.border", "ui.float.border"},
	{"panel.header", "ui.header"},
	{"panel.title", "ui.float.title"},
	{"panel.footer", "ui.float.footer"},
	{"panel.hint", "ui.hint"},
	{"panel.selection", "ui.menu.selection"},
	{"panel.selection.text", "ui.menu.selection.text"},
	{"panel.selection.extra", "ui.menu.selection.extra"},
	{"panel.match", "ui.menu.match"},
	{"panel.number", "ui.number"},
	{"panel.detail", "ui.menu.extra"},
	// The doc box a shade above the float it sits beside.
	{"panel.doc", "ui.float", "+elevate(ui.float.bg,0.04)"},
	{"panel.scrollbar", "ui.scrollbar.gutter"},
	{"panel.scrollbar.thumb", "ui.scrollbar.thumb"},
	// What a panel role means that lesh already themes.
	{"panel.kind.command", "command.builtin"},
	{"panel.kind.variable", "expansion.parameter"},
	{"panel.kind.option", "keyword"},
	{"panel.mode", "keyword"},
	{"panel.kind.file", "path.file"},
	{"panel.kind.directory", "path.directory"},
	{"panel.kind.executable", "path.executable"},
	{"panel.kind.symlink", "path.link"},
	{"panel.scale.1", "command.builtin"},
	{"panel.scale.3", "string.single"},
	{"panel.scale.5", "command.unknown"},
	{"panel.danger", "command.unknown"},
	// The menu below the line.
	{"menu.selection", "ui.menu.selection"},
	{"menu.selection.text", "ui.menu.selection.text"},
	{"menu.header", "ui.header"},
	{"menu.danger", "command.unknown"},
};

// ===========================================================================
// The panel roles (ADR-0023 section 1).
// ===========================================================================

// ORDERED so that every role's parent comes before it: resolution is one pass.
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
	selection_text,
	marker,
	match,
	number,
	detail,
	selection_extra,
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
	danger,
	count,
};

inline constexpr std::size_t panel_role_count = static_cast<std::size_t>(panel_role::count);

struct panel_role_info {
	std::string_view name;
	panel_role parent;
};

// Names and fallbacks. A role with neither a pen nor a link falls back to its
// parent, so a theme that sets only `panel` is complete.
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
	{"panel.selection.text", panel_role::selection},
	{"panel.marker", panel_role::panel},
	{"panel.match", panel_role::panel},
	{"panel.number", panel_role::panel},
	{"panel.detail", panel_role::panel},
	{"panel.selection.extra", panel_role::detail},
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
	// A name its own text marks as one to take care with (#407).
	{"panel.danger", panel_role::panel},
}};

// ===========================================================================
// The components.
// ===========================================================================

// Whose roles a panel wears. `panel` is the general family; each other one has
// a role per panel role, `<prefix><suffix>`, linked to `panel<suffix>`.
enum class ui_component : std::uint8_t { panel, popup, history, dirs, count };

inline constexpr std::size_t ui_component_count = static_cast<std::size_t>(ui_component::count);

inline constexpr std::array<std::string_view, ui_component_count> ui_component_prefixes{{
	"panel", "popup", "history", "dirs",
}};

namespace theme_roles_detail {

// "panel.border" -> ".border"; "panel" -> "".
[[nodiscard]] constexpr std::string_view role_suffix(std::size_t role) noexcept {
	return panel_roles[role].name.substr(5);
}

inline constexpr std::size_t generated_components = ui_component_count - 1;

inline constexpr std::size_t generated_bytes = [] {
	std::size_t n = 0;
	for (std::size_t c = 1; c < ui_component_count; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r)
			n += ui_component_prefixes[c].size() + role_suffix(r).size();
	return n;
}();

// The generated names' bytes, back to back.
inline constexpr auto generated_name_bytes = [] {
	std::array<char, generated_bytes> out{};
	std::size_t at = 0;
	for (std::size_t c = 1; c < ui_component_count; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r) {
			for (const char ch : ui_component_prefixes[c])
				out[at++] = ch;
			for (const char ch : role_suffix(r))
				out[at++] = ch;
		}
	return out;
}();

[[nodiscard]] constexpr std::string_view generated_name(std::size_t component, std::size_t role) noexcept {
	std::size_t at = 0;
	for (std::size_t c = 1; c < component; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r)
			at += ui_component_prefixes[c].size() + role_suffix(r).size();
	for (std::size_t r = 0; r < role; ++r)
		at += ui_component_prefixes[component].size() + role_suffix(r).size();
	return {generated_name_bytes.data() + at,
	        ui_component_prefixes[component].size() + role_suffix(role).size()};
}

} // namespace theme_roles_detail

// ===========================================================================
// The catalogue.
// ===========================================================================

inline constexpr std::uint16_t no_role_row = 0xFFFFu;

// One built-in role: its name, its own default pen when `own`, else the row it
// links to (`no_role_row` for none: an unthemed name, a panel role that falls
// back to its parent).
struct role_row {
	std::string_view name;
	style pen{};
	bool own = false;
	std::uint16_t link = no_role_row;
	std::string_view adaptive{};
};

inline constexpr std::size_t role_row_count =
	std::size(default_theme) + std::size(default_panel_theme)
	+ [] {
		  // The link-only names that are no panel role and no generated one.
		  std::size_t n = 0;
		  for (const theme_alias& one : default_theme_aliases) {
			  bool panel = false;
			  for (const panel_role_info& role : panel_roles)
				  panel = panel || role.name == one.name;
			  n += panel ? 0 : 1;
		  }
		  return n;
	  }()
	+ panel_role_count + theme_roles_detail::generated_components * panel_role_count;

namespace theme_roles_detail {

inline constexpr std::size_t panel_base = role_row_count - ui_component_count * panel_role_count;

[[nodiscard]] constexpr std::uint16_t find_in(const std::array<role_row, role_row_count>& rows,
                                              std::size_t filled, std::string_view name) noexcept {
	for (std::size_t i = 0; i < filled; ++i)
		if (rows[i].name == name)
			return static_cast<std::uint16_t>(i);
	return no_role_row;
}

} // namespace theme_roles_detail

// The rows: own pens first, then the link-only names, then the panel roles,
// then each component's, in `panel_role` order - so a (component, role) pair
// is a row by arithmetic (`role_row_of`).
inline constexpr std::array<role_row, role_row_count> role_rows = [] {
	using namespace theme_roles_detail;
	std::array<role_row, role_row_count> rows{};
	std::size_t at = 0;
	for (const theme_entry& one : default_theme)
		rows[at++] = role_row{one.name, one.pen, true, no_role_row, one.adaptive};
	for (const theme_entry& one : default_panel_theme)
		rows[at++] = role_row{one.name, one.pen, true, no_role_row, one.adaptive};
	for (const theme_alias& one : default_theme_aliases) {
		bool panel = false;
		for (const panel_role_info& role : panel_roles)
			panel = panel || role.name == one.name;
		if (!panel)
			rows[at++] = role_row{one.name};
	}
	for (std::size_t r = 0; r < panel_role_count; ++r)
		rows[at++] = role_row{panel_roles[r].name};
	for (std::size_t c = 1; c < ui_component_count; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r)
			rows[at++] = role_row{generated_name(c, r)};
	// The links, by row.
	for (const theme_alias& one : default_theme_aliases) {
		role_row& row = rows[find_in(rows, at, one.name)];
		row.link = find_in(rows, at, one.target);
		row.adaptive = one.adaptive;
	}
	for (std::size_t c = 1; c < ui_component_count; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r)
			rows[panel_base + c * panel_role_count + r].link = static_cast<std::uint16_t>(panel_base + r);
	return rows;
}();

// The row of `component`'s role `role`: compile-time arithmetic.
[[nodiscard]] constexpr std::uint16_t role_row_of(ui_component component, panel_role role) noexcept {
	return static_cast<std::uint16_t>(theme_roles_detail::panel_base
	                                  + static_cast<std::size_t>(component) * panel_role_count
	                                  + static_cast<std::size_t>(role));
}

static_assert(role_rows[role_row_of(ui_component::panel, panel_role::border)].name == "panel.border");
static_assert(role_rows[role_row_of(ui_component::popup, panel_role::border)].name == "popup.border");
static_assert(role_rows[role_row_of(ui_component::popup, panel_role::panel)].name == "popup");
static_assert(role_rows[role_row_of(ui_component::dirs, panel_role::scale_5)].name == "dirs.scale.5");

namespace theme_roles_detail {

// Every link names a row, and no chain loops (it would never resolve).
inline constexpr bool links_resolve = [] {
	for (const theme_alias& one : default_theme_aliases) {
		std::size_t found = 0;
		for (const role_row& row : role_rows)
			found += row.name == one.target ? 1 : 0;
		if (found != 1)
			return false;
	}
	for (const role_row& row : role_rows) {
		std::uint16_t at = row.link;
		for (std::size_t hops = 0; at != no_role_row; ++hops) {
			if (hops > role_row_count)
				return false;
			at = role_rows[at].link;
		}
	}
	return true;
}();
static_assert(links_resolve, "a theme link names no role, or a chain of links loops");

// Every name once.
inline constexpr bool names_unique = [] {
	for (std::size_t i = 0; i < role_row_count; ++i)
		for (std::size_t j = i + 1; j < role_row_count; ++j)
			if (role_rows[i].name == role_rows[j].name)
				return false;
	return true;
}();
static_assert(names_unique, "a role name appears twice in the catalogue");

[[nodiscard]] constexpr std::uint64_t fnv1a(std::string_view text) noexcept {
	std::uint64_t h = 0xcbf29ce484222325ULL;
	for (const char c : text) {
		h ^= static_cast<unsigned char>(c);
		h *= 0x100000001b3ULL;
	}
	return h;
}

[[nodiscard]] constexpr std::size_t slot_of(std::uint64_t hash, std::uint64_t seed, unsigned bits) noexcept {
	return static_cast<std::size_t>((hash * seed) >> (64 - bits));
}

struct role_seed {
	std::uint64_t seed = 0;
	unsigned bits = 0;
};

inline constexpr unsigned most_bits = 14;

inline constexpr auto role_hashes = [] {
	std::array<std::uint64_t, role_row_count> out{};
	for (std::size_t i = 0; i < role_row_count; ++i)
		out[i] = fnv1a(role_rows[i].name);
	return out;
}();

// The builtin table's search: splitmix64 seeds, a bounded number per size
// before the table doubles, so the answer is the same on every build.
inline constexpr role_seed role_hash_seed = [] {
	for (unsigned bits = 9; bits <= most_bits; ++bits) {
		std::uint64_t state = 0;
		for (int attempt = 0; attempt < 256; ++attempt) {
			state += 0x9e3779b97f4a7c15ULL;
			std::uint64_t z = state;
			z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
			z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
			const std::uint64_t seed = (z ^ (z >> 31)) | 1;
			std::array<std::uint64_t, (std::size_t{1} << most_bits) / 64> taken{};
			bool perfect = true;
			for (const std::uint64_t hash : role_hashes) {
				const std::size_t slot = slot_of(hash, seed, bits);
				const std::uint64_t bit = std::uint64_t{1} << (slot % 64);
				if ((taken[slot / 64] & bit) != 0) {
					perfect = false;
					break;
				}
				taken[slot / 64] |= bit;
			}
			if (perfect)
				return role_seed{seed, bits};
		}
	}
	return role_seed{};
}();
static_assert(role_hash_seed.seed != 0, "no perfect hash found for the role catalogue");

inline constexpr auto role_slots = [] {
	std::array<std::uint16_t, std::size_t{1} << role_hash_seed.bits> slots{};
	slots.fill(no_role_row);
	for (std::size_t i = 0; i < role_row_count; ++i)
		slots[slot_of(role_hashes[i], role_hash_seed.seed, role_hash_seed.bits)] =
			static_cast<std::uint16_t>(i);
	return slots;
}();

} // namespace theme_roles_detail

// The catalogue row named `name`, or `no_role_row`: one hash, one load, one
// compare.
[[nodiscard]] constexpr std::uint16_t find_role(std::string_view name) noexcept {
	using namespace theme_roles_detail;
	const std::uint16_t row =
		role_slots[slot_of(fnv1a(name), role_hash_seed.seed, role_hash_seed.bits)];
	return row != no_role_row && role_rows[row].name == name ? row : no_role_row;
}

static_assert(find_role("keyword") != no_role_row);
static_assert(role_rows[find_role("popup.kind.command")].name == "popup.kind.command");
static_assert(find_role("rainbow.sparkle") == no_role_row);

// The default pen of a row through its links: its own, else its link's, else
// null (no opinion).
[[nodiscard]] constexpr const style* default_pen_of(std::uint16_t row) noexcept {
	while (row != no_role_row) {
		if (role_rows[row].own)
			return &role_rows[row].pen;
		row = role_rows[row].link;
	}
	return nullptr;
}

static_assert(default_pen_of(find_role("popup.border")) != nullptr
              && default_pen_of(find_role("popup.border"))->attrs == attribute::dim);
static_assert(default_pen_of(find_role("popup"))->bg == color::of_index(8));

} // namespace lesh::leshper
