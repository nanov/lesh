#pragma once

// APPEND-ONLY BYTES THAT NEVER MOVE (#350 stage 5).
//
// `keep(bytes)` copies `bytes` in and returns a view of the copy, and that view
// is good until this object is destroyed - whatever is kept after it. The bytes
// live in a chain of blocks from `tl::alloc`; a block that is full is left where
// it is and the next one is twice its size (1 MB at most, or the one value that
// does not fit), so nothing is ever copied twice and nothing a view points at is
// ever freed early.
//
// That is the whole contract, and it is what the history store needs: a
// command's text is written once, read by any number of walks and held
// cursors, and freed with the store's own session tier, never one at a time.
// There is no erase; bytes a caller stops using stay until the object goes.
//
// The first block is allocated on the first `keep`, so an object that is never
// written to costs nothing.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstring>
#include <new>
#include <string_view>

namespace lesh::tl {

class stable_bytes {
public:
	stable_bytes() noexcept = default;
	stable_bytes(const stable_bytes&) = delete;
	stable_bytes& operator=(const stable_bytes&) = delete;

	stable_bytes(stable_bytes&& other) noexcept
		: _head(other._head), _bytes_kept(other._bytes_kept) {
		other._head = nullptr;
		other._bytes_kept = 0;
	}

	stable_bytes& operator=(stable_bytes&& other) noexcept {
		if (this != &other) {
			release();
			_head = other._head;
			_bytes_kept = other._bytes_kept;
			other._head = nullptr;
			other._bytes_kept = 0;
		}
		return *this;
	}

	~stable_bytes() { release(); }

	// A copy of `bytes` that stays where it is for this object's lifetime. An
	// empty input is an empty view and takes no space.
	[[nodiscard]] std::string_view keep(std::string_view bytes) {
		if (bytes.empty())
			return {};
		if (_head == nullptr || _head->capacity - _head->used < bytes.size())
			add_block(bytes.size());
		char* const at = _head->bytes() + _head->used;
		std::memcpy(at, bytes.data(), bytes.size());
		_head->used += bytes.size();
		_bytes_kept += bytes.size();
		return {at, bytes.size()};
	}

	// Bytes kept so far, not counting the unused tail of each block.
	[[nodiscard]] std::size_t bytes_kept() const noexcept { return _bytes_kept; }

private:
	struct block {
		block* next;
		std::size_t capacity;
		std::size_t used;
		[[nodiscard]] char* bytes() noexcept { return reinterpret_cast<char*>(this + 1); }
	};

	static constexpr std::size_t k_first_block = 4096 - sizeof(block);
	static constexpr std::size_t k_largest_doubling = std::size_t{1} << 20;

	void add_block(std::size_t needed) {
		std::size_t capacity = _head == nullptr ? k_first_block
		                       : _head->capacity >= k_largest_doubling
		                           ? _head->capacity
		                           : _head->capacity * 2;
		if (capacity < needed)
			capacity = needed;
		void* const raw = tl::alloc(sizeof(block) + capacity);
		if (raw == nullptr)
			throw std::bad_alloc{};
		_head = ::new (raw) block{_head, capacity, 0};
	}

	void release() noexcept {
		while (_head != nullptr) {
			block* const next = _head->next;
			tl::free(_head);
			_head = next;
		}
	}

	block* _head = nullptr;
	std::size_t _bytes_kept = 0;
};

} // namespace lesh::tl
