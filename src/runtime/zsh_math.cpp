// zsh/mathfunc (#347): the C library's functions in arithmetic, once the module
// is loaded. The evaluator finds them behind the functions `functions -M` named
// and hands the arguments over as text, at full precision.

#include "runtime/arithmetic.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_modules.h"
#include "runtime/zsh_tables.h"
#include "substrate/char_utils.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string_view>
#include <unistd.h>

extern "C" double lgamma_r(double, int*);

namespace lesh::runtime {

namespace {

constexpr std::size_t kModule = find_zsh_module("zsh/mathfunc");
constexpr std::span<const module_feature> kFunctions = kZshModules[kModule].features;

consteval std::uint8_t nth(std::string_view name) {
	for (std::size_t i = 0; i < kFunctions.size(); ++i)
		if (kFunctions[i].name == name)
			return static_cast<std::uint8_t>(i + 1);
	std::abort();  // not a constant: a wrong name does not compile
}

constexpr std::uint8_t kSystell = 255;  // zsh/system's one

double as_real(std::string_view text) { return std::strtod(text.data(), nullptr); }

bool is_real(std::string_view text) noexcept {
	return text.find_first_of(".eEnNiI") != std::string_view::npos;
}

std::int64_t as_integer(std::string_view text) {
	if (!is_real(text))
		return parse_integer(text, numeric_site::module_number).value;
	const double v = as_real(text);
	if (std::isnan(v))
		return 0;
	if (v >= 9223372036854775808.0)
		return INT64_MAX;
	return v <= -9223372036854775808.0 ? INT64_MIN : static_cast<std::int64_t>(v);
}

// erand48: one step of the 48-bit generator, the low word first in `seed`.
double next_random(std::array<std::uint16_t, 3>& seed) noexcept {
	std::uint64_t x = seed[0] | std::uint64_t{seed[1]} << 16 | std::uint64_t{seed[2]} << 32;
	x = (x * 0x5DEECE66Dull + 0xB) & 0xFFFF'FFFF'FFFFull;
	for (int i = 0; i < 3; ++i)
		seed[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(x >> (16 * i));
	return static_cast<double>(x) / 281474976710656.0;
}

} // namespace

const math_function* shell_state::find_module_math(std::string_view name) const noexcept {
	thread_local math_function found;
	const std::uint64_t on = modules().on[kModule];
	for (std::size_t i = 0; on != 0 && i < kFunctions.size(); ++i) {
		if (kFunctions[i].name != name)
			continue;
		if ((on >> i & 1u) == 0)
			return nullptr;
		const auto native = static_cast<std::uint8_t>(i + 1);
		found.native = native;
		found.string = false;
		found.min = found.max = 1;
		switch (native) {
			case nth("atan"): found.max = 2; break;
			case nth("signgam"): found.min = found.max = 0; break;
			case nth("rand48"): found.string = true; break;
			case nth("copysign"):
			case nth("fmod"):
			case nth("hypot"):
			case nth("jn"):
			case nth("ldexp"):
			case nth("nextafter"):
			case nth("scalb"):
			case nth("yn"): found.min = found.max = 2; break;
			default: break;
		}
		return &found;
	}
	if ((modules().on[zsh_tables::kSystemModule] & zsh_tables::kSystemMath) != 0 && name == "systell") {
		found.native = kSystell;
		found.string = false;
		found.min = found.max = 1;
		return &found;
	}
	return nullptr;
}

// `rand48(name)` keeps its state in the parameter, twelve hexadecimal digits.
bool shell_state::random_48(std::string_view name, double& out) {
	std::array<std::uint16_t, 3> seed{};
	bool seeded = false;
	if (name.empty()) {
		seed = writable_zsh_tables().random_seed;
		seeded = (seed[0] | seed[1] | seed[2]) != 0;
	} else {
		bool ok = string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(name[0]));
		for (const char c : name)
			ok = ok && string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c));
		if (!ok) {
			report_zsh({}, "not an identifier: %.*s", static_cast<int>(name.size()), name.data());
			return false;
		}
		std::string_view digits;
		seeded = lookup(name, digits) && digits.size() >= 12;
		for (std::size_t i = 0; seeded && i < 12; ++i) {
			const char c = digits[i];
			const int d = c >= '0' && c <= '9'   ? c - '0'
			              : c >= 'a' && c <= 'f' ? c - 'a' + 10
			              : c >= 'A' && c <= 'F' ? c - 'A' + 10
			                                     : -1;
			seeded = d >= 0;
			seed[i / 4] = static_cast<std::uint16_t>(seed[i / 4] << 4 | (d & 15));
		}
	}
	if (!seeded)
		for (std::uint16_t& word : seed) {
			std::string_view random;
			word = lookup("RANDOM", random) ? static_cast<std::uint16_t>(as_integer(random)) : 1;
		}
	out = next_random(seed);
	if (name.empty()) {
		writable_zsh_tables().random_seed = seed;
		return true;
	}
	char text[13];
	std::snprintf(text, sizeof text, "%04x%04x%04x", seed[0], seed[1], seed[2]);
	if (set(name, {text, 12}))
		return true;
	report_readonly({}, name);
	return false;
}

