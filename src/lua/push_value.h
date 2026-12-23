#pragma once

// A variable's bytes, pushed from the shell's own table (#446).

extern "C" {
#include "lua.h"
}

#include <cstddef>
#include <cstring>
#include <string_view>

namespace lesh::lua {

// What a read of the table came to.
enum class pushed {
	absent,  // no such variable; nothing pushed
	yes,     // one string pushed
	no,      // there is a value and it is not one `push_short` takes
};

// COPIED TO THE STACK FIRST, and that is not caution. `lua_pushlstring` steps
// the collector before it reads its argument, a step can run a `newproxy`
// finalizer, and a finalizer may write the very variable `value` points into:
// passed straight in, the wrong bytes are read, or freed ones. The copy is 2 to
// 4 ns for a value of up to 100 bytes or so and 10 for one of 900, MEASURED. A
// value longer than the buffer answers `no`.
constexpr std::size_t kPushOnStack = 2048;

[[nodiscard]] inline pushed push_short(lua_State* L, std::string_view value) {
	if (value.size() > kPushOnStack) [[unlikely]]
		return pushed::no;
	char bytes[kPushOnStack];
	const std::size_t n = value.size();
	// In sixteens, the last one overlapping: Lua hashes and compares the bytes at
	// once, and after `memcpy`'s wider stores those loads wait, 6-8 ns MEASURED.
	if (n >= 16) {
		for (std::size_t at = 0; at + 16 < n; at += 16)
			std::memcpy(bytes + at, value.data() + at, 16);
		std::memcpy(bytes + n - 16, value.data() + n - 16, 16);
	} else {
		for (std::size_t at = 0; at < n; ++at)
			bytes[at] = value[at];
	}
	lua_pushlstring(L, bytes, n);
	return pushed::yes;
}

} // namespace lesh::lua
