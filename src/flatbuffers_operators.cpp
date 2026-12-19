// THE THREE OPERATORS FLATBUFFERS NAMES (#350 stage 6d, ADR-0019 "Stage 6d").
//
// lesh's own code never says `new` or `delete` outside a placement or a
// class-scoped heap (LESH_TL_CLASS_HEAP), so nothing in src/ needs the global
// operators. The vendored, unmodified FlatBuffers does: its DefaultAllocator
// says `new uint8_t[]` and `delete[]`, and vector_downward says
// `delete allocator_` (sized). Defining exactly those three here, over
// `tl::alloc`, is what lets the release binary link only libSystem - the owner's
// choice over patching the vendored header or replacing the builder.
//
// Not a global replacement in the dyld sense: src/lesh.exports exports nothing,
// so no other image binds to these and dyld patches nothing. Release only, by
// CMake: Debug keeps libc++abi's, because ASan intercepts those to catch
// new[]/delete mismatches. Any NEW reference to another global operator (scalar
// `new`, aligned forms) is a link error in release by design - use `tl::make`.

#include "leshtl/heap.h"

#include <cstddef>

void* operator new[](std::size_t size) {
	return lesh::tl::alloc_or_die(size == 0 ? 1 : size);
}

void operator delete[](void* block) noexcept { lesh::tl::free(block); }

void operator delete(void* block, std::size_t) noexcept { lesh::tl::free(block); }
