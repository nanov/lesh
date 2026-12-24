#pragma once

// THE TERMINFO DATABASE, READ WITHOUT A CURSES LIBRARY (#347): the compiled
// description of $TERM, for zsh/terminfo's `$terminfo` and `echoti`. The format
// is term(5)'s: a header of 16-bit counts, the booleans, the numbers, the
// strings' offsets and their bytes, each in a fixed order of names, and after
// them the same again with the names written out.

#include "leshtl/decimal.h"
#include "leshtl/string.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

struct terminal_capability {
	enum class kind : uint8_t { none, flag, number, text };
	kind what = kind::none;
	int32_t number = 0;  // a flag's is 0 or 1
	std::string_view text;

	explicit operator bool() const noexcept { return what != kind::none; }
	// As $terminfo has it. `room` holds a number's digits.
	[[nodiscard]] std::string_view shown(tl::decimal& room) const noexcept;
};

class terminal_description {
public:
	// Where a description is looked for: ncurses's $TERMINFO, $HOME/.terminfo,
	// $TERMINFO_DIRS, then the system's directories.
	struct place {
		std::string_view term;
		std::string_view terminfo;
		std::string_view home;
		std::string_view directories;
		bool operator==(const place&) const noexcept = default;
	};
	// Reads `from.term`'s unless it is the one that is here. Without a file
	// there are no capabilities.
	void read(const place& from);

	[[nodiscard]] terminal_capability find(std::string_view name) const noexcept;
	explicit operator bool() const noexcept { return !_bytes.empty(); }
	// `visit(name, capability)` for each there is but the extended ones, which
	// zsh finds by name and does not list.
	template <class F>
	void for_each(F&& visit) const {
		for (std::size_t i = 0; i < standard_size(); ++i) {
			std::string_view name;
			if (const terminal_capability one = at(i, name); one)
				visit(name, one);
		}
	}

private:
	struct section {
		uint32_t flags = 0, numbers = 0, strings = 0;  // how many
		uint32_t flags_at = 0, numbers_at = 0, strings_at = 0, table_at = 0, table_size = 0;
	};
	[[nodiscard]] bool parse() noexcept;
	[[nodiscard]] std::size_t standard_size() const noexcept;
	[[nodiscard]] std::size_t size() const noexcept;
	[[nodiscard]] terminal_capability at(std::size_t index, std::string_view& name) const noexcept;
	[[nodiscard]] terminal_capability of(const section& in, std::size_t kind,
	                                     std::size_t index) const noexcept;
	[[nodiscard]] uint32_t short_at(std::size_t at) const noexcept;
	[[nodiscard]] std::string_view text_at(std::size_t at, std::size_t end) const noexcept;

	tl::string _bytes;
	tl::string _asked;  // the place's four, each ended by a NUL
	section _standard;
	section _extended;
	uint32_t _names_at = 0;        // the extended names' offsets
	uint32_t _names_table_at = 0;  // and what they count from
	uint32_t _number_size = 2;
};

// A string capability with its parameters put in, as tparm does, and without
// its `$<5>` delays. A parameter that is no number is 0, and its own text where
// the capability wants a string. With `raw` only the delays go.
[[nodiscard]] tl::string terminal_string(std::string_view capability,
                                         std::span<const char* const> parameters,
                                         bool raw = false);

} // namespace lesh::runtime
