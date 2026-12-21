#pragma once

// THE CHROME SETTINGS (#381 follow-up, Neovim's `winborder` plus a component's
// own `border`): what every floating UI's frame looks like, as ONE VARIABLE PER
// SCOPE, the way `LESH_COLOR_<ROLE>` is one variable per role:
//
//   LESH_UI_CHROME        every floating UI (Neovim's `winborder`)
//   LESH_POPUP_CHROME     the completion popup
//   LESH_HISTORY_CHROME   the history panel
//   LESH_DIRS_CHROME      the directories panel
//
// A value is space-separated `key=value` words, every key optional:
//
//   border=none|single|rounded|double|heavy|<tl>,<t>,<tr>,<l>,<r>,<bl>,<b>,<br>
//   padding=<n>|<top>,<right>,<bottom>,<left>       0-9 cells each
//   shadow=on|off
//   marker=<glyph>                                  `marker=` is none
//   track=<glyph>  thumb=<glyph>                    the scrollbar's glyphs
//   title_align=left|center|right  footer_align=left|center|right
//
// A glyph is at most 16 bytes with no space or control byte. `lesh.ui{...}`,
// `lesh.complete{ popup = { chrome = {...} } }` and the panels' `chrome` key
// compile their table to this text and write the variable, so a `.leshrc` and
// an `init.lua` say the same thing through one parser.
//
// WHEN IT IS READ: the loop compares the variable's bytes with the last ones it
// parsed, and parses only on a change. The chrome a paint reads is the result.

#include "leshper/panel.h"

#include <array>
#include <cstddef>
#include <string_view>

namespace lesh::leshper {

// The scopes, in `ui_component` order: `panel` is the global one.
inline constexpr std::array<std::string_view, ui_component_count> chrome_variables{{
	"LESH_UI_CHROME", "LESH_POPUP_CHROME", "LESH_HISTORY_CHROME", "LESH_DIRS_CHROME",
}};

// Where a value went wrong: the byte offset of the word and a short reason.
struct chrome_parse_error {
	std::size_t at = 0;
	std::string_view why;
};

// Validates `text` without keeping anything. True when it parses.
[[nodiscard]] bool check_chrome_setting(std::string_view text, chrome_parse_error* error = nullptr) noexcept;

// One scope's setting: the override it makes and the glyph bytes its views
// point into. NOT COPYABLE, because the views point into this object.
class chrome_setting {
public:
	chrome_setting() = default;
	chrome_setting(const chrome_setting&) = delete;
	chrome_setting& operator=(const chrome_setting&) = delete;

	// Parses `text` into the override; false, and nothing changed, when it
	// does not parse. Empty is no override.
	bool assign(std::string_view text) noexcept;
	void clear() noexcept { _over = {}; }

	[[nodiscard]] const panel_chrome_override& over() const noexcept { return _over; }

private:
	panel_chrome_override _over{};
	// The glyph bytes: eight border glyphs, the marker, the track, the thumb.
	static constexpr std::size_t glyph_slots = 11;
	static constexpr std::size_t glyph_bytes = 16;
	std::array<std::array<char, glyph_bytes>, glyph_slots> _bytes{};
};

// THE POPUP'S DEFAULT (owner, 2026-12-21: nvim-cmp's look): a rounded border
// and one cell of padding left and right. The popup component's default
// override, under the user's `LESH_POPUP_CHROME`; the global default stays no
// border, as Neovim's `winborder` does.
[[nodiscard]] const panel_chrome_override& default_component_chrome(ui_component component) noexcept;

// A component's chrome, each layer over the one before: the base, the
// component's default, the user's global setting, the user's setting for the
// component. The user's `border=double` in `LESH_UI_CHROME` reaches the popup
// too, as Neovim's `winborder` reaches a float whose border is left unset; the
// popup's rounded default is what it wears when the user said nothing.
[[nodiscard]] panel_chrome component_chrome(const panel_chrome& base, ui_component component,
                                            const panel_chrome_override& global,
                                            const panel_chrome_override& user) noexcept;

} // namespace lesh::leshper
