#pragma once

// A TABLE FROM NAME TO VALUE WHOSE VALUES NEVER MOVE (#350 stage 2, ADR-0019).
//
// Two pieces, and the split is the point:
//
//   THE INDEX is a flat open-addressing array of 8-byte buckets, each the
//   key's 32-bit hash and a slot id. Linear probing over a power-of-two mask,
//   kept at or below half load, deletion by backward shift - so there are no
//   tombstones and a long-lived table never degrades. A rehash moves buckets,
//   which are two integers, and nothing else.
//
//   THE SLOTS are fixed-size chunks that are never moved or freed while the
//   table lives. A slot holds the value and the name. A freed slot goes on a
//   free list and the next insert takes it back, last-in first.
//
// WHY THE VALUES ARE NOT IN THE INDEX. `ankerl::unordered_dense` and every
// other flat map keep the value in the array they rehash, and swap the last
// element into an erased one's place. shell_state holds pointers and views into
// its variables across inserts of OTHER names - the cached IFS entry (#327),
// the `string_view`s `lookup()` hands out, the `variable*` an array write holds
// - and a node map gave it that for one malloc per variable. Here an address
// is good from the insert that made it to the erase of that same name, and an
// insert of any other name, a rehash and an erase of any other name all leave
// it alone.
//
// WHERE A NAME LIVES. Up to kInlineName bytes in the slot itself. A longer one
// in a region of the table's name pool: bump-allocated blocks, freed only with
// the table. A slot keeps its region when it is freed, for the next name that
// fits, and regions come in powers of two, so a slot that grows through longer
// and longer names strands at most its final size. Either way a name that is
// created and erased over and over - `local x` in a function called in a loop -
// takes back the same slot with the same storage and allocates nothing.
//
// INLINE CAPACITY. `InlineChunks` chunks of slots, the index they need at half
// load, and one block of the name pool live in the table object itself, the
// way `inline_vector` keeps its first N. A table that stays within them never
// calls tl::alloc. That is not only a malloc saved: shell_state's table is the
// first thing a shell fills, and under the default build the first tl::alloc
// of a process is mimalloc's initialisation, about 230k instructions that
// `lesh -c true` otherwise never pays (#350 stage 2 measured it).
//
// ITERATION is in slot order: insertion order, with a reused slot taking the
// place of the one it reuses. Not sorted; a listing that has to be sorted sorts.
//
// ONE THREAD (ADR-0011). Nothing here is atomic.

#include "leshtl/hash.h"
#include "leshtl/heap.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace lesh::tl {

template <typename T, std::uint32_t InlineChunks = 0>
class name_table {
public:
	// Names up to this length live in the slot; longer ones in the name pool.
	static constexpr std::uint32_t kInlineName = 24;
	// Slots per chunk: a chunk is allocated whole, and its slots never move.
	static constexpr std::uint32_t kChunkShift = 6;
	static constexpr std::uint32_t kChunkSlots = 1u << kChunkShift;

	name_table() noexcept {
		if constexpr (InlineChunks != 0) {
			for (std::uint32_t c = 0; c < InlineChunks; ++c)
				_inline.chunks[c] = reinterpret_cast<slot*>(_inline.slots) + c * kChunkSlots;
			_chunks = _inline.chunks;
			_chunk_capacity = InlineChunks;
			std::memset(_inline.index, 0, sizeof _inline.index);
			_index = _inline.index;
			_mask = kInlineBuckets - 1;
			_pool_at = _inline.names;
			_pool_left = sizeof _inline.names;
		}
	}
	name_table(const name_table&) = delete;
	name_table& operator=(const name_table&) = delete;
	~name_table() { release(); }

	[[nodiscard]] std::size_t size() const noexcept { return _live; }
	[[nodiscard]] bool empty() const noexcept { return _live == 0; }

	// The value under `name`, or null.
	// An empty table answers before hashing: the alias and function tables are
	// asked about every command word and are empty in most scripts.
	[[nodiscard]] T* find(std::string_view name) noexcept {
		if (_live == 0)
			return nullptr;
		return find_hashed(name, fold(hash_bytes(name)));
	}
	[[nodiscard]] const T* find(std::string_view name) const noexcept {
		return const_cast<name_table*>(this)->find(name);
	}

	// The value under `name`, built from `args` when there was none. `.second`
	// says whether it was built.
	template <typename... Args>
	std::pair<T*, bool> try_emplace(std::string_view name, Args&&... args) {
		const std::uint32_t hash = fold(hash_bytes(name));
		if (T* const found = find_hashed(name, hash))
			return {found, false};
		return {insert_new(name, hash, std::forward<Args>(args)...), true};
	}

