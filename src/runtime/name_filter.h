// A filter in front of a small set of names: most names asked about are in none
// of them, and a length and a first letter say so in one load and one test.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

class name_filter {
public:
	constexpr void add(std::string_view name) noexcept {
		_letters[name.size()] |= bit(name[0]);
	}
	// False: `name` is none of them. True: it may be one.
	[[nodiscard]] constexpr bool may_have(std::string_view name) const noexcept {
		const std::uint32_t letters = name.size() < _letters.size() ? _letters[name.size()] : 0;
		return letters != 0 && (letters & bit(name[0])) != 0;
	}

private:
	static constexpr std::uint32_t bit(char c) noexcept {
		return std::uint32_t{1} << (static_cast<unsigned char>(c) & 31u);
	}
	std::array<std::uint32_t, 21> _letters{};
};

// The hashes zsh/parameter computes from the shell's tables
// (shell_state::zsh_hash). Asked of every name with a subscript.
inline constexpr name_filter kZshHashNames = [] {
	name_filter names;
	for (const std::string_view name :
	     {"functions", "options", "commands", "aliases", "galiases", "saliases", "builtins", "parameters",
	      "nameddirs", "modules", "sysparams", "jobstates", "jobtexts", "jobdirs", "terminfo", "langinfo",
	      "history", "functions_source", "dis_functions", "dis_functions_source", "dis_aliases",
	      "dis_galiases", "dis_saliases", "dis_builtins", "widgets", "termcap"})
		names.add(name);
	return names;
}();

} // namespace lesh::runtime
