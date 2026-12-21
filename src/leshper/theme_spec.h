#pragma once

// A THEME SPEC: the style grammar (`style_grammar.h`) plus DERIVED COLOURS, the
// one grammar `LESH_COLOR_<ROLE>` values and `lesh.theme.set` share (#381
// follow-up). Lua's table form compiles to this text, so both doors have one
// parser and one validator.
//
//   spec    := item ('.' item)*            as style_grammar, dots inside ( ) kept
//   item    := colour | colour? '+' colour | modifier
//   colour  := a style_grammar colour | call
//   call    := ('darken'|'lighten'|'saturate'|'desaturate') '(' source ',' amount ')'
//            | 'elevate' '(' source ',' ['-'] amount ')'
//            | ('mix'|'alpha') '(' source ',' source ',' amount ')'
//   source  := 'fg' | 'bg'                 the terminal's own colours
//            | <role> '.fg' | <role> '.bg' another role's resolved colour
//            | a style_grammar colour | call
//   amount  := digits ['.' digits] ['%']   0..1, or 0..100 with '%'
//
// `+darken(bg,0.06)` is a background six points darker than the terminal's;
// `+8.+lighten(bg,6%)` is palette 8 until the terminal's background is known,
// then that lightened: A DERIVED COLOUR THAT CANNOT BE EVALUATED YET LEAVES
// THE COLOUR THE ITEMS BEFORE IT SET, which is the last-colour-wins rule read
// as a fallback. `mix(a,b,t)` is OKLab interpolation, `alpha(fg,bg,t)` fg at
// opacity t over bg, `elevate(bg,0.06)` six points away from the background
// on a dark or a light terminal alike and `elevate(bg,-0.06)` six points
// into it (`color_math.h`).
//
// WHEN IT IS EVALUATED: when the theme changes (`style_table::bind_spec`,
// `set_terminal`), never at paint. The paint path reads the stored pen.

#include "leshper/color_math.h"
#include "leshper/surface.h"
#include "leshtl/function_ref.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

struct theme_spec_parse {
	style value{};
	bool ok = false;
	std::size_t error_at = 0;
	// The derived halves, views into the spec; empty for a plain colour.
	std::string_view fg_expr;
	std::string_view bg_expr;
};

// Parses and validates `spec`: the syntax of every call, every amount in
// range. Role references are not looked up (a plugin's role may come later).
[[nodiscard]] theme_spec_parse parse_theme_spec(std::string_view spec) noexcept;

// Calls `visit(role)` for every `<role>.fg` / `<role>.bg` source in `expr`.
void for_each_color_reference(std::string_view expr, tl::function_ref<void(std::string_view)> visit);

// What the terminal told us about its colours (OSC 10, 11 and 4), and what it
// can draw. Unknown until a reply arrives.
struct terminal_colors {
	bool fg_known = false;
	bool bg_known = false;
	rgb fg{};
	rgb bg{};
	// Bit n: palette slot n's colour is known.
	std::uint16_t ansi_known = 0;
	std::array<rgb, 16> ansi{};
	// True: a derived colour is stored as truecolor; false: quantized to the
	// 256-colour palette once, here, rather than by the blitter per cell.
	bool truecolor = true;

	friend bool operator==(const terminal_colors&, const terminal_colors&) noexcept = default;
};

// The RGB `c` shows as, when it is known: truecolor as given, the cube and
// the grey ramp by xterm's formula, slots 0-15 and the default colours by the
// terminal's answers. `background` says which default `c` would be.
[[nodiscard]] bool rgb_of(const color& c, bool background, const terminal_colors& term,
                          rgb& out) noexcept;

// Another role's colour, resolved: false when there is none to read (an
// unknown role, a role still being resolved - a cycle).
using color_lookup = tl::function_ref<bool(std::string_view role, bool background, color& out)>;

// `expr` evaluated: false when any source it needs is not known yet.
[[nodiscard]] bool eval_color_expr(std::string_view expr, const terminal_colors& term,
                                   color_lookup lookup, rgb& out);

// Whether evaluating `expr` reads one of the sixteen palette slots, whose RGB
// only the terminal knows (OSC 4): a slot named in it, or a role it reads
// whose colour is one. `fg` and `bg` are not slots.
[[nodiscard]] bool reads_palette(std::string_view expr, color_lookup lookup);

// `value` as the terminal will be sent it: truecolor, or the nearest of the
// 256-colour palette when the terminal draws no truecolor.
[[nodiscard]] color stored_color(rgb value, const terminal_colors& term) noexcept;

} // namespace lesh::leshper