	// The value under `name`, default-built when there was none.
	T& operator[](std::string_view name) { return *try_emplace(name).first; }

	// The value under `name`, assigned from `value` or built from it.
	template <typename U>
	T& insert_or_assign(std::string_view name, U&& value) {
		const std::uint32_t hash = fold(hash_bytes(name));
		if (T* const found = find_hashed(name, hash)) {
			*found = std::forward<U>(value);
			return *found;
		}
		return *insert_new(name, hash, std::forward<U>(value));
	}

	// Removes the entry `value` points at, which must be live in this table.
	void erase(T* value) noexcept {
		slot& s = slot_of(value);
		unlink(s);
		s.value.~T();
		s.live = false;
		s.next_free = _free;
		_free = s.id;
		--_live;
	}

	// Removes `name`; false when there was none.
	bool erase(std::string_view name) noexcept {
		T* const found = find(name);
		if (found == nullptr)
			return false;
		erase(found);
		return true;
	}

	// The name the entry at `value` is filed under. Good for as long as the
	// entry is.
	[[nodiscard]] static std::string_view name_of(const T* value) noexcept {
		const slot& s = slot_of(const_cast<T*>(value));
		return {s.name, s.name_size};
	}

	// Index room for `count` entries in all, so a batch of inserts rehashes at
	// most once. Never shrinks.
	void reserve(std::size_t count) {
		std::size_t wanted = _index == nullptr ? kMinimumBuckets : _mask + 1;
		while (count * 2 > wanted)
			wanted *= 2;
		if (_index == nullptr || wanted > _mask + 1)
			rehash(wanted);
	}

	// `visit(name, value)` for every entry, in slot order. The visitor must not
	// insert or erase.
	template <typename Visit>
	void for_each(Visit&& visit) {
		for (std::uint32_t id = 0; id < _used; ++id) {
			slot& s = slot_at(id);
			if (s.live)
				visit(std::string_view{s.name, s.name_size}, s.value);
		}
	}
	template <typename Visit>
	void for_each(Visit&& visit) const {
		for (std::uint32_t id = 0; id < _used; ++id) {
			const slot& s = slot_at(id);
			if (s.live)
				visit(std::string_view{s.name, s.name_size}, static_cast<const T&>(s.value));
		}
	}

	// Every entry gone; chunks, name storage and the index are kept.
	void clear() noexcept {
		for (std::uint32_t id = 0; id < _used; ++id) {
			slot& s = slot_at(id);
			if (s.live) {
				s.value.~T();
				s.live = false;
			}
		}
		// The free list is rebuilt so the lowest ids come back first.
		_free = kNone;
		for (std::uint32_t id = _used; id-- > 0;) {
			slot_at(id).next_free = _free;
			_free = id;
		}
		if (_index != nullptr)
			std::memset(_index, 0, (_mask + 1) * sizeof(std::uint64_t));
		_live = 0;
	}

private:
	static constexpr std::uint32_t kNone = UINT32_MAX;
	static constexpr std::size_t kMinimumBuckets = 16;
	static constexpr std::size_t kPoolBlock = 1024;

	// The value is FIRST, so a `T*` and its slot are one address: `slot_of` is
	// a cast.
	struct slot {
		slot() noexcept {}
		~slot() {}
		union {
			T value;
		};
		char* name = inline_name;     // inline_name, or a region of the name pool
		std::uint32_t name_size = 0;
		std::uint32_t name_capacity = kInlineName;
		std::uint32_t hash = 0;
		std::uint32_t id = 0;
		std::uint32_t next_free = kNone;  // while dead
		bool live = false;
		char inline_name[kInlineName];
	};

	static constexpr std::size_t kInlineBuckets =
		InlineChunks == 0 ? 1 : std::size_t{InlineChunks} * kChunkSlots * 2;

	// What InlineChunks puts in the object. Raw bytes for the slots: they are
	// built when the table first hands them out, as a heap chunk's are.
	struct inline_storage {
		alignas(slot) unsigned char slots[InlineChunks * kChunkSlots * sizeof(slot)];
		slot* chunks[InlineChunks];
		std::uint64_t index[kInlineBuckets];
		alignas(std::max_align_t) char names[kPoolBlock];
	};
	struct no_inline_storage {
		static constexpr slot** chunks = nullptr;
		static constexpr std::uint64_t* index = nullptr;
		static constexpr char* names = nullptr;
	};
	using storage = std::conditional_t<InlineChunks == 0, no_inline_storage, inline_storage>;

