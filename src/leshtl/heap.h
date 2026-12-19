#pragma once

// THE ONE ALLOCATION ENTRY POINT (#350, ADR-0019).
//
// Every raw heap block lesh asks for by hand comes from `tl::alloc` and goes back
// through `tl::free` (or grows through `tl::realloc`): the arena's overflow
// blocks, the arena containers' release paths, `inline_vector`'s spill. Nothing
// in src/ calls the C library's malloc family directly; the LeshtlGuard test
// fails the gate if something starts to.
//
// WHAT IS BEHIND IT is a build parameter, LESH_ALLOCATOR:
//
//   mimalloc  (the default) mimalloc v3, vendored and linked statically, reached
//             ONLY from here. It does not replace malloc: libc, libc++,
//             `operator new` and every system library keep the system
//             allocator, and the lesh binary exports none of mimalloc's
//             symbols.
//   system    the C library's malloc family. Debug builds force it, so
//             AddressSanitizer sees every block.
//
// A BLOCK FROM HERE IS NOT A malloc BLOCK. Under the default build the two are
// different heaps, so a block from `tl::alloc` handed to `std::free`, or a
// `std::malloc` block handed to `tl::free`, corrupts one of them. The system
// build cannot catch that mismatch, because there both names are the same
// function; the release lesh_tests on the default build is the check that can.

#include <cstddef>

#if defined(LESH_TL_MIMALLOC)
#include <mimalloc.h>
#else
#include <cstdlib>
#endif

namespace lesh::tl {

[[nodiscard]] inline void* alloc(std::size_t size) noexcept {
#if defined(LESH_TL_MIMALLOC)
	return mi_malloc(size);
#else
	return std::malloc(size);
#endif
}

[[nodiscard]] inline void* realloc(void* block, std::size_t size) noexcept {
#if defined(LESH_TL_MIMALLOC)
	return mi_realloc(block, size);
#else
	return std::realloc(block, size);
#endif
}

// A null block is tested here, inline, rather than handed to the allocator: an
// empty `tl::string` or `tl::vector` is destroyed on paths that run per command,
// and a call into the C library to free nothing costs more than the test (#350
// stage 6).
inline void free(void* block) noexcept {
	if (block == nullptr)
		return;
#if defined(LESH_TL_MIMALLOC)
	mi_free(block);
#else
	std::free(block);
#endif
}

} // namespace lesh::tl
