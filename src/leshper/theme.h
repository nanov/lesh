#pragma once

// What an interned semantic style id LOOKS like (#93, #124, #141, F-21).
//
// #124 fixed a VOCABULARY and refused to name a colour: `command.builtin` says
// what a span MEANS, and the theme decides what it looks like. This file is the
// smallest thing that can be a theme - a table from name to pen, and a lookup
// from the interned id to the pen - so that the trail from a reactor's emit to a
// coloured cell is complete. It is deliberately NOT the theme system: #101 owns
// configuration, no ticket has decided a user-facing theme table, and what is
// here is the DEFAULT that a real one replaces by replacing one array.
//
// AND STAGE 2 ARRIVED WITHOUT MOVING THIS LINE (#216). The user's overrides are
// shell variables - `LESH_COLOR_KEYWORD=blue`, read live through the host's
// `shell_knowledge` - and a variable name is shell vocabulary, which `lesh_leshper`
// (substrate and nothing else) cannot say. So the configuration lives in the
// loop, one derived name per interned id, and everything it needs from this file
// is `find_default_style` to know what it is overriding and `bind`/`unbind` to
// say so. The default table below is still the default and still the whole of
// what leshper decides.
//
// WHY ITS OWN HEADER, and not `registry.{h,cpp}` beside the interning. The
// interning is an ABI service - a binding asks for an id by name and the
// registry hands one back - and it lives in a header that drags `abi.h`,
// `effect.h`, `host.h` and the three handle definitions with it.
// `layout.cpp` must not include that: layout produces a surface and the blitter
// consumes one, and they are siblings over `surface.h` rather than a stack.
// This is the same shape and the same argument `sgr.h` was given in #131 - a
// header between the rings, depending on `surface.h` for the `style` vocabulary
// and on nothing else - and it keeps the one file that must read as geometry
// from also being the file that knows what green is.
//
// INDEXED, AND RESOLVED NOWHERE HERE (#97, #215). The pens below are palette
// indices, not truecolor: an indexed colour names a slot in the user's palette,
// which the user may have redefined, and resolving it to RGB here would be
// substituting our guess for their choice (`surface.h`'s `color_kind::indexed`
// says the same thing about the type this table returns). Naming slot 2 as
// "the shell would run this" means the DEFAULT theme inherits whatever the
// user already made green in their terminal config, for free - the same trade
// zsh-syntax-highlighting and fish make, and the reason `suggestion` below
// lands on slot 8: zsh-autosuggestions' `fg=8` and fish's `brblack`. #97's
// other half still stands: a *configured* theme (stage 2, not this ticket) may
// still author `color::of_rgb(...)`, because a theme author picking an exact
// colour is a different act from a default naming a role, and `blit.cpp` still
// owns the 256-colour downmap for that truecolor case, and owns it exactly
// once.
//
// AN ID THIS TABLE DOES NOT KNOW IS NOT AN ERROR AND IS NOT BLACK. It leaves the
// pen it was asked to paint over exactly as it was - see `over` - so a plugin
// that interns `rainbow.sparkle` and emits it gets ordinary text rather than the
// terminal's default colour substituted for the caller's. That is the same
// degradation `lesh_emit_virtual_text_styled` already promises for an id nobody
// interned.

#include "leshper/surface.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// One row of the default theme.
struct theme_entry {
	std::string_view name;
	style pen;
};