	[[nodiscard]] static std::uint32_t fold(std::uint64_t hash) noexcept {
		return static_cast<std::uint32_t>(hash ^ (hash >> 32));
	}

	[[nodiscard]] static slot& slot_of(T* value) noexcept {
		return *reinterpret_cast<slot*>(value);
	}

	[[nodiscard]] slot& slot_at(std::uint32_t id) noexcept {
		return _chunks[id >> kChunkShift][id & (kChunkSlots - 1)];
	}
	[[nodiscard]] const slot& slot_at(std::uint32_t id) const noexcept {
		return _chunks[id >> kChunkShift][id & (kChunkSlots - 1)];
	}

	// A bucket is the hash in the high half and the slot id plus one in the low,
	// so zero is empty.
	[[nodiscard]] static std::uint64_t bucket(std::uint32_t hash, std::uint32_t id) noexcept {
		return (static_cast<std::uint64_t>(hash) << 32) | (static_cast<std::uint64_t>(id) + 1);
	}

	[[nodiscard]] T* find_hashed(std::string_view name, std::uint32_t hash) noexcept {
		if (_live == 0)
			return nullptr;
		for (std::size_t at = hash & _mask;; at = (at + 1) & _mask) {
			const std::uint64_t b = _index[at];
			if (b == 0)
				return nullptr;
			if (static_cast<std::uint32_t>(b >> 32) != hash)
				continue;
			slot& s = slot_at(static_cast<std::uint32_t>(b) - 1);
			if (s.name_size == name.size() && same_bytes(s.name, name.data(), name.size()))
				return &s.value;
		}
	}

	// memcmp's answer without its call for a name of up to 16 bytes, by the
	// overlapping loads hash_bytes uses: a hit on `i` was otherwise a library
	// call to compare one byte. Both sides hold `n` bytes, so no load strays.
	[[nodiscard]] static bool same_bytes(const char* a, const char* b, std::size_t n) noexcept {
		if (n > 16)
			return std::memcmp(a, b, n) == 0;
		const auto* x = reinterpret_cast<const unsigned char*>(a);
		const auto* y = reinterpret_cast<const unsigned char*>(b);
		if (n >= 8)
			return hash_detail::read64(x) == hash_detail::read64(y) &&
			       hash_detail::read64(x + n - 8) == hash_detail::read64(y + n - 8);
		if (n >= 4)
			return hash_detail::read32(x) == hash_detail::read32(y) &&
			       hash_detail::read32(x + n - 4) == hash_detail::read32(y + n - 4);
		for (std::size_t k = 0; k < n; ++k)
			if (x[k] != y[k])
				return false;
		return true;
	}

	template <typename... Args>
	T* insert_new(std::string_view name, std::uint32_t hash, Args&&... args) {
		if (_index == nullptr || (_live + 1) * 2 > _mask + 1)
			reserve(_live + 1);
		slot& s = take_slot();
		if (name.size() > s.name_capacity) {
			const std::size_t room = std::bit_ceil(name.size());
			s.name = pool_take(room);
			s.name_capacity = static_cast<std::uint32_t>(room);
		}
		// Built before the slot leaves the free list, so a throwing constructor
		// leaves the table as it was.
		::new (static_cast<void*>(&s.value)) T(std::forward<Args>(args)...);
		_free = s.next_free;
		if (!name.empty())
			std::memcpy(s.name, name.data(), name.size());
		s.name_size = static_cast<std::uint32_t>(name.size());
		s.hash = hash;
		s.live = true;
		++_live;
		place(bucket(hash, s.id));
		return &s.value;
	}

	// The slot the next insert takes: the free list's head, or a new one. It
	// stays on the free list until the insert succeeds.
	slot& take_slot() {
		if (_free != kNone)
			return slot_at(_free);
		const std::uint32_t id = _used;
		if ((id & (kChunkSlots - 1)) == 0) {
			const std::uint32_t chunk = id >> kChunkShift;
			if (chunk >= InlineChunks) {
				if (chunk == _chunk_capacity)
					grow_chunk_list();
				_chunks[chunk] = static_cast<slot*>(take_block(kChunkSlots * sizeof(slot)));
			}
			for (std::uint32_t k = 0; k < kChunkSlots; ++k)
				::new (static_cast<void*>(_chunks[chunk] + k)) slot{};
		}
		slot& s = slot_at(id);
		s.id = id;
		s.next_free = kNone;
		_free = id;
		++_used;
		return s;
	}

