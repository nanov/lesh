#pragma once

// HOW MUCH MEMORY THIS SHELL MAY HOLD (#493). `x=$(yes)` has no end of its own
// and takes two gigabytes a second; several such shells took the machine down.
//
// THE LIMIT IS ON ALL THE PROCESS HOLDS, not on one value: a script can fill
// memory with many values as well as with one, and one value exists several
// times while it is expanded and assigned. It is a quarter of the machine's
// memory, and a sixteenth while the system itself says that memory is short,
// which is what several shells at once come to. A value may be a quarter to a
// half of the limit: with 24 GB 1.5 GB at least, and 375 MB when memory is short.
//
// ONLY A BLOCK OF kCounted BYTES OR MORE ASKS. Anything that grows without end
// comes to such a block: a string of its own, the array or the table of the
// small ones. So a small value pays one compare in `tl::alloc`, and the
// machine is asked how much memory it has once 4 MB of large ones were taken.
// A table asks when it doubles, so many small values can come to twice the
// limit.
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

// Behind `tl::alloc`, `tl::realloc` and `tl::free`: the C library's, with the question for
// a block of kCounted bytes or more. macOS's malloc keeps what is freed, so there
// a block of 8 MB or more is a mapping of its own: freed, it is the system's
// again. `g_mapped` counts those. Never inline: a compare and a second call at
// each of the thousands of places that take a block cost 90 KB of code.
extern constinit std::size_t g_mapped;
[[gnu::noinline, gnu::malloc, gnu::alloc_size(1)]] void* take_block(std::size_t size) noexcept;
[[gnu::noinline]] void* resize_block(void* block, std::size_t size) noexcept;
[[gnu::noinline]] void give_block(void* block) noexcept;

// Memory taken from the system by other means, or given back: `bytes` more or less.
void count_mapping(std::ptrdiff_t bytes) noexcept;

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

// In a forked child that runs shell code: a whole limit of its own, and nothing
// of the parent's to report. Three stores; the process is measured when it asks.
void forked() noexcept;
// In one that becomes a fresh lesh (#330): LESH_MEMORY_LIMIT is read again too.
void start_over() noexcept;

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
