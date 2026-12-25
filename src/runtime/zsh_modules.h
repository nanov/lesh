#pragma once

// ZSH'S MODULES, AS `zmodload` SHOWS THEM (#347). Nothing is loaded from a file:
// lesh has a module's features compiled in or has none of them, and this is the
// table of what it has. `zmodload` turns a module's features on and off by name,
// and a module that is not here fails to load.
//
// The state is a few words behind shell_state's zsh_tables, so it is null until
// the first `zmodload` that changes something, and a layer saves it with the rest.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

// One feature as `zmodload -lF` writes it: `b:` a builtin, `c:` a condition,
// `C:` one between two words, `p:` a parameter, `f:` a math function.
struct module_feature {
	char kind;
	char name[21];  // the text itself: a pointer is a relocation at startup
	char number = 0;  // a parameter that is a number: 'i', or a float's form
};

struct zsh_module {
	std::string_view name;
	std::span<const module_feature> features;
	// Its features work before a `zmodload` (zsh's autoloads).
	bool autoloads = false;
	bool loaded = false;  // from the start
};

namespace module_features {
inline constexpr module_feature kDateTime[] = {
	{'b', "strftime"}, {'p', "EPOCHSECONDS", 'i'}, {'p', "EPOCHREALTIME", 'f'}, {'p', "epochtime"}};
inline constexpr module_feature kMath[] = {
	{'f', "abs"}, {'f', "acos"}, {'f', "acosh"}, {'f', "asin"}, {'f', "asinh"}, {'f', "atan"},
	{'f', "atanh"}, {'f', "cbrt"}, {'f', "ceil"}, {'f', "copysign"}, {'f', "cos"}, {'f', "cosh"},
	{'f', "erf"}, {'f', "erfc"}, {'f', "exp"}, {'f', "expm1"}, {'f', "fabs"}, {'f', "float"},
	{'f', "floor"}, {'f', "fmod"}, {'f', "gamma"}, {'f', "hypot"}, {'f', "ilogb"}, {'f', "int"},
	{'f', "j0"}, {'f', "j1"}, {'f', "jn"}, {'f', "ldexp"}, {'f', "lgamma"}, {'f', "log"},
	{'f', "log10"}, {'f', "log1p"}, {'f', "log2"}, {'f', "logb"}, {'f', "nextafter"},
	{'f', "rand48"}, {'f', "rint"}, {'f', "scalb"}, {'f', "signgam"}, {'f', "sin"}, {'f', "sinh"},
	{'f', "sqrt"}, {'f', "tan"}, {'f', "tanh"}, {'f', "y0"}, {'f', "y1"}, {'f', "yn"}};
inline constexpr module_feature kParameter[] = {
	{'p', "aliases"}, {'p', "builtins"}, {'p', "commands"}, {'p', "dirstack"},
	{'p', "dis_aliases"}, {'p', "dis_builtins"}, {'p', "dis_functions"}, {'p', "dis_functions_source"},
	{'p', "dis_galiases"}, {'p', "dis_reswords"}, {'p', "dis_saliases"}, {'p', "funcfiletrace"},
	{'p', "funcsourcetrace"}, {'p', "funcstack"}, {'p', "functions"}, {'p', "functions_source"},
	{'p', "functrace"}, {'p', "galiases"}, {'p', "history"}, {'p', "historywords"},
	{'p', "jobdirs"}, {'p', "jobstates"}, {'p', "jobtexts"}, {'p', "modules"},
	{'p', "nameddirs"}, {'p', "options"}, {'p', "parameters"}, {'p', "reswords"},
	{'p', "saliases"},
};
inline constexpr module_feature kPcre[] = {
	{'b', "pcre_compile"}, {'b', "pcre_match"}, {'b', "pcre_study"}, {'C', "pcre-match"}};
inline constexpr module_feature kPty[] = {{'b', "zpty"}};
inline constexpr module_feature kRegex[] = {{'C', "regex-match"}};
inline constexpr module_feature kPrivate[] = {{'b', "private"}};
inline constexpr module_feature kLimits[] = {{'b', "ulimit"}};
inline constexpr module_feature kSchedule[] = {{'b', "sched"}, {'p', "zsh_scheduled_events"}};
inline constexpr module_feature kStat[] = {{'b', "stat"}, {'b', "zstat"}};
inline constexpr module_feature kSystem[] = {
	{'b', "syserror"}, {'b', "sysread"}, {'b', "syswrite"}, {'b', "sysopen"}, {'b', "sysseek"},
	{'b', "zsystem"}, {'f', "systell"}, {'p', "errnos"}, {'p', "sysparams"}};
inline constexpr module_feature kLanguage[] = {{'p', "langinfo"}};
inline constexpr module_feature kTerminal[] = {{'b', "echoti"}, {'p', "terminfo"}};
inline constexpr module_feature kCompctl[] = {{'b', "compctl"}};
inline constexpr module_feature kTermcap[] = {{'b', "echotc"}, {'p', "termcap"}};
inline constexpr module_feature kSelect[] = {{'b', "zselect"}};
inline constexpr module_feature kZle[] = {{'b', "bindkey"}, {'b', "vared"}, {'b', "zle"}};
inline constexpr module_feature kWidgets[] = {{'p', "widgets"}};
inline constexpr module_feature kUtilities[] = {
	{'b', "zformat"}, {'b', "zparseopts"}, {'b', "zregexparse"}, {'b', "zstyle"}};
} // namespace module_features

