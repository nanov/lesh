#pragma once

// ABBREVIATIONS (#383), fish's: a word that the editor replaces with its text when it
// is typed and a key ends it. The shell only holds them. What they replace is said by
// `abbr` and `lesh.abbr`, where and when by the session (ui/session.cpp).
//
// A NAME MAY BE HERE MORE THAN ONCE, as in fish 4.9: `co` for git and `co` for hg are
// two, told apart by their commands. The one defined last wins where several fit.
//
// There is no table until something is defined, and none again when all are erased.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>

namespace lesh::runtime {

struct abbreviation {
	tl::small_string name;
	tl::small_string text;
	// Where the cursor goes: the first of these in the text, which is taken out.
	tl::small_string marker;
	// Only as an argument of one of these. An empty one stands for "no command yet".
	tl::vector<tl::small_string> commands;
	bool anywhere = false;

	[[nodiscard]] bool operator==(const abbreviation& other) const noexcept {
		return name == other.name && text == other.text && marker == other.marker
		       && anywhere == other.anywhere && std::ranges::equal(commands, other.commands);
	}
};

// A row by what tells it from the others.
[[nodiscard]] inline bool is_abbreviation(const abbreviation& one, std::string_view name,
                                          std::span<const tl::small_string> commands) noexcept {
	return one.name == name && std::ranges::equal(one.commands, commands);
}

class abbreviation_table {
public:
	[[nodiscard]] std::span<const abbreviation> rows() const noexcept {
		return {_rows.data(), _rows.size()};
	}
	[[nodiscard]] bool empty() const noexcept { return _rows.empty(); }
	[[nodiscard]] bool has(std::string_view name) const noexcept {
		return std::ranges::any_of(_rows, [&](const abbreviation& one) { return one.name == name; });
	}

	// In the place of the row that is the same one, and last.
	void add(abbreviation one) {
		(void)erase(one.name, {one.commands.data(), one.commands.size()});
		_rows.push_back(std::move(one));
	}
	bool erase(std::string_view name, std::span<const tl::small_string> commands) {
		return erase_if([&](const abbreviation& one) { return is_abbreviation(one, name, commands); });
	}
	bool erase_all(std::string_view name) {
		return erase_if([&](const abbreviation& one) { return one.name == name; });
	}
	[[nodiscard]] abbreviation* find(std::string_view name, std::span<const tl::small_string> commands) noexcept {
		const auto at = std::ranges::find_if(
			_rows, [&](const abbreviation& one) { return is_abbreviation(one, name, commands); });
		return at == _rows.end() ? nullptr : &*at;
	}

	// What `word` stands for: as the name of a command, or as a later word of `command`.
	[[nodiscard]] const abbreviation* match(std::string_view word, bool names_command,
	                                        std::string_view command) const noexcept {
		for (std::size_t i = _rows.size(); i-- > 0;) {
			const abbreviation& one = _rows[i];
			if (one.name != word || (!names_command && !one.anywhere))
				continue;
			if (one.commands.empty() || std::ranges::any_of(one.commands, [&](std::string_view of) {
				    return of.empty() ? names_command : !names_command && of == command;
			    }))
				return &one;
		}
		return nullptr;
	}

private:
	template <typename Same>
	bool erase_if(Same same) {
		const auto rest = std::ranges::remove_if(_rows, same);
		const bool found = !rest.empty();
		_rows.erase(rest.begin(), rest.end());
		return found;
	}
	tl::vector<abbreviation> _rows;
};

// A name that can be typed as one word. Why not, or null.
[[nodiscard]] constexpr const char* bad_abbreviation_name(std::string_view name) noexcept {
	if (name.empty())
		return "a name cannot be empty";
	if (name.find_first_of(" \t\n") != std::string_view::npos)
		return "a name cannot have blanks in it";
	return nullptr;
}

} // namespace lesh::runtime