	void grow_chunk_list() {
		const std::uint32_t grown = _chunk_capacity < 4 ? 8 : _chunk_capacity * 2;
		auto* const fresh = static_cast<slot**>(take_block(grown * sizeof(slot*)));
		if (_chunk_capacity != 0)
			std::memcpy(fresh, _chunks, _chunk_capacity * sizeof(slot*));
		if (_chunks != storage_chunks())
			tl::free(_chunks);
		_chunks = fresh;
		_chunk_capacity = grown;
	}

	[[nodiscard]] static void* take_block(std::size_t bytes) {
		void* const block = tl::alloc(bytes);
		if (block == nullptr)
			throw std::bad_alloc{};
		return block;
	}

	// `bytes` (a power of two) from the name pool. A heap block's first word
	// links it to the block before, for release().
	char* pool_take(std::size_t bytes) {
		if (bytes > _pool_left) {
			const std::size_t block = bytes + sizeof(void*) > kPoolBlock ? bytes + sizeof(void*)
			                                                             : kPoolBlock;
			char* const fresh = static_cast<char*>(take_block(block));
			std::memcpy(fresh, &_pool_blocks, sizeof(void*));
			_pool_blocks = fresh;
			_pool_at = fresh + sizeof(void*);
			_pool_left = block - sizeof(void*);
		}
		char* const at = _pool_at;
		_pool_at += bytes;
		_pool_left -= bytes;
		return at;
	}

	void place(std::uint64_t b) noexcept {
		std::size_t at = static_cast<std::uint32_t>(b >> 32) & _mask;
		while (_index[at] != 0)
			at = (at + 1) & _mask;
		_index[at] = b;
	}

	// The bucket of `s` out of the index, by backward shift: every later bucket
	// of the same run that may move into the hole does, so a probe never meets
	// a gap that a deleted entry left.
	void unlink(const slot& s) noexcept {
		const std::uint64_t mine = bucket(s.hash, s.id);
		std::size_t hole = s.hash & _mask;
		while (_index[hole] != mine)
			hole = (hole + 1) & _mask;
		for (std::size_t at = (hole + 1) & _mask;; at = (at + 1) & _mask) {
			const std::uint64_t b = _index[at];
			if (b == 0)
				break;
			const std::size_t home = static_cast<std::uint32_t>(b >> 32) & _mask;
			// It stays when its home is cyclically in (hole, at].
			const bool stays = hole <= at ? (hole < home && home <= at) : (hole < home || home <= at);
			if (stays)
				continue;
			_index[hole] = b;
			hole = at;
		}
		_index[hole] = 0;
	}

	void rehash(std::size_t buckets) {
		auto* const fresh = static_cast<std::uint64_t*>(take_block(buckets * sizeof(std::uint64_t)));
		std::memset(fresh, 0, buckets * sizeof(std::uint64_t));
		std::uint64_t* const old = _index;
		const std::size_t old_buckets = old == nullptr ? 0 : _mask + 1;
		_index = fresh;
		_mask = buckets - 1;
		for (std::size_t at = 0; at < old_buckets; ++at)
			if (old[at] != 0)
				place(old[at]);
		if (old != storage_index())
			tl::free(old);
	}

	void release() noexcept {
		for (std::uint32_t id = 0; id < _used; ++id) {
			slot& s = slot_at(id);
			if (s.live)
				s.value.~T();
		}
		const std::uint32_t chunks = (_used + kChunkSlots - 1) >> kChunkShift;
		for (std::uint32_t c = InlineChunks; c < chunks; ++c)
			tl::free(_chunks[c]);
		if (_chunks != storage_chunks())
			tl::free(_chunks);
		if (_index != storage_index())
			tl::free(_index);
		while (_pool_blocks != nullptr) {
			char* next;
			std::memcpy(&next, _pool_blocks, sizeof(void*));
			tl::free(_pool_blocks);
			_pool_blocks = next;
		}
	}

	[[nodiscard]] slot** storage_chunks() noexcept { return _inline.chunks; }
	[[nodiscard]] std::uint64_t* storage_index() noexcept { return _inline.index; }

	std::uint64_t* _index = nullptr;
	std::size_t _mask = 0;
	slot** _chunks = nullptr;
	std::uint32_t _chunk_capacity = 0;
	std::uint32_t _used = 0;   // slots ever handed out; ids [0, _used)
	std::uint32_t _live = 0;
	std::uint32_t _free = kNone;
	char* _pool_at = nullptr;
	std::size_t _pool_left = 0;
	char* _pool_blocks = nullptr;  // the heap blocks of the name pool, newest first
	[[no_unique_address]] storage _inline;
};

} // namespace lesh::tl