// Sorted by name, the order `zmodload` lists.
inline constexpr zsh_module kZshModules[] = {
	{"zsh/compctl", module_features::kCompctl, true},
	// Its keymap, `menuselect`, is lesh's own completion menu, always there.
	{"zsh/complist", {}},
	{"zsh/datetime", module_features::kDateTime},
	{"zsh/langinfo", module_features::kLanguage},
	{"zsh/main", {}, false, true},
	{"zsh/mathfunc", module_features::kMath},
	{"zsh/param/private", module_features::kPrivate, true},
	{"zsh/parameter", module_features::kParameter, true, true},
	{"zsh/pcre", module_features::kPcre},
	{"zsh/regex", module_features::kRegex},
	{"zsh/rlimits", module_features::kLimits, true},
	{"zsh/sched", module_features::kSchedule, true},
	{"zsh/stat", module_features::kStat},
	{"zsh/system", module_features::kSystem},
	{"zsh/termcap", module_features::kTermcap, true},
	{"zsh/terminfo", module_features::kTerminal, true},
	{"zsh/zle", module_features::kZle, true},
	{"zsh/zleparameter", module_features::kWidgets, true},
	{"zsh/zpty", module_features::kPty},
	{"zsh/zselect", module_features::kSelect},
	{"zsh/zutil", module_features::kUtilities, true},
};
inline constexpr std::size_t kZshModuleCount = std::size(kZshModules);
inline constexpr std::size_t kNoZshModule = kZshModuleCount;

[[nodiscard]] constexpr std::size_t find_zsh_module(std::string_view name) noexcept {
	for (std::size_t m = 0; m < kZshModuleCount; ++m)
		if (kZshModules[m].name == name)
			return m;
	return kNoZshModule;
}
[[nodiscard]] constexpr std::uint64_t all_features(std::size_t m) noexcept {
	const std::size_t n = kZshModules[m].features.size();
	return n == 0 ? 0 : ~std::uint64_t{0} >> (64 - n);
}

// The bits of `m`'s math functions.
[[nodiscard]] constexpr std::uint64_t math_features(std::size_t m) noexcept {
	std::uint64_t bits = 0;
	for (std::size_t f = 0; f < kZshModules[m].features.size(); ++f)
		bits |= std::uint64_t{kZshModules[m].features[f].kind == 'f'} << f;
	return bits;
}

struct module_state {
	std::uint32_t loaded = 0;
	std::array<std::uint64_t, kZshModuleCount> on{};         // a loaded module's features
	std::array<std::uint64_t, kZshModuleCount> autoloads{};  // those there without it

	constexpr module_state() noexcept {
		for (std::size_t m = 0; m < kZshModuleCount; ++m) {
			if (kZshModules[m].loaded) {
				loaded |= std::uint32_t{1} << m;
				on[m] = all_features(m);
			}
			if (kZshModules[m].autoloads)
				autoloads[m] = all_features(m);
		}
	}
	[[nodiscard]] constexpr bool is_loaded(std::size_t m) const noexcept {
		return (loaded >> m & 1u) != 0;
	}
	// The features that work now.
	[[nodiscard]] constexpr std::uint64_t live(std::size_t m) const noexcept {
		return on[m] | autoloads[m];
	}
};
inline constexpr module_state kFirstModuleState{};

// `zmodload -ab module name` for a module or a feature lesh has not: listed, and
// no more than that.
struct module_autoload {
	char kind;
	tl::small_string name;
	tl::small_string module;
};

} // namespace lesh::runtime
