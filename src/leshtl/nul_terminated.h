#pragma once

// A C STRING FOR A SYSTEM CALL (#350 stage 6): what `const std::string
// terminated{view}` was in src/ - a view copied only to put a NUL after it for
// `stat`, `open`, `getpwnam` and the like.
//
// On the stack up to 255 bytes, which covers a name and most paths; a longer one
// takes a `tl::alloc` block, freed with the object. Not copyable: it is a local
// for the length of one call.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstring>
#include <new>
#include <string_view>

namespace lesh::tl {

class nul_terminated {
public:
	explicit nul_terminated(std::string_view text) {
		char* into = _inline;
		if (text.size() >= sizeof(_inline)) {
			_heap = static_cast<char*>(tl::alloc(text.size() + 1));
			if (_heap == nullptr)
				throw std::bad_alloc{};
			into = _heap;
		}
		if (!text.empty())
			std::memcpy(into, text.data(), text.size());
		into[text.size()] = '\0';
	}
	nul_terminated(const nul_terminated&) = delete;
	nul_terminated& operator=(const nul_terminated&) = delete;
	~nul_terminated() { tl::free(_heap); }

	[[nodiscard]] const char* c_str() const noexcept { return _heap != nullptr ? _heap : _inline; }

private:
	char* _heap = nullptr;
	char _inline[256];
};

} // namespace lesh::tl