// The default mapping, and it is MINIMAL on purpose.
//
// #124's vocabulary is sixteen names plus #133's `suggestion`, and this table
// collapses several of them onto one pen: the four "the shell would run this"
// kinds are all green, the three string kinds are all yellow, the four expansion
// kinds are all cyan. That is not the table being unfinished - it is the table
// declining to invent a palette. The names stay distinct because they MEAN
// distinct things and a theme that wants a different green for an alias changes
// one row; a default that shipped seventeen colours would be a design nobody
// chose being hard to undo.
//
// Legibility is delegated, not applied: every pen names a palette slot and
// leaves what that slot LOOKS like to the user's terminal theme, which is the
// user's own legibility choice, already made, for every other program they
// run in that terminal. That is the same trade zsh and fish made picking
// indices over fixed RGB, and no pen sets a background.
inline constexpr theme_entry default_theme[] = {
	// The shell would run it.
	{"command.path", style{color::of_index(2)}},
	{"command.builtin", style{color::of_index(2)}},
	{"command.function", style{color::of_index(2)}},
	{"command.alias", style{color::of_index(2)}},
	// It would not.
	{"command.unknown", style{color::of_index(1)}},

	// Its own slot rather than yellow's (3, strings) or green's (2, commands):
	// zsh's yellow keyword would collide with a string, and #124 drew that
	// vocabulary line on purpose.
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

	// The one row that is not a colour alone. An error and an unknown command
	// are both red, and they are not the same statement: the undercurl is what
	// separates "the shell cannot parse this" from "the shell cannot find this",
	// and #97 made it the one opportunistic attribute precisely so a terminal
	// without it degrades to a plain underline rather than to nothing.
	{"error.syntax",
	 style{color::of_index(1), color::of_default(), attribute::undercurl}},

	// #133's, and the only one whose job is to be UNOBTRUSIVE: a suggestion the
	// user has not accepted must not read as text they typed. Slot 8 is the
	// same choice zsh-autosuggestions (`fg=8`) and fish (`brblack`) made.
	{"suggestion", style{color::of_index(8)}},

	// #270's overlay box: the TEXT's pen, and the terminal's default, so the
	// box reads like ordinary output. The border is this pen dimmed, derived in
	// layout.cpp rather than given a row of its own, so recolouring the box
	// (`LESH_COLOR_OVERLAY`) recolours its frame to match.
	{"overlay", style{}},
};

// THE PANEL ROLES THAT ARE NOT A COLOUR OF SOME OTHER ROLE (ADR-0023 B11), and
// the path roles the panel's file kinds alias. A table of their own rather than
// rows of `default_theme`, because two of them break that table's rule on
// purpose: `panel` is the one default with a BACKGROUND (palette 8, the slot
// every scheme makes a grey off its background), and `panel.selection` and
// `panel.match` are attributes with no colour at all - the two pens that
// survive `NO_COLOR`.
//
// THE PATH ROLES (owner, amending B11): a file kind's colour is the theme's
// `path.*`, NOT `LS_COLORS`. `LS_COLORS` is the opt-in (`colors = "ls"`), and
// the pager's `colors` default is unchanged by this table: these rows name
// what a panel's kind column wears, and nothing reads them for a typed path
// yet. ls's own defaults, as palette slots: `di=01;34`, `ex=01;32`,
// `ln=01;36`, and a plain file in the terminal's own colour.
inline constexpr theme_entry default_panel_theme[] = {
	{"panel", style{color::of_default(), color::of_index(8)}},
	{"panel.selection", style{color::of_default(), color::of_default(), attribute::reverse}},
	// THE QUIET TEXT ON THE PANEL: the default foreground, dimmed. Not an
	// alias of `comment`, which is palette 8 - the panel's own background -
	// and so drew it invisible (#381, the gap steps 1-2 shipped with). Dim is
	// an attribute, so it reads wherever the background does and survives
	// `NO_COLOR`, as the selection and the match do.
	{"panel.border", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.detail", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.hint", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.number", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.header", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.footer", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.scrollbar", style{color::of_default(), color::of_default(), attribute::dim}},
	{"panel.match",
	 style{color::of_default(), color::of_default(), attribute::bold | attribute::underline}},
	{"path.directory", style{color::of_index(4), color::of_default(), attribute::bold}},
	{"path.file", style{}},
	{"path.executable", style{color::of_index(2), color::of_default(), attribute::bold}},
	{"path.link", style{color::of_index(6), color::of_default(), attribute::bold}},
};

// A PANEL ROLE THAT MEANS SOMETHING LESH ALREADY THEMES IS AN ALIAS of that
// role, not a pen of its own (ADR-0023 B11), so a user theme that recolours
// `keyword` recolours the option kind and the mode label with it. `style_table::sync` resolves
// the alias by name; an explicit pen for the role (`LESH_COLOR_PANEL_BORDER`,
// `lesh.theme.set`) wins over it, and unbinding that pen goes back to the alias.
struct theme_alias {
	std::string_view name;
	std::string_view target;
};

inline constexpr theme_alias default_theme_aliases[] = {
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
};

