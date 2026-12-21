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

#include <cstdint>
#include <string_view>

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

struct completion_settings {
	complete_case match_case = complete_case::smart;
	// When nothing STARTS with the typed text: names that contain it, and when
	// none do, names that contain its letters in order (fish's fallback order).
	bool fuzzy = true;
	complete_menu menu = complete_menu::select;
	complete_colors colors = complete_colors::ls;
	// The popup opens with its first row highlighted (nvim-cmp `select`).
	bool preselect = true;
	complete_enter enter = complete_enter::moved;
	// A header row per kind (commands, builtins, directories, files ...),
	// zsh's `group-name ''` with a `format`.
	bool groups = false;
	// Directories before everything else, zsh's `list-dirs-first`.
	bool dirs_first = false;

	friend bool operator==(const completion_settings&, const completion_settings&) noexcept = default;
};

// What one setting write answers.
enum class setting_status : std::uint8_t {
	ok,
	unknown_name,
	bad_value,
};

// The settings' names, in the order `lesh.complete` documents them.
inline constexpr std::string_view completion_setting_names[] = {
	"case", "fuzzy", "menu", "colors", "groups", "dirs_first", "preselect", "enter",
};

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
	if (name == "fuzzy")
		return boolean(into.fuzzy);
	if (name == "groups")
		return boolean(into.groups);
	if (name == "dirs_first")
		return boolean(into.dirs_first);
	if (name == "preselect")
		return boolean(into.preselect);
	return setting_status::unknown_name;
}

// The value `name` holds, spelled as `set_completion_setting` takes it; empty
// for an unknown name.
[[nodiscard]] constexpr std::string_view completion_setting(const completion_settings& from,
                                                            std::string_view name) noexcept {
	const auto boolean = [](bool on) { return on ? std::string_view{"true"} : std::string_view{"false"}; };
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
	if (name == "fuzzy")
		return boolean(from.fuzzy);
	if (name == "groups")
		return boolean(from.groups);
	if (name == "dirs_first")
		return boolean(from.dirs_first);
	if (name == "preselect")
		return boolean(from.preselect);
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
	if (name == "fuzzy" || name == "groups" || name == "dirs_first" || name == "preselect")
		return "true or false";
	return {};
}

} // namespace lesh::leshper
