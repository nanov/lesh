#pragma once

// One built-in prompt module (#260, spec §6.10): the class and its one object.
// See `module.h` for the vocabulary and `modules.h` for the table these sit in.

#include "ui/prompt/module.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::prompt {

// --- char ------------------------------------------------------------------

// THE PRIVILEGE-AWARE PROMPT CHARACTER: starship's `character`, zsh's
// `%(!.#.»)`. One text for a normal user, another when the effective uid is 0.
//
// THE TYPE SLOT HOLDS BOTH TEXTS, normal first, a blank between:
// `{char:blue.bold:» #}`. The proposed `{char:blue.bold::»:#}` would put them
// in the prefix and postfix slots, but those are affixes the ENGINE paints
// around every module's bytes (only the `literal` keyword, which is not a
// module, reads its text from them); a module never sees its affixes. So the
// slot a module owns carries both. Omitted, the root text is `#`; an empty slot
// is `» #`. A text holds no blank - spacing is an affix's or a literal's job.
//
// THE FACT IS READ ONCE. `state::privileged` is the engine's, from the
// `geteuid()` it made when it was built; a render reads a bool.
struct char_params {
	fixed_text<16> normal{};
	fixed_text<16> root{};
};

class module_char final : public typed_module<char_params> {
public:
	[[nodiscard]] constexpr std::string_view name() const noexcept override { return "char"; }

protected:
	constexpr bool parse(std::string_view type, char_params& out, parse_error& err) const override {
		std::string_view normal = type;
		std::string_view root = "#";
		if (const std::size_t blank = type.find(' '); blank != std::string_view::npos) {
			normal = type.substr(0, blank);
			root = type.substr(blank + 1);
			if (root.empty() || root.find(' ') != std::string_view::npos) {
				err.at = blank;
				err.length = 1;
				err.what = ": expected 'NORMAL ROOT', two texts and one blank";
				return false;
			}
		}
		if (normal.empty())
			normal = "\xC2\xBB";  // »
		if (!out.normal.assign(normal) || !out.root.assign(root)) {
			err.at = 0;
			err.length = 0;
			err.what = ": text is too long";
			return false;
		}
		return true;
	}

	constexpr int render(const state& facts, const char_params& params, sink& out) const override {
		out.append(facts.privileged ? params.root.view() : params.normal.view());
		return code(element_status::ready);
	}
};

// The one object, for the whole process - see `modules.h`.
inline constexpr module_char kModuleChar{};

} // namespace lesh::ui::prompt