// The default pen for a semantic name, or null when this table has no opinion.
[[nodiscard]] constexpr const theme_entry* find_default_style(std::string_view name) noexcept {
	for (const theme_entry& one : default_theme) {
		if (one.name == name)
			return &one;
	}
	for (const theme_entry& one : default_panel_theme) {
		if (one.name == name)
			return &one;
	}
	return nullptr;
}

// The role `name` is an alias of, or empty when it is no alias.
[[nodiscard]] constexpr std::string_view find_theme_alias(std::string_view name) noexcept {
	for (const theme_alias& one : default_theme_aliases) {
		if (one.name == name)
			return one.target;
	}
	return {};
}

// ===========================================================================
// THE KIND GLYPHS (#381, owner 2026-12-21): what marks a row's kind - a
// command, a file, a directory, an option, a branch - wherever a row has one:
// the completion popup, the menu below the line, the history and directory
// panels, `ls`, the prompt. ONE TABLE FOR THE SHELL, owned by the theme next
// to the pens, so a user who picks Nerd Font icons picks them once.
//
// A PRESET plus PER-KIND OVERRIDES. `letters` is the default (`c`, `f`, `d`
// ...); `nerd` is Nerd Font icons. An override replaces one kind's glyph and
// keeps the rest. EVERY GLYPH HAS AN ASCII FALLBACK: a preset's is its letter,
// and an override that is not plain ASCII falls back to the letter too, so a
// terminal in the ASCII glyph set never draws a byte it cannot show.
// ===========================================================================

// A glyph and its ASCII fallback (ADR-0023: every glyph is a pair).
struct glyph_pair {
	std::string_view unicode;
	std::string_view ascii;

	[[nodiscard]] constexpr std::string_view pick(bool use_ascii) const noexcept {
		return use_ascii ? ascii : unicode;
	}

	friend constexpr bool operator==(const glyph_pair&, const glyph_pair&) noexcept = default;
};

// What a row is, for its kind marker. Appended to, never reordered: the
// panels' rows carry it as a byte.
enum class item_kind : std::uint8_t {
	none,
	command,
	file,
	directory,
	executable,
	symlink,
	option,
	variable,
	branch,
	count,
};

inline constexpr std::size_t item_kind_count = static_cast<std::size_t>(item_kind::count);

// The kinds' names, as `lesh.theme.kinds{}` and the `panel.kind.<kind>` roles
// spell them. `none` has no name and no glyph.
inline constexpr std::array<std::string_view, item_kind_count> item_kind_names{{
	"", "command", "file", "directory", "executable", "symlink", "option", "variable", "branch",
}};

// A kind by name; the short spellings `dir`, `exec` and `link` too. `none`
// when nothing matches.
[[nodiscard]] constexpr item_kind item_kind_named(std::string_view name) noexcept {
	if (name == "dir")
		return item_kind::directory;
	if (name == "exec")
		return item_kind::executable;
	if (name == "link")
		return item_kind::symlink;
	for (std::size_t k = 1; k < item_kind_count; ++k)
		if (item_kind_names[k] == name)
			return static_cast<item_kind>(k);
	return item_kind::none;
}

enum class kind_preset : std::uint8_t { letters, nerd };

// The presets. The letters are B4's; the icons are Nerd Font code points in
// the Basic Multilingual Plane's private use area, one cell wide in every
// Nerd Font, each with its letter as the ASCII fallback.
inline constexpr std::array<glyph_pair, item_kind_count> kind_letters{{
	{"", ""},
	{"c", "c"},
	{"f", "f"},
	{"d", "d"},
	{"x", "x"},
	{"l", "l"},
	{"o", "o"},
	{"v", "v"},
	{"b", "b"},
}};
inline constexpr std::array<glyph_pair, item_kind_count> kind_nerd{{
	{"", ""},
	{"\xef\x84\xa0", "c"},   // U+F120 terminal
	{"\xef\x85\x9b", "f"},   // U+F15B file
	{"\xef\x81\xbb", "d"},   // U+F07B folder
	{"\xef\x80\x93", "x"},   // U+F013 gear
	{"\xef\x83\x81", "l"},   // U+F0C1 link
	{"\xef\x87\x9e", "o"},   // U+F1DE sliders
	{"\xee\xaa\x88", "v"},   // U+EA88 symbol-variable
	{"\xee\x82\xa0", "b"},   // U+E0A0 branch
}};

