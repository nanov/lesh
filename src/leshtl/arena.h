#pragma once

// Bump allocator. Hands out memory and reclaims it in one shot.
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "leshtl/heap.h"

namespace lesh::tl {

#define BUFFER_POOL_SIZE (1024*32)

// Allocation counters, compiled in outside Release.
//
// Counted rather than timed, deliberately: a count is deterministic, so it can be
// asserted rather than eyeballed, and it needs no quiet machine. The binding
// constraint is "near-zero allocation on the command path", and an allocation
// count is that constraint stated as a number.
//
// A heap_allocations increase is the one that matters - it means the arena
// overflowed and fell back to the heap, which is the failure this design exists to
// avoid.
namespace metrics {

struct allocation_counters {
	size_t pool_allocations = 0;   // served from arena storage
	size_t heap_allocations = 0;   // fell back to tl::alloc: the number to watch
	size_t bytes_from_pool = 0;
	size_t bytes_from_heap = 0;

	void reset() noexcept { *this = {}; }
};

// ONE INSTANCE PER THREAD (#90). Made per-thread when the host had worker
// threads (#126); #202 replaced them with fibers on the one thread, so today
// there is one instance in practice, and thread_local still costs nothing an
// atomic would. tests/unit/allocation_tests.cpp counts the COMMAND PATH's
// allocations on the thread running them.
//
// Compiled out of Release along with the macros below, so the cost is a
// debug-build one.
inline allocation_counters& allocations() noexcept {
	static thread_local allocation_counters counters;
	return counters;
}

} // namespace metrics

#ifdef LESH_ENABLE_ASSERTS
#define LESH_COUNT_POOL_ALLOC(bytes)                                           \
	do {                                                                       \
		lesh::tl::metrics::allocations().pool_allocations++;                   \
		lesh::tl::metrics::allocations().bytes_from_pool += (bytes);           \
	} while (0)
#define LESH_COUNT_HEAP_ALLOC(bytes)                                           \
	do {                                                                       \
		lesh::tl::metrics::allocations().heap_allocations++;                   \
		lesh::tl::metrics::allocations().bytes_from_heap += (bytes);           \
	} while (0)
#else
#define LESH_COUNT_POOL_ALLOC(bytes) ((void)0)
#define LESH_COUNT_HEAP_ALLOC(bytes) ((void)0)
#endif

// THE RETURN VALUE IS THE WHOLE PROTOCOL, and ignoring it is a leak, not a
// slowdown.
//
// `allocate` and `reallocate` return TRUE when the request was served out of
// arena storage. That block belongs to the arena: it is reclaimed in one shot by
// `reset`, tracking it individually would defeat the point of a bump allocator,
// and freeing it is undefined.
//
// They return FALSE when the request did not fit and came from `tl::alloc`
// (leshtl/heap.h) instead.
// THAT BLOCK IS THE CALLER'S, and nothing else will ever release it - the arena
// does not remember it, so it is unreachable the moment the caller drops the
// pointer. Twelve sites in the runtime discarded the bool, and every allocation
// past the 32 KB boundary was lost while the shell ran: an ordinary `while` loop
// reached 134 MB of resident memory and kept climbing (#226).
//
// THE ARENA CANNOT FIX THIS FOR ITSELF, which is why the protocol stands rather
// than being retired. A pool that kept its own overflow blocks would free them in
// its destructor - and a pool lives as long as the shell does, so the loop would
// still climb, with the growth merely reachable instead of leaked. Only the
// consumer knows how long the bytes are needed for.
//
// SO THE CONSUMER SAYS SO, IN ONE PLACE: `arena_blocks` (leshtl/arena_blocks.h)
// is the owner every caller in the runtime goes through, and `arena_array` is the
// same rule written out for a growing array. Reaching for `allocate` directly is
// correct only where the false branch is handled on the spot.
//
// `reallocate` is the one entry point whose false block a caller may hand to
// `tl::realloc`, which is why its overflow path takes `tl::alloc` rather than
// `new[]`. No production caller does - only arena_tests.cpp exercises it - and a
// block taken through `arena_blocks` must not be one of them: that owner will
// free it.
class buffer_pool {
	public:
		explicit buffer_pool(size_t size = 1024) : _data(static_cast<char*>(tl::alloc_or_die(size))) {
			_end = _data + size;
			_current = _data;
		}

		~buffer_pool() {
			tl::free(_data);
		}

