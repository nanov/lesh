#pragma once

// THE ONE ALLOCATION ENTRY POINT (#350, ADR-0019).
//
// Every raw heap block lesh asks for by hand comes from `tl::alloc` and goes back
// through `tl::free` (or grows through `tl::realloc`): the arena's overflow
// blocks, the arena containers' release paths, `inline_vector`'s spill. Nothing
// in src/ calls the C library's malloc family directly; the LeshtlGuard test
// fails the gate if something starts to.
//
// WHAT IS BEHIND IT is the C library's malloc family, in every build. mimalloc
// stood here as a build option until the allocator decision of #350: merely
// linking it cost `lesh -c true` ~0.8M instructions although `-c` never
// allocated through it (ADR-0019, "Allocator decision"). The entry point stays
// so the heap remains one seam: a profiler, a counter or another allocator
// goes in here and nowhere else. So a `tl::alloc` block still goes back
// through `tl::free`, never `std::free`, although today both are the same call.

#include "leshtl/memory_limit.h"

#include <cstddef>
#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>

#include <unistd.h>

namespace lesh::tl {

[[nodiscard]] inline void* alloc(std::size_t size) noexcept {
	if (size >= memory_limit::kCounted) [[unlikely]]
		return memory_limit::large_alloc(size);
	return std::malloc(size);
}

[[nodiscard]] inline void* realloc(void* block, std::size_t size) noexcept {
	if (size >= memory_limit::kCounted || memory_limit::g_mapped != 0) [[unlikely]]
		return memory_limit::large_realloc(block, size);
	return std::realloc(block, size);
}

// A null block is tested here, inline, rather than handed to the allocator: an
// empty `tl::string` or `tl::vector` is destroyed on paths that run per command,
// and a call into the C library to free nothing costs more than the test (#350
// stage 6).
inline void free(void* block) noexcept {
	if (block == nullptr)
		return;
	if (memory_limit::g_mapped != 0) [[unlikely]]
		return memory_limit::large_free(block);
	std::free(block);
}

// ALLOCATION FAILURE IS FATAL (#357, #350 stage 6d). lesh builds without
// exceptions, so there is no `std::bad_alloc` to throw and no caller that could
// catch one. The message goes out with write(2) because nothing else is safe to
// call with the heap exhausted; abort(3) then leaves a core, as an uncaught
// `bad_alloc` did.
[[noreturn, gnu::cold, gnu::noinline]] inline void out_of_memory() noexcept {
	static constexpr char message[] = "lesh: out of memory\n";
	[[maybe_unused]] const auto written = ::write(2, message, sizeof(message) - 1);
	std::abort();
}

// `tl::alloc` that cannot return null.
[[nodiscard]] inline void* alloc_or_die(std::size_t size) noexcept {
	void* const block = alloc(size);
	if (block == nullptr) [[unlikely]]
		out_of_memory();
	return block;
}

// ONE OBJECT ON THE HEAP, WITHOUT `operator new` (#350 stage 6d). The lesh
// binary links no C++ runtime, so it has no `operator new` or `operator
// delete` to call: an object that outlives its scope is a `tl::alloc` block
// with the object constructed into it by placement new, which is header-only
// and imports nothing. `destroy` runs the destructor and hands the block back.
// A `tl::make` block is only aligned to `max_align_t`.
template <typename T, typename... Args>
[[nodiscard]] T* make(Args&&... args) {
	static_assert(alignof(T) <= alignof(std::max_align_t),
	              "the block is only aligned to max_align_t");
	return ::new (tl::alloc_or_die(sizeof(T))) T(std::forward<Args>(args)...);
}

template <typename T>
void destroy(T* object) noexcept {
	if (object == nullptr)
		return;
	object->~T();
	tl::free(const_cast<std::remove_cv_t<T>*>(object));
}

// The owner `std::unique_ptr<T>` was: one `tl::make` object, destroyed with
// its owner. No custom deleters, no arrays.
template <typename T>
class unique {
public:
	constexpr unique() noexcept = default;
	constexpr unique(std::nullptr_t) noexcept {}
	explicit unique(T* owned) noexcept : _object(owned) {}
	template <typename U>
	    requires std::is_convertible_v<U*, T*>
	unique(unique<U>&& other) noexcept : _object(other.release()) {}
	unique(unique&& other) noexcept : _object(other.release()) {}
	unique& operator=(unique&& other) noexcept {
		reset(other.release());
		return *this;
	}
	unique& operator=(std::nullptr_t) noexcept {
		reset();
		return *this;
	}
	unique(const unique&) = delete;
	unique& operator=(const unique&) = delete;
	~unique() { tl::destroy(_object); }

	[[nodiscard]] T* get() const noexcept { return _object; }
	T& operator*() const noexcept { return *_object; }
	T* operator->() const noexcept { return _object; }
	explicit operator bool() const noexcept { return _object != nullptr; }
	[[nodiscard]] T* release() noexcept { return std::exchange(_object, nullptr); }
	void reset(T* replacement = nullptr) noexcept { tl::destroy(std::exchange(_object, replacement)); }

	friend bool operator==(const unique& a, std::nullptr_t) noexcept { return a._object == nullptr; }

private:
	T* _object = nullptr;
};

template <typename T, typename... Args>
[[nodiscard]] unique<T> make_unique(Args&&... args) {
	return unique<T>(make<T>(std::forward<Args>(args)...));
}

} // namespace lesh::tl

// THE DELETING DESTRUCTOR (#350 stage 6d). A class with a virtual destructor
// puts a second destructor in its vtable, one that also frees the object, and
// that one calls `operator delete`: an import from the C++ runtime, emitted
// whether or not anything ever says `delete`. A polymorphic root names this in
// its body, and lookup then finds these two for the root and every class derived
// from it. They are class members, not a replacement of the global operators:
// nothing outside these hierarchies changes, and a `new` of one of these
// classes (a test may still write one) takes its block from the same heap its
// `delete` returns it to.
#define LESH_TL_CLASS_HEAP                                                     \
	static void* operator new(std::size_t size) {                              \
		return ::lesh::tl::alloc_or_die(size);                                 \
	}                                                                          \
	static void operator delete(void* block) noexcept { ::lesh::tl::free(block); }