// The most bytes one override holds: a cluster of a few code points.
inline constexpr std::size_t kind_glyph_most_bytes = 16;

// Whether `glyph` may be a kind's: at most `kind_glyph_most_bytes`, and no
// control byte (it is drawn into one row).
[[nodiscard]] constexpr bool kind_glyph_ok(std::string_view glyph) noexcept {
	if (glyph.size() > kind_glyph_most_bytes)
		return false;
	for (const char c : glyph)
		if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
			return false;
	return true;
}

// The table: the preset, and the kinds the user overrode. Config time writes
// it (`lesh_theme_kind_set`); a paint reads `glyph` and allocates nothing.
struct kind_glyphs {
	kind_preset preset = kind_preset::letters;
	std::array<tl::small_string, item_kind_count> own{};

	[[nodiscard]] glyph_pair glyph(item_kind kind) const noexcept {
		const auto k = static_cast<std::size_t>(kind) < item_kind_count ? static_cast<std::size_t>(kind) : 0;
		const glyph_pair& base = preset == kind_preset::nerd ? kind_nerd[k] : kind_letters[k];
		const std::string_view mine = own[k];
		if (mine.empty())
			return base;
		bool plain = true;
		for (const char c : mine)
			plain = plain && static_cast<unsigned char>(c) < 0x80;
		return glyph_pair{mine, plain ? mine : kind_letters[k].ascii};
	}
};

// The letters with nothing overridden: what a reader with no table draws.
[[nodiscard]] inline const kind_glyphs& default_kind_glyphs() noexcept {
	static const kind_glyphs made{};
	return made;
}

// A LITERAL PEN (#310): an id the registry minted for a colour rather than a
// name, through `lesh_style_intern_pen`. Its row in the registry's name vector
// is empty, which no name can be, and its pen is kept here. The registry
// appends them in id order, so a vector of them is sorted by id.
//
// NO THEME RECOLOURS ONE. The theme maps semantic names to pens; a literal pen
// has no name to map, and a plugin that asked for cyan asked for cyan.
struct literal_pen {
	std::uint32_t id = 0;
	style pen;
};

// The most literal pens one registry interns. A configuration has tens of
// them - one per distinct `lesh.styles` value its reactors emit - and the
// table is searched linearly on intern, which only a cache miss reaches.
inline constexpr std::size_t kMaxLiteralPens = 256;

// The interned id, resolved.
//
// A VECTOR INDEXED BY ID and not a map, because the id IS an index: the registry
// interns by appending to a vector and hands back the position (registry.cpp),
// so the lookup on the render path is a bounds check and a load. Nothing here
// keeps the names - `sync` reads them once, when a new one appears, and the
// render walk never sees a string.
class style_table {
public:
	// Whether this table knows what `id` looks like. False for id 0, which is
	// abi.h's LESH_STYLE_NONE and is never a name, and false for an id that was
	// interned under a name the theme has no row for.
	//
	// AN ALIAS (ADR-0023 B11) IS KNOWN WHILE ITS TARGET IS: an id with no pen of
	// its own answers through the role it aliases. One level deep by
	// construction - no alias names another alias.
	[[nodiscard]] bool knows(std::uint32_t id) const noexcept {
		if (id == 0 || id >= _pens.size())
			return false;
		const entry& one = _pens[id];
		return one.known || (one.alias != 0 && one.alias < _pens.size() && _pens[one.alias].known);
	}

	// The pen for `id` OVER `under`: the theme's pen when it has one, and
	// otherwise `under` untouched. The whole reason a caller passes what it was
	// going to paint in - an unknown id degrades to ordinary text rather than to
	// the terminal's default colour.
	[[nodiscard]] style over(std::uint32_t id, style under) const noexcept {
		if (id == 0 || id >= _pens.size())
			return under;
		const entry& one = _pens[id];
		if (one.known)
			return one.pen;
		if (one.alias != 0 && one.alias < _pens.size() && _pens[one.alias].known)
			return _pens[one.alias].pen;
		return under;
	}

	// Binds one id to one pen. The seam a real theme arrives at: a configured
	// table calls this instead of `sync`, and nothing else in leshper changes.
	// An alias stays recorded under the pen, so an `unbind` goes back to it.
	void bind(std::uint32_t id, style pen) {
		grow(id);
		_pens[id].pen = pen;
		_pens[id].known = true;
	}

