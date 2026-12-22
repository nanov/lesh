#pragma once

// THE #308 PHASE 1 FISH READER (the `fish_spec` it parsed into, and its walk),
// kept as the oracle the equivalence tests compare the spec-model reader
// against (#407 phase 3). Test code only.

#include "ui/completion_provider.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

// A run of a spec's text arena.
struct fish_text {
	std::uint32_t at = 0;
	std::uint32_t length = 0;
};

// One command's completions, as much of them as needs no fish to evaluate.
struct fish_spec {
	struct option {
		fish_text short_name;   // `x` of `-x`
		fish_text long_name;    // `color` of `--color`
		fish_text old_name;     // `name` of `-name`
		fish_text description;
		bool takes_value = false;  // -r or -x
		bool no_files = false;     // -f or -x: its value is not a file
	};
	struct argument {
		fish_text label;
		fish_text description;
		// The option whose VALUE this is, or -1 for an operand.
		std::int32_t option = -1;
	};

	tl::small_string text;
	tl::vector<option> options;
	tl::vector<argument> arguments;
	// An unconditional `-f` / `-x` without an option: operands are not files.
	bool no_files = false;
	// Lines read, and lines skipped because they need fish (a condition, a
	// command substitution) or name another command.
	std::uint32_t lines = 0;
	std::uint32_t unsupported = 0;

	[[nodiscard]] std::string_view view(fish_text t) const noexcept {
		return std::string_view{text.data() + t.at, t.length};
	}
	// True when nothing usable was read: the provider then passes.
	[[nodiscard]] bool empty() const noexcept { return options.empty() && arguments.empty(); }
	void clear() noexcept {
		text.clear();
		options.clear();
		arguments.clear();
		no_files = false;
		lines = 0;
		unsupported = 0;
	}
};

// Parses `source` - a whole `.fish` file - keeping the lines for `command`.
void parse_fish_completions(std::string_view command, std::string_view source, fish_spec& into);

// Offers what `spec` says for `request`: an option's value, the options, or
// the operands (and the files, unless the spec rules them out). False when the
// spec is empty, so the request goes on to the next tier.
bool complete_from_fish(const fish_spec& spec, const provider_request& request,
                        provider_sink& sink);

} // namespace lesh::ui