math_call_end shell_state::call_module_math(const math_function& f,
                                            std::span<const tl::small_string> args) {
	const auto real = [&](std::size_t i) { return as_real({args[i].c_str(), args[i].size()}); };
	const auto whole = [&](std::size_t i) {
		return static_cast<int>(std::clamp<std::int64_t>(
			as_integer({args[i].c_str(), args[i].size()}), INT32_MIN, INT32_MAX));
	};
	const auto gives = [](double value) {
		note_math_value(value);
		return math_call_end::ok;
	};
	const auto counts = [](std::int64_t value) {
		note_math_value(value);
		return math_call_end::ok;
	};
	thread_local int sign = 0;
	switch (f.native) {
		case nth("abs"):
			if (const std::string_view text{args[0].c_str(), args[0].size()}; !is_real(text)) {
				const std::int64_t v = as_integer(text);
				return counts(v < 0 ? static_cast<std::int64_t>(-static_cast<std::uint64_t>(v)) : v);
			}
			return gives(std::fabs(real(0)));
		case nth("acos"): return gives(std::acos(real(0)));
		case nth("acosh"): return gives(std::acosh(real(0)));
		case nth("asin"): return gives(std::asin(real(0)));
		case nth("asinh"): return gives(std::asinh(real(0)));
		case nth("atan"):
			return gives(args.size() == 2 ? std::atan2(real(0), real(1)) : std::atan(real(0)));
		case nth("atanh"): return gives(std::atanh(real(0)));
		case nth("cbrt"): return gives(std::cbrt(real(0)));
		case nth("ceil"): return gives(std::ceil(real(0)));
		case nth("copysign"): return gives(std::copysign(real(0), real(1)));
		case nth("cos"): return gives(std::cos(real(0)));
		case nth("cosh"): return gives(std::cosh(real(0)));
		case nth("erf"): return gives(std::erf(real(0)));
		case nth("erfc"): return gives(std::erfc(real(0)));
		case nth("exp"): return gives(std::exp(real(0)));
		case nth("expm1"): return gives(std::expm1(real(0)));
		case nth("fabs"): return gives(std::fabs(real(0)));
		case nth("float"): return gives(real(0));
		case nth("floor"): return gives(std::floor(real(0)));
		case nth("fmod"): return gives(std::fmod(real(0), real(1)));
		case nth("gamma"): return gives(std::tgamma(real(0)));
		case nth("hypot"): return gives(std::hypot(real(0), real(1)));
		case nth("ilogb"): return counts(std::ilogb(real(0)));
		case nth("int"): return counts(as_integer({args[0].c_str(), args[0].size()}));
		case nth("j0"): return gives(::j0(real(0)));
		case nth("j1"): return gives(::j1(real(0)));
		case nth("jn"): return gives(::jn(whole(0), real(1)));
		case nth("ldexp"): return gives(std::ldexp(real(0), whole(1)));
		case nth("lgamma"): return gives(::lgamma_r(real(0), &sign));
		case nth("log"): return gives(std::log(real(0)));
		case nth("log10"): return gives(std::log10(real(0)));
		case nth("log1p"): return gives(std::log1p(real(0)));
		case nth("log2"): return gives(std::log2(real(0)));
		case nth("logb"): return gives(std::logb(real(0)));
		case nth("nextafter"): return gives(std::nextafter(real(0), real(1)));
		case nth("rand48"): {
			double value = 0;
			return random_48(args[0].view(), value) ? gives(value) : math_call_end::left;
		}
		case nth("rint"): return gives(std::rint(real(0)));
		case nth("scalb"): return gives(std::ldexp(real(0), whole(1)));
		case nth("signgam"): return counts(sign);
		case nth("sin"): return gives(std::sin(real(0)));
		case nth("sinh"): return gives(std::sinh(real(0)));
		case nth("sqrt"): return gives(std::sqrt(real(0)));
		case nth("tan"): return gives(std::tan(real(0)));
		case nth("tanh"): return gives(std::tanh(real(0)));
		case nth("y0"): return gives(::y0(real(0)));
		case nth("y1"): return gives(::y1(real(0)));
		case nth("yn"): return gives(::yn(whole(0), real(1)));
		case kSystell: return counts(::lseek(whole(0), 0, SEEK_CUR));
		default: return math_call_end::no_shell_function;
	}
}

} // namespace lesh::runtime
