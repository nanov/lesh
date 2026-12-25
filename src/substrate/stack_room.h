#pragma once

// HOW MUCH STACK IS LEFT (#485). The shell recurses for what a script nests:
// functions, `eval`, dot scripts, traps, `$( )` run in the shell, groups and
// loops, expansions inside expansions. Each has a counted limit, or none, and
// the counts do not know of one another, so a mix of them reached the end of
// the stack before any count was full. The code that recurses therefore also
// asks `low()`: is there room for one more level on the stack this runs on?
//
// The answer is one load and one compare with the frame's own address. The
// floor is the end of the stack plus a reserve, and there is one per stack: the
// main stack's, set once in `main` from the limit the kernel gave it, and each
// fiber's, which the scheduler puts in for the fiber's slice.
//
// THE RESERVE is what a level may use between two checks, and what the code
// below the last check needs to report the error and to unwind: a builtin, a
// library call, a signal handler. tools/stack_frames.py computes it from the
// release binary: the deepest path through the call graph with the checked
// functions taken out. The sanitized build's frames are several times as large.
// Its reserve is a quarter of a reactor fiber's 1 MB, which leaves the editor's
// deepest parse the rest (ParserStack asserts that it fits).

#include <cstddef>

namespace lesh::stack_room {

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LESH_STACK_ROOM_ASAN 1
#endif
#endif
#if defined(LESH_STACK_ROOM_ASAN)
inline constexpr std::size_t kReserve = std::size_t{256} * 1024;
#else
inline constexpr std::size_t kReserve = std::size_t{128} * 1024;
#endif

// The lowest address a level may still begin at, on the stack running now.
// Null, which no frame is below, until somebody has said where the stack ends.
extern constinit char* g_floor;

// Always inline: the frame asked about is the caller's.
[[nodiscard, gnu::always_inline]] inline bool low() noexcept {
	return static_cast<char*>(__builtin_frame_address(0)) < g_floor;
}

// `low()`, for what cannot unwind the shell itself: an expansion, arithmetic. It
// fails there in its own way, and the executor asks take_ended() about the
// failure, because one that ends only a command, or an `eval`, would let
// `f() { f $x; f $x; }` come back to the end of the stack from every level.
extern constinit bool g_ended;
[[nodiscard, gnu::always_inline]] inline bool ended() noexcept {
	if (!low()) [[likely]]
		return false;
	g_ended = true;
	return true;
}
[[nodiscard]] inline bool take_ended() noexcept {
	const bool was = g_ended;
	g_ended = false;
	return was;
}

// The floor of a stack of `size` bytes that ends at `base`. A stack too small
// for the reserve keeps half of itself.
[[nodiscard]] char* floor_of(const void* base, std::size_t size) noexcept;

// The main stack begins at the first page boundary at or above `highest`, an
// address in the strings the kernel put on it before `main`.
void start_main(const char* highest) noexcept;
// The highest of the strings in a null-terminated array of them.
[[nodiscard]] inline const char* highest_of(char* const* strings) noexcept {
	const char* highest = *strings;
	for (; *strings != nullptr; ++strings)
		if (*strings > highest)
			highest = *strings;
	return highest;
}
// RLIMIT_STACK has changed.
void limit_changed() noexcept;

// The scheduler's: a fiber's slice begins on a stack with this floor, and ends.
inline void enter(char* floor) noexcept { g_floor = floor; }
void leave() noexcept;

} // namespace lesh::stack_room
