#pragma once

// HOW MUCH MEMORY THIS SHELL MAY HOLD (#493). `x=$(yes)` has no end of its own
// and takes two gigabytes a second; several such shells took the machine down.
//
// THE LIMIT IS ON ALL THE PROCESS HOLDS, not on one value: a script can fill
// memory with many values as well as with one, and one value exists several
// times while it is expanded and assigned. It is a quarter of the machine's
// memory, and a sixteenth while the system itself says that memory is short,
// which is what several shells at once come to. A value may be about a quarter
// of the limit: 1.5 GB on a machine with 24 GB, 375 MB on it when memory is
// short.
//
// ONLY A BLOCK OF kCounted BYTES OR MORE ASKS. Anything that grows without end
// comes to such a block: a string of its own, the array or the table of the
// small ones. So a small value pays one compare in `tl::alloc`, and the
// machine is asked how much memory it has when the first large block is.
//
// TWO WAYS TO MEET IT:
//   - code that can refuse asks `has_room` before it grows - a capture, an
//     assignment, an expansion - and fails its command with a message;
//   - any other growth goes through `tl::alloc`, which serves the block and
//     notes that the limit was passed. The shell looks at the next command
//     boundary (run_pending_traps) and fails the line there. Three times the
//     limit is the end, as an allocation failure is, for a single command
//     nobody taught to ask.

#include <csignal>
#include <cstddef>

namespace lesh::tl::memory_limit {

inline constexpr std::size_t kCounted = std::size_t{64} * 1024;

// has_room for a block of kCounted bytes or more.
[[nodiscard, gnu::cold, gnu::noinline]] bool ask(std::size_t more) noexcept;

// Whether the shell may hold `more` bytes on top of what it holds. Always false
// once the limit was passed, until somebody has reported it.
[[nodiscard, gnu::always_inline]] inline bool has_room(std::size_t more) noexcept {
	return more < kCounted || ask(more);
}

// `tl::alloc`'s way for a block of kCounted bytes or more, and the other two's
// while there is a mapped one. macOS's malloc keeps what is freed, so there a
// block of 8 MB or more is a mapping of its own: freed, it is the system's again.
// `g_mapped` counts those.
extern constinit std::size_t g_mapped;
[[gnu::cold, gnu::noinline]] void* large_alloc(std::size_t size) noexcept;
[[gnu::cold, gnu::noinline]] void* large_realloc(void* block, std::size_t size) noexcept;
[[gnu::cold, gnu::noinline]] void large_free(void* block) noexcept;

// The limit was passed and nobody has reported it yet.
extern constinit bool g_passed;
[[nodiscard]] inline bool passed() noexcept { return g_passed; }
[[gnu::cold, gnu::noinline]] void pass() noexcept;
// passed(), and reported now.
inline bool take() noexcept {
	const bool was = g_passed;
	g_passed = false;
	return was;
}

// Set by pass(): the runtime's "something is pending at the next boundary".
extern constinit volatile std::sig_atomic_t* g_wake;

// The limit in MiB, for the message.
[[nodiscard]] unsigned long long mebibytes() noexcept;

// The share of `installed` bytes one shell may hold.
[[nodiscard]] constexpr std::size_t share_of(std::size_t installed, bool memory_is_short) noexcept {
	return installed / (memory_is_short ? 16 : 4);
}

// The process may hold `bytes` more than it does now; 0 goes back to the
// machine's share. For the unit tests. LESH_MEMORY_LIMIT, read when the first
// large block is taken, does the same for a shell a test starts.
void set_for_test(std::size_t bytes) noexcept;

} // namespace lesh::tl::memory_limit