		bool reallocate(char* at, size_t new_size, char*& result) {
			if (at+new_size > _end) {
				LESH_COUNT_HEAP_ALLOC(new_size);
				result = static_cast<char *>(tl::alloc(new_size));
				memcpy(result, at, _current - at);
				_current = at;
				return false;
			}
			LESH_COUNT_POOL_ALLOC(new_size);
			_current = at + new_size;
			result = at;
			return true;
		}
		// Bump-allocates `size` bytes aligned to `alignment`.
		//
		// Alignment defaults to the strictest the platform requires, because an
		// allocator that returns suitably-aligned memory by default is the only
		// kind that is safe to use generically. Without it this returned raw bump
		// positions, which is fine for byte buffers and undefined for everything
		// else - UBSan caught a token landing on an odd address. Callers that
		// genuinely want packed bytes can ask for alignment 1.
		bool allocate(size_t size, char*& result, size_t alignment = alignof(std::max_align_t)) {
			const auto misalign = reinterpret_cast<uintptr_t>(_current) % alignment;
			if (misalign != 0)
				_current += alignment - misalign;
			if (_current+size > _end) {
				// tl::alloc, not new char[]: returning false means "this came from
				// the heap, the caller owns it", and such a caller releases it with
				// tl::free or grows it with tl::realloc. Allocating with new[] here
				// made both of those undefined. reallocate()'s overflow path above
				// takes the same entry point; one family behind one protocol.
				LESH_COUNT_HEAP_ALLOC(size);
				result = static_cast<char *>(tl::alloc(size));
				return false;
			}
			LESH_COUNT_POOL_ALLOC(size);
			result = _current;
			_current += size;
			return true;
		}
		void reset(char* to) {
			_current = to;
		}

		char* at() const { return _current; }

#ifdef LESH_ENABLE_ASSERTS
		// How many rewind_scopes are open on this pool: see rewind_scope.
		[[nodiscard]] uint32_t rewind_depth() const noexcept { return _rewind_depth; }
		void enter_rewind_scope() noexcept { ++_rewind_depth; }
		void leave_rewind_scope() noexcept { --_rewind_depth; }
#endif

		[[nodiscard]] size_t pool_size() const {
			return reinterpret_cast<size_t>(_end) - reinterpret_cast<size_t>(_data);
		}
	private:
		friend class fresh_room;

		char* _data;
		char* _current;
		const char* _end;
#ifdef LESH_ENABLE_ASSERTS
		uint32_t _rewind_depth = 0;
#endif
};

// A SCOPE THAT REWINDS THE POOL TO A MARK TAKEN AT ITS START (#323), declared so
// a debug build can check the one rule that makes rewinding sound: an
// `arena_array` taken BEFORE the mark does not grow while the scope is open.
// Grown inside it, the array's new block lies above the mark, and the next
// rewind hands that block to the next command while the array still points at
// it - a silent corruption ASan cannot see, because the bytes never leave the
// pool (#326). `arena_array` records the depth it was made at and asserts on
// growth; in a release build this is an empty object.
class rewind_scope {
public:
	explicit rewind_scope(buffer_pool& pool) noexcept
#ifdef LESH_ENABLE_ASSERTS
		: _pool(pool) {
		_pool.enter_rewind_scope();
	}
	~rewind_scope() { _pool.leave_rewind_scope(); }
#else
	{
		(void)pool;
	}
#endif
	rewind_scope(const rewind_scope&) = delete;
	rewind_scope& operator=(const rewind_scope&) = delete;

private:
#ifdef LESH_ENABLE_ASSERTS
	buffer_pool& _pool;
#endif
};

// A NEARLY FULL POOL IS SET ASIDE FOR A SCOPE (#334), and the scope has a new
// one of the same size. A loop over a few hundred words leaves the pool full of
// them, and every request of every command in its body was a malloc and a free:
// twice the cost of the same loop over fewer words. The rules are a
// rewind_scope's: nothing taken inside outlives the scope, and no array from
// before it grows in it. A scope that finds room costs one comparison.
class fresh_room {
public:
	explicit fresh_room(buffer_pool& pool) : _pool(pool) {
		if (pool._end - pool._current < kEnough) [[unlikely]]
			set_aside();
	}
	~fresh_room() {
		if (_data != nullptr) [[unlikely]]
			put_back();
	}
	fresh_room(const fresh_room&) = delete;
	fresh_room& operator=(const fresh_room&) = delete;

private:
	static constexpr ptrdiff_t kEnough = BUFFER_POOL_SIZE / 4;

	[[gnu::noinline]] void set_aside() {
		_data = _pool._data;
		_current = _pool._current;
		_end = _pool._end;
		const size_t size = _pool.pool_size();
		_pool._data = _pool._current = static_cast<char*>(tl::alloc_or_die(size));
		_pool._end = _pool._data + size;
#ifdef LESH_ENABLE_ASSERTS
		_pool.enter_rewind_scope();
#endif
	}
	[[gnu::noinline]] void put_back() noexcept {
#ifdef LESH_ENABLE_ASSERTS
		_pool.leave_rewind_scope();
#endif
		tl::free(_pool._data);
		_pool._data = _data;
		_pool._current = _current;
		_pool._end = _end;
	}

	buffer_pool& _pool;
	char* _data = nullptr;
	char* _current;  // these two only with _data
	const char* _end;
};

} // namespace lesh::tl
