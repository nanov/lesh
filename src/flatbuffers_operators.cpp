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

// THE PURE-VIRTUAL SLOT. An abstract class's vtable (history_source,
// binding_console, ...) points its pure entries at `__cxa_pure_virtual`, which
// libc++abi provides and -nostdlib++ leaves out. ThinLTO drops those vtables in
// the release preset, so it links; a Release build WITHOUT LTO (a plain
// `cmake -DCMAKE_BUILD_TYPE=Release`) keeps them and failed to link. Reaching
// it means a pure virtual was called during construction or destruction - a
// bug, so it traps, as libc++abi's would abort.
extern "C" [[noreturn]] void __cxa_pure_virtual() { __builtin_trap(); }
