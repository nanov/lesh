#pragma once

#include <array>
#include <cstdint>
#include <locale.h>
#include <regex.h>
#include "leshtl/small_string.h"
#include <string_view>

namespace lesh::runtime {

// THE COMPILED PATTERNS OF `=~`, per shell (#320, ADR-0017).
//
// `[[ $s =~ re ]]` compiles `re` with the system's POSIX ERE (`regcomp`), as
// zsh's default engine does. A loop that tests every line against one pattern
// would otherwise compile it once a line; here it is compiled once and found
// again by comparing the text, which costs no allocation. Sixteen slots, the
// least recently used one replaced: a script cycling through more patterns than
// that pays a compile per miss, which is what it paid before.
//
// All of one locale: a pattern compiled for the C locale must not answer for a
// UTF-8 one, so another locale empties the cache.
class regex_cache {
public:
	regex_cache() = default;
	regex_cache(const regex_cache&) = delete;
	regex_cache& operator=(const regex_cache&) = delete;
	~regex_cache();

	// The compiled pattern, or null with regerror's text in `error` (NUL-ended,
	// truncated to fit).
	[[nodiscard]] const regex_t* get(std::string_view pattern, int flags, ::locale_t locale,
	                                 char* error, size_t error_size);

	// How many compiles this cache has done; for the test that shows it works.
	[[nodiscard]] uint64_t compiles() const noexcept { return _compiles; }

private:
	struct entry {
		lesh::tl::small_string pattern;
		int flags = 0;
		uint64_t used = 0;
		bool live = false;
		regex_t compiled{};
	};
	static constexpr size_t kSlots = 16;
	void clear() noexcept;
	std::array<entry, kSlots> _entries{};
	::locale_t _locale = nullptr;
	uint64_t _clock = 0;
	uint64_t _compiles = 0;
};

} // namespace lesh::runtime
