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
#include "leshper/theme_roles.h"
#include "leshper/theme_spec.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// The default pen for a name, or null when the catalogue has no pen of the
// name's own (an unthemed name, or a role that only links). A perfect-hash
// lookup (`theme_roles.h`), at set time only.
[[nodiscard]] constexpr const role_row* find_default_style(std::string_view name) noexcept {
	const std::uint16_t row = find_role(name);
	return row != no_role_row && role_rows[row].own ? &role_rows[row] : nullptr;
}

// The role `name` links to, or empty when it links nowhere.
[[nodiscard]] constexpr std::string_view find_theme_alias(std::string_view name) noexcept {
	const std::uint16_t row = find_role(name);
	return row != no_role_row && role_rows[row].link != no_role_row ? role_rows[role_rows[row].link].name
	                                                                 : std::string_view{};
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
// so the lookup on the render path is a bounds check and a load.
//
// CALCULATED AND STORED ONCE (#381 follow-up, owner 2026-12-21). Every row
// keeps the pen the paint path reads, `resolved`, computed when an input
// changes - a bind, an unbind, a new name, the terminal's colours or depth -
// by following links and evaluating derived colours (`theme_spec.h`). `over`
// and `knows` index that and nothing else: no link walk, no maths, no branch
// on "is derived". `resolutions` counts the passes, for the test that says a
// keystroke makes none.
//
// A LINK (ADR-0023 B11, blink's `default = true`): a row with no pen of its own
// answers with its link's resolved pen, through any number of links. A pen
// bound on the row wins; `unbind` goes back to the link.
class style_table {
public:
	// Whether this table knows what `id` looks like: a pen of its own or one
	// through its links. False for id 0, LESH_STYLE_NONE.
	[[nodiscard]] bool knows(std::uint32_t id) const noexcept {
		return id != 0 && id < _pens.size() && _pens[id].resolved_known;
	}

	// The pen for `id` OVER `under`: the resolved pen when there is one, and
	// otherwise `under` untouched, so an unknown id degrades to ordinary text.
	[[nodiscard]] style over(std::uint32_t id, style under) const noexcept {
		if (id == 0 || id >= _pens.size())
			return under;
		const entry& one = _pens[id];
		return one.resolved_known ? one.resolved : under;
	}

	// Binds one id to one pen. Its link stays recorded, so `unbind` goes back.
	void bind(std::uint32_t id, style pen) {
		grow(id);
		_pens[id].pen = pen;
		_pens[id].known = true;
		_pens[id].adaptive = false;
		drop_derived(id);
		settle();
	}

	// Binds one id to a THEME SPEC (`theme_spec.h`): a style with derived
	// colours, evaluated now and again whenever their inputs change. False,
	// and nothing changed, for a spec that does not parse.
	bool bind_spec(std::uint32_t id, std::string_view spec) {
		const theme_spec_parse parsed = parse_theme_spec(spec);
		if (!parsed.ok)
			return false;
		grow(id);
		_pens[id].pen = parsed.value;
		_pens[id].known = true;
		_pens[id].adaptive = false;
		if (parsed.fg_expr.empty() && parsed.bg_expr.empty()) {
			drop_derived(id);
		} else {
			if (_pens[id].derived == 0) {
				_derived.emplace_back();
				_pens[id].derived = static_cast<std::uint32_t>(_derived.size());
			}
			derived_spec& one = _derived[_pens[id].derived - 1];
			one.fg.assign(parsed.fg_expr);
			one.bg.assign(parsed.bg_expr);
		}
		settle();
		return true;
	}

	// The inverse, and the row goes back to its link, or to UNKNOWN rather
	// than to black (#216): an id the table does not know leaves the caller's
	// pen as it was. `sync` never revisits an id below `_synced`, so an unbound
	// row stays unbound; the side that took it away puts it back.
	void unbind(std::uint32_t id) noexcept {
		if (id >= _pens.size())
			return;
		_pens[id].pen = style{};
		_pens[id].known = false;
		_pens[id].adaptive = false;
		drop_derived(id);
		settle();
	}

	// Back to the catalogue's default for a catalogue role - its pen or its
	// link, and its adaptive spec - and `unbind` for any other.
	void restore(std::uint32_t id) noexcept {
		if (id >= _pens.size())
			return;
		entry& one = _pens[id];
		if (one.row == no_role_row) {
			unbind(id);
			return;
		}
		const role_row& row = role_rows[one.row];
		one.pen = row.own ? row.pen : style{};
		one.known = row.own;
		one.adaptive = !row.adaptive.empty();
		drop_derived(id);
		settle();
	}

	// Binds every id the registry has interned and this table has not seen
	// yet, through the catalogue (`theme_roles.h`). `names` is the registry's
	// own style vector, whose index IS the id. INCREMENTAL: after the first
	// turn it is a size comparison, which is what keeps the repaint pin in
	// allocation_tests.cpp at zero.
	//
	// A LITERAL PEN IS BOUND TO ITSELF (#310): an id with an empty name is one
	// of `literals`, which the registry keeps sorted by id.
	void sync(const tl::vector<tl::small_string>& names,
	          const tl::vector<literal_pen>& literals = {}) {
		if (_synced >= names.size())
			return;
		const std::size_t from = _synced;
		for (std::size_t id = from; id < names.size(); ++id) {
			grow(static_cast<std::uint32_t>(id));
			entry& row = _pens[id];
			if (id != 0 && names[id].empty()) {
				const literal_pen* const found = find_literal(literals, static_cast<std::uint32_t>(id));
				row.pen = found == nullptr ? style{} : found->pen;
				row.known = found != nullptr;
				continue;
			}
			if (id == 0)
				continue;
			const std::uint16_t at = find_role(names[id]);
			if (at == no_role_row) {
				_plugin_names.emplace_back(names[id]);
				_plugin_ids.push_back(static_cast<std::uint32_t>(id));
				continue;
			}
			if (_row_ids[at] == 0)
				_row_ids[at] = static_cast<std::uint32_t>(id);
			row.row = at;
			row.adaptive = !role_rows[at].adaptive.empty();
			_has_adaptive = _has_adaptive || row.adaptive;
			if (role_rows[at].own) {
				row.pen = role_rows[at].pen;
				row.known = true;
			}
		}
		// The links, once every new name has its row: a target is interned
		// before its role, but a hand-built table need not be.
		for (std::size_t id = from; id < names.size(); ++id) {
			if (id == 0 || names[id].empty())
				continue;
			const std::uint16_t at = find_role(names[id]);
			if (at != no_role_row && role_rows[at].link != no_role_row)
				_pens[id].alias = _row_ids[role_rows[at].link];
		}
		_synced = names.size();
		settle();
	}

	// The terminal's colours and depth: what derived colours are made from and
	// stored as. Re-resolves only when they changed.
	void set_terminal(const terminal_colors& colors) {
		if (colors == _terminal)
			return;
		_terminal = colors;
		if (!_derived.empty() || _has_adaptive)
			settle();
	}
	[[nodiscard]] const terminal_colors& terminal() const noexcept { return _terminal; }
	// A derived colour reads a palette slot (0-15), whose RGB only the
	// terminal's OSC 4 answer gives: the loop asks for the palette then.
	[[nodiscard]] bool wants_palette() const noexcept { return _wants_palette; }
	// Some pen is made from the terminal's colours (a derived colour, or an
	// adaptive one): a light/dark switch changes what it resolves to (#409).
	[[nodiscard]] bool reads_terminal() const noexcept {
		return !_derived.empty() || _has_adaptive;
	}

	// A BATCH holds the resolution until it ends, so the loop's pass over the
	// variables resolves once however many rows it binds.
	void begin_batch() noexcept { ++_batch; }
	void end_batch() {
		if (_batch > 0 && --_batch == 0 && _dirty)
			settle();
	}

	// Bumped by every resolution: a reader that derived something from the
	// table (the panels' pens) re-derives when this moves, and only then.
	[[nodiscard]] std::uint64_t generation() const noexcept { return _generation; }
	[[nodiscard]] std::uint64_t resolutions() const noexcept { return _generation; }

	// The resolved colour of a role by NAME, for `lesh.color.get` and a
	// derivation's reference: interned through the catalogue's perfect hash,
	// else a plugin's name; a catalogue role nobody interned answers its
	// default. False when nothing is known.
	[[nodiscard]] bool role_pen(std::string_view name, style& out) const noexcept {
		const std::uint32_t id = id_of(name);
		if (id != 0) {
			if (!knows(id))
				return false;
			out = _pens[id].resolved;
			return true;
		}
		const std::uint16_t at = find_role(name);
		return at != no_role_row && const_cast<style_table*>(this)->catalogue_pen(at, out);
	}

	void clear() noexcept {
		_pens.clear();
		_derived.clear();
		_plugin_names.clear();
		_plugin_ids.clear();
		_row_ids.fill(0);
		_synced = 0;
		_has_adaptive = false;
	}

	[[nodiscard]] std::size_t size() const noexcept { return _pens.size(); }

private:
	[[nodiscard]] static const literal_pen* find_literal(const tl::vector<literal_pen>& literals,
	                                                    std::uint32_t id) noexcept {
		const auto at = std::lower_bound(literals.begin(), literals.end(), id,
		                                 [](const literal_pen& one, std::uint32_t want) { return one.id < want; });
		return at != literals.end() && at->id == id ? &*at : nullptr;
	}

	[[nodiscard]] std::uint32_t id_of(std::string_view name) const noexcept {
		const std::uint16_t at = find_role(name);
		if (at != no_role_row)
			return _row_ids[at];
		for (std::size_t i = 0; i < _plugin_names.size(); ++i)
			if (std::string_view{_plugin_names[i]} == name)
				return _plugin_ids[i];
		return 0;
	}

	struct entry {
		style pen;
		bool known = false;
		// The row this one links to, answered while no pen of its own is bound.
		std::uint32_t alias = 0;
		// Index + 1 into `_derived`, 0 for a pen with no derived colour.
		std::uint32_t derived = 0;
		// What the paint path reads.
		style resolved;
		bool resolved_known = false;
		// The resolution pass's mark: 0 not yet, 1 in progress, 2 done.
		std::uint8_t mark = 0;
		// The catalogue row (`theme_roles.h`) this id names, and whether its
		// adaptive spec still applies: true until someone sets the role.
		bool adaptive = false;
		std::uint16_t row = no_role_row;
	};

	struct derived_spec {
		tl::small_string fg;
		tl::small_string bg;
	};

	void drop_derived(std::uint32_t id) noexcept {
		if (id < _pens.size() && _pens[id].derived != 0) {
			_derived[_pens[id].derived - 1].fg.clear();
			_derived[_pens[id].derived - 1].bg.clear();
		}
	}

	void grow(std::uint32_t id) {
		if (id >= _pens.size())
			_pens.resize(static_cast<std::size_t>(id) + 1);
	}

	// THE ONE RESOLUTION PASS: every row's paint-time pen, from its own pen and
	// derived colours or through its links. A row reached again while it is in
	// progress is a cycle, and answers "unknown" to the reference that closed
	// it, so a derived colour in a cycle keeps its fallback.
	void settle() {
		if (_batch > 0) {
			_dirty = true;
			return;
		}
		_dirty = false;
		++_generation;
		for (entry& one : _pens)
			one.mark = 0;
		for (std::size_t id = 1; id < _pens.size(); ++id)
			resolve(static_cast<std::uint32_t>(id));
		// WHETHER THE TERMINAL'S PALETTE IS NEEDED, answered here with the
		// rest, so the loop's question is a load.
		_wants_palette = false;
		const auto lookup = [this](std::string_view role, bool background, color& out) {
			return reference(role, background, out);
		};
		for (std::size_t id = 1; id < _pens.size() && !_wants_palette; ++id) {
			const entry& one = _pens[id];
			if (!one.known || one.derived == 0)
				continue;
			const derived_spec& spec = _derived[one.derived - 1];
			_wants_palette = reads_palette(spec.fg, lookup) || reads_palette(spec.bg, lookup);
		}
	}

	void resolve(std::uint32_t id) {
		entry& one = _pens[id];
		if (one.mark != 0)
			return;
		one.mark = 1;
		if (one.adaptive && adaptive_pen(one.row, one.resolved)) {
			one.resolved_known = true;
		} else if (one.known) {
			style pen = one.pen;
			if (one.derived != 0) {
				const derived_spec& spec = _derived[one.derived - 1];
				const auto lookup = [this](std::string_view role, bool background, color& out) {
					return reference(role, background, out);
				};
				rgb value;
				if (!spec.fg.empty() && eval_color_expr(spec.fg, _terminal, lookup, value))
					pen.fg = stored_color(value, _terminal);
				if (!spec.bg.empty() && eval_color_expr(spec.bg, _terminal, lookup, value))
					pen.bg = stored_color(value, _terminal);
			}
			one.resolved = pen;
			one.resolved_known = true;
		} else if (one.alias != 0 && one.alias < _pens.size() && one.alias != id) {
			resolve(one.alias);
			const entry& target = _pens[one.alias];
			one.resolved = target.resolved;
			one.resolved_known = target.mark == 2 && target.resolved_known;
		} else {
			one.resolved = style{};
			one.resolved_known = false;
		}
		one.mark = 2;
	}

	bool reference(std::string_view role, bool background, color& out) {
		const std::uint32_t id = id_of(role);
		style pen;
		if (id != 0 && id < _pens.size()) {
			resolve(id);
			const entry& target = _pens[id];
			if (target.mark != 2 || !target.resolved_known)
				return false;
			pen = target.resolved;
		} else {
			const std::uint16_t at = find_role(role);
			if (at == no_role_row || !catalogue_pen(at, pen))
				return false;
		}
		out = background ? pen.bg : pen.fg;
		return true;
	}

	// The adaptive defaults apply on a truecolor terminal that answered both
	// of its colours; anywhere else the palette pens are the look.
	[[nodiscard]] bool adaptive_ready() const noexcept {
		return _terminal.truecolor && _terminal.fg_known && _terminal.bg_known;
	}

	// Catalogue row `row`'s adaptive spec evaluated into `out`: false when it
	// has none, the terminal is not ready, or a colour it reads is unknown -
	// all or nothing, so a half-adapted pen never shows.
	bool adaptive_pen(std::uint16_t row, style& out) {
		if (row == no_role_row || role_rows[row].adaptive.empty() || !adaptive_ready()
		    || _adaptive_depth > 8)
			return false;
		const theme_spec_parse parsed = parse_theme_spec(role_rows[row].adaptive);
		if (!parsed.ok)
			return false;
		++_adaptive_depth;
		const auto lookup = [this](std::string_view role, bool background, color& value) {
			return reference(role, background, value);
		};
		style pen = parsed.value;
		rgb value;
		bool good = true;
		if (!parsed.fg_expr.empty()) {
			good = eval_color_expr(parsed.fg_expr, _terminal, lookup, value);
			pen.fg = stored_color(value, _terminal);
		}
		if (good && !parsed.bg_expr.empty()) {
			good = eval_color_expr(parsed.bg_expr, _terminal, lookup, value);
			pen.bg = stored_color(value, _terminal);
		}
		--_adaptive_depth;
		if (good)
			out = pen;
		return good;
	}

	// A catalogue role nobody interned, as its default resolves: the adaptive
	// spec when it applies, its own pen, or its link's.
	bool catalogue_pen(std::uint16_t row, style& out) {
		for (std::size_t hops = 0; row != no_role_row && hops <= role_row_count; ++hops) {
			if (adaptive_pen(row, out))
				return true;
			if (role_rows[row].own) {
				out = role_rows[row].pen;
				return true;
			}
			row = role_rows[row].link;
		}
		return false;
	}

	tl::vector<entry> _pens;
	tl::vector<derived_spec> _derived;
	bool _wants_palette = false;
	// The interned id of each catalogue row, 0 for one never interned: a
	// reference by name is the perfect hash and one load.
	std::array<std::uint32_t, role_row_count> _row_ids{};
	// The names outside the catalogue (a plugin's), for references by name.
	tl::vector<tl::small_string> _plugin_names;
	tl::vector<std::uint32_t> _plugin_ids;
	terminal_colors _terminal{};
	// Whether any interned row has an adaptive spec: the terminal's colours
	// changing re-resolves then.
	bool _has_adaptive = false;
	std::uint32_t _adaptive_depth = 0;
	std::size_t _synced = 0;
	std::uint64_t _generation = 0;
	std::uint32_t _batch = 0;
	bool _dirty = false;
};

} // namespace lesh::leshper