	// The inverse, and the row goes back to UNKNOWN rather than to black (#216).
	//
	// `bind`'s opposite is not "bind the default pen" - a name the default table
	// has no row for has no default pen, and the honest state for it is the one
	// the file header describes: an id this table does not know leaves the pen it
	// was asked to paint over exactly as it was. `unset LESH_COLOR_RAINBOW_SPARKLE`
	// has to be able to get back to that, and only this can say it.
	//
	// IT DOES NOT UNDO `sync`, deliberately. `sync` never revisits an id below
	// `_synced`, so an unbound row stays unbound however many times the render
	// path re-syncs - which is correct, because the side that took the row away is
	// the side that owns putting it back. In this tree that side is the loop's
	// variable overlay, which holds each id's default beside the derived name and
	// re-binds it when the override goes away.
	//
	// An id past the end was never bound and needs no row minted to say so.
	void unbind(std::uint32_t id) noexcept {
		if (id < _pens.size())
			_pens[id] = entry{style{}, false, _pens[id].alias};
	}

	// Binds every id the registry has interned and this table has not seen yet,
	// through the default table above. `names` is the registry's own style
	// vector, whose index IS the id.
	//
	// INCREMENTAL, because the render path calls it: after the first turn it is
	// a size comparison, and a binding that interns a new name mid-session
	// costs exactly the new names. That is what keeps the repaint pin in
	// allocation_tests.cpp - zero per warm repaint since #293 - true with a
	// theme in it.
	//
	// A LITERAL PEN IS BOUND TO ITSELF (#310): an id with an empty name is one
	// of `literals`, which the registry keeps sorted by id, and its row is the
	// pen it was interned with.
	void sync(const tl::vector<tl::small_string>& names,
	          const tl::vector<literal_pen>& literals = {}) {
		for (std::size_t id = _synced; id < names.size(); ++id) {
			grow(static_cast<std::uint32_t>(id));
			if (id != 0 && names[id].empty()) {
				const literal_pen* const found = find_literal(literals, static_cast<std::uint32_t>(id));
				_pens[id] = entry{found == nullptr ? style{} : found->pen, found != nullptr};
				continue;
			}
			const theme_entry* found = find_default_style(names[id]);
			_pens[id] = entry{found == nullptr ? style{} : found->pen, found != nullptr,
			                  found == nullptr ? alias_id(names, names[id]) : 0u};
		}
		_synced = names.size();
	}

	void clear() noexcept {
		_pens.clear();
		_synced = 0;
	}

	[[nodiscard]] std::size_t size() const noexcept { return _pens.size(); }

private:
	[[nodiscard]] static const literal_pen* find_literal(const tl::vector<literal_pen>& literals,
	                                                    std::uint32_t id) noexcept {
		const auto at = std::lower_bound(literals.begin(), literals.end(), id,
		                                 [](const literal_pen& one, std::uint32_t want) { return one.id < want; });
		return at != literals.end() && at->id == id ? &*at : nullptr;
	}

	// The id of the role `name` aliases, or 0. The registry interns an alias's
	// target before the alias (`lesh_style_intern`), so a target is always
	// below it in `names`; a hand-built table without it gets no alias, which
	// is the ordinary unknown id.
	[[nodiscard]] static std::uint32_t alias_id(const tl::vector<tl::small_string>& names,
	                                            std::string_view name) noexcept {
		const std::string_view target = find_theme_alias(name);
		if (target.empty())
			return 0;
		for (std::size_t id = 1; id < names.size(); ++id) {
			if (std::string_view{names[id]} == target)
				return static_cast<std::uint32_t>(id);
		}
		return 0;
	}

	struct entry {
		style pen;
		bool known = false;
		// The role this one aliases (ADR-0023 B11), answered while no pen of
		// its own is bound. 0 is none.
		std::uint32_t alias = 0;
	};

	void grow(std::uint32_t id) {
		if (id >= _pens.size())
			_pens.resize(static_cast<std::size_t>(id) + 1);
	}

	tl::vector<entry> _pens;
	std::size_t _synced = 0;
};

} // namespace lesh::leshper
