#pragma once

// COLOUR DERIVATION (#381 follow-up, owner 2026-12-21): a colour made a bit
// darker or lighter, more or less saturated, or mixed with another, the way a
// theme author means it - in OKLab, where "6% darker" is the same step for a
// blue as for a yellow, which it is not in sRGB.
//
// PURE AND CHEAP, and run ONLY WHEN THE THEME CHANGES: `style_table` evaluates
// a derived pen when a spec, the terminal's colours or its colour depth
// changes, and stores the result. Nothing here is on a paint path.
//
// The operations:
//   darken / lighten   OKLab lightness L minus / plus `amount` (absolute, L in
//                      [0, 1]); `lighten(c, 0.06)` is six points lighter.
//   saturate / desaturate   OKLCh chroma times (1 + amount) / (1 - amount).
//   elevate(c, amount) lighten on a dark colour (OKLab L < 0.5), darken on a
//                      light one: away from the colour, whichever way that
//                      is. A NEGATIVE amount sinks instead - darker on dark,
//                      lighter on light. `elevate(bg, 0.06)` is a card a
//                      shade off the terminal's background on any scheme.
//                      The step is taken in Ottosson's toe-corrected
//                      lightness (Okhsl's Lr), not in L: L crushes the
//                      bottom, so `lighten(#000000, 0.06)` is #010101, while
//                      `elevate(#000000, 0.06)` is #0b0b0b - a step a black
//                      terminal shows. Near white the two agree.
//   mix(a, b, t)       OKLab interpolation, t = 0 is a, t = 1 is b.
//   alpha(fg, bg, t)   `fg` at opacity t over `bg`, in sRGB as a terminal or
//                      a browser composites.
// The result is clipped into sRGB.

#include <cmath>
#include <cstdint>

namespace lesh::leshper {

struct rgb {
	std::uint8_t r = 0, g = 0, b = 0;
	friend constexpr bool operator==(const rgb&, const rgb&) noexcept = default;
};

struct oklab {
	double l = 0, a = 0, b = 0;
};

namespace color_math_detail {

[[nodiscard]] inline double to_linear(std::uint8_t channel) noexcept {
	const double c = channel / 255.0;
	return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

[[nodiscard]] inline std::uint8_t from_linear(double c) noexcept {
	c = c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
	c = c < 0 ? 0 : (c > 1 ? 1 : c);
	return static_cast<std::uint8_t>(std::lround(c * 255.0));
}

// The cube root of a non-negative value (every LMS response here is one).
// `pow` rather than `cbrt`, because `pow` is already among the release
// binary's imports and `cbrt` would be one more (tools/dynamic_surface.py).
[[nodiscard]] inline double cube_root(double x) noexcept { return x > 0 ? std::pow(x, 1.0 / 3.0) : 0.0; }

} // namespace color_math_detail

// Björn Ottosson's matrices (2020), from linear sRGB.
[[nodiscard]] inline oklab to_oklab(rgb c) noexcept {
	using namespace color_math_detail;
	const double r = to_linear(c.r), g = to_linear(c.g), b = to_linear(c.b);
	const double l = cube_root(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
	const double m = cube_root(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
	const double s = cube_root(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
	return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
	        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
	        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s};
}

[[nodiscard]] inline rgb from_oklab(oklab c) noexcept {
	using namespace color_math_detail;
	const double l_ = c.l + 0.3963377774 * c.a + 0.2158037573 * c.b;
	const double m_ = c.l - 0.1055613458 * c.a - 0.0638541728 * c.b;
	const double s_ = c.l - 0.0894841775 * c.a - 1.2914855480 * c.b;
	const double l = l_ * l_ * l_, m = m_ * m_ * m_, s = s_ * s_ * s_;
	return {from_linear(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s),
	        from_linear(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s),
	        from_linear(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s)};
}

[[nodiscard]] inline rgb lighten(rgb c, double amount) noexcept {
	oklab lab = to_oklab(c);
	lab.l += amount;
	lab.l = lab.l < 0 ? 0 : (lab.l > 1 ? 1 : lab.l);
	return from_oklab(lab);
}

[[nodiscard]] inline rgb darken(rgb c, double amount) noexcept { return lighten(c, -amount); }

namespace color_math_detail {

// Okhsl's toe (Ottosson, 2021): L to the lightness CIELab's L* would give,
// and back.
inline constexpr double toe_k1 = 0.206, toe_k2 = 0.03, toe_k3 = (1.0 + toe_k1) / (1.0 + toe_k2);

[[nodiscard]] inline double toe(double x) noexcept {
	const double t = toe_k3 * x - toe_k1;
	return 0.5 * (t + std::sqrt(t * t + 4.0 * toe_k2 * toe_k3 * x));
}

[[nodiscard]] inline double toe_inverse(double x) noexcept {
	return (x * x + toe_k1 * x) / (toe_k3 * (x + toe_k2));
}

} // namespace color_math_detail

[[nodiscard]] inline rgb elevate(rgb c, double amount) noexcept {
	using namespace color_math_detail;
	oklab lab = to_oklab(c);
	double lr = toe(lab.l) + (lab.l < 0.5 ? amount : -amount);
	lr = lr < 0 ? 0 : (lr > 1 ? 1 : lr);
	lab.l = toe_inverse(lr);
	return from_oklab(lab);
}

[[nodiscard]] inline rgb saturate(rgb c, double amount) noexcept {
	oklab lab = to_oklab(c);
	double k = 1.0 + amount;
	k = k < 0 ? 0 : k;
	lab.a *= k;
	lab.b *= k;
	return from_oklab(lab);
}

[[nodiscard]] inline rgb desaturate(rgb c, double amount) noexcept { return saturate(c, -amount); }

[[nodiscard]] inline rgb mix(rgb from, rgb to, double t) noexcept {
	t = t < 0 ? 0 : (t > 1 ? 1 : t);
	const oklab a = to_oklab(from), b = to_oklab(to);
	return from_oklab({a.l + (b.l - a.l) * t, a.a + (b.a - a.a) * t, a.b + (b.b - a.b) * t});
}

[[nodiscard]] inline rgb alpha_over(rgb fg, rgb bg, double t) noexcept {
	t = t < 0 ? 0 : (t > 1 ? 1 : t);
	const auto one = [t](std::uint8_t f, std::uint8_t b) {
		return static_cast<std::uint8_t>(std::lround(b + (f - b) * t));
	};
	return {one(fg.r, bg.r), one(fg.g, bg.g), one(fg.b, bg.b)};
}

// The xterm 256-colour palette's fixed part: the 6x6x6 cube and the grey ramp.
// Slots 0-15 are the user's and are known only from the terminal (OSC 4).
[[nodiscard]] constexpr rgb xterm_cube(std::uint8_t index) noexcept {
	if (index >= 232) {
		const auto v = static_cast<std::uint8_t>(8 + 10 * (index - 232));
		return {v, v, v};
	}
	const int i = index - 16;
	const auto level = [](int n) { return static_cast<std::uint8_t>(n == 0 ? 0 : 55 + 40 * n); };
	return {level(i / 36), level((i / 6) % 6), level(i % 6)};
}

} // namespace lesh::leshper
