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
// `p:` a parameter, `f:` a math function.
struct module_feature {
	char kind;
	std::string_view name;
};

struct zsh_module {
	std::string_view name;
	std::span<const module_feature> features;
	// Its features work before a `zmodload` (zsh's autoloads).
	bool autoloads = false;
	bool loaded = false;  // from the start
};

namespace module_features {
inline constexpr module_feature kParameter[] = {
	{'p', "aliases"}, {'p', "builtins"}, {'p', "commands"}, {'p', "dirstack"},
	{'p', "funcfiletrace"}, {'p', "funcsourcetrace"}, {'p', "funcstack"}, {'p', "functions"},
	{'p', "functrace"}, {'p', "galiases"}, {'p', "modules"}, {'p', "nameddirs"},
	{'p', "options"}, {'p', "parameters"}, {'p', "saliases"},
};
inline constexpr module_feature kLimits[] = {{'b', "ulimit"}};
inline constexpr module_feature kZle[] = {{'b', "bindkey"}, {'b', "zle"}};
inline constexpr module_feature kUtilities[] = {
	{'b', "zformat"}, {'b', "zparseopts"}, {'b', "zstyle"}};
} // namespace module_features

// Sorted by name, the order `zmodload` lists.
inline constexpr zsh_module kZshModules[] = {
	{"zsh/main", {}, false, true},
	{"zsh/parameter", module_features::kParameter, true, true},
	{"zsh/rlimits", module_features::kLimits, true},
	{"zsh/zle", module_features::kZle, true},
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
