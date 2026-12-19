#pragma once

// GROWABLE BYTES THAT ALSO WORK IN CONSTANT EVALUATION (#350 stage 6c).
//
// The prompt engine runs one template scanner at two times: at run time, when
// `prompt` sets a template, and at compile time, when `compile<"{path}> ">()`
// turns the shipped default into a value and the `static_assert`s render it.
// Its scratch bytes and a module's sink were `std::string`, the one owning
// string that C++20 lets a constant expression allocate. `tl::small_string`
// cannot be one: its representation is a union read through its tag byte, and
// its block comes from `tl::alloc`, which no constant expression may call.
//
// So this is the plainest shape that can: a pointer, a size and a capacity.
// Under constant evaluation the block comes from `std::allocator<char>`, which
// is what a constant expression may allocate with, and must be released before
// the evaluation ends (every user here is a local or a member of a local). At
// run time it comes from `tl::alloc`, like every other leshtl block. Growth at
// least doubles. `clear` keeps the block, so a sink reserved once and reset per
// render never allocates again.
//
// Not NUL-terminated: nothing that uses it hands its bytes to C.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <type_traits>

namespace lesh::tl {

class constexpr_string {
public:
	using size_type = std::size_t;

	constexpr constexpr_string() noexcept = default;
	constexpr constexpr_string(std::string_view text) { append(text); }
	constexpr constexpr_string(const constexpr_string& other) { append(other.view()); }
	constexpr constexpr_string(constexpr_string&& other) noexcept
		: _data(other._data), _size(other._size), _capacity(other._capacity) {
		other._data = nullptr;
		other._size = 0;
		other._capacity = 0;
	}
	constexpr constexpr_string& operator=(const constexpr_string& other) {
		if (this != &other)
			assign(other.view());
		return *this;
	}
	constexpr constexpr_string& operator=(constexpr_string&& other) noexcept {
		if (this != &other) {
			release(_data, _capacity);
			_data = other._data;
			_size = other._size;
			_capacity = other._capacity;
			other._data = nullptr;
			other._size = 0;
			other._capacity = 0;
		}
		return *this;
	}
	constexpr ~constexpr_string() { release(_data, _capacity); }

	[[nodiscard]] constexpr size_type size() const noexcept { return _size; }
	[[nodiscard]] constexpr size_type capacity() const noexcept { return _capacity; }
	[[nodiscard]] constexpr bool empty() const noexcept { return _size == 0; }
	[[nodiscard]] constexpr const char* data() const noexcept { return _data; }
	[[nodiscard]] constexpr char* data() noexcept { return _data; }
	[[nodiscard]] constexpr std::string_view view() const noexcept {
		return _size == 0 ? std::string_view{} : std::string_view{_data, _size};
	}
	constexpr operator std::string_view() const noexcept { return view(); }

	constexpr constexpr_string& assign(std::string_view text) {
		_size = 0;
		return append(text);
	}
	constexpr constexpr_string& append(std::string_view text) {
		// A source inside this string survives the move to a bigger block: the
		// new block is filled before the old one is released.
		reserve_grown(_size + text.size(), text);
		return *this;
	}
	constexpr constexpr_string& append(const char* bytes, size_type count) {
		return append(std::string_view{bytes, count});
	}
	constexpr constexpr_string& push_back(char one) {
		if (_size == _capacity)
			grow(_size + 1, {});
		_data[_size++] = one;
		return *this;
	}
	constexpr void clear() noexcept { _size = 0; }
	constexpr void reserve(size_type wanted) {
		if (wanted > _capacity)
			grow(wanted, {});
	}

	friend constexpr bool operator==(const constexpr_string& a, std::string_view b) noexcept {
		return a.view() == b;
	}

private:
	// Makes room for `wanted` bytes, then appends `tail` - which may point into
	// this string's own bytes - at the old end.
	constexpr void reserve_grown(size_type wanted, std::string_view tail) {
		if (wanted > _capacity) {
			grow(wanted, tail);
			return;
		}
		for (size_type at = 0; at < tail.size(); ++at)
			_data[_size + at] = tail[at];
		_size += tail.size();
	}

	constexpr void grow(size_type wanted, std::string_view tail) {
		size_type next = _capacity * 2;
		if (next < wanted)
			next = wanted;
		if (next < 32)
			next = 32;
		char* const fresh = allocate(next);
		for (size_type at = 0; at < _size; ++at)
			fresh[at] = _data[at];
		for (size_type at = 0; at < tail.size(); ++at)
			fresh[_size + at] = tail[at];
		release(_data, _capacity);
		_data = fresh;
		_size += tail.size();
		_capacity = next;
	}

	static constexpr char* allocate(size_type count) {
		if (std::is_constant_evaluated()) {
			// Every byte begins its lifetime here, so the plain writes below are
			// writes to live objects, which is all a constant expression allows.
			char* const block = std::allocator<char>{}.allocate(count);
			for (size_type at = 0; at < count; ++at)
				std::construct_at(block + at, '\0');
			return block;
		}
		char* const block = static_cast<char*>(tl::alloc(count));
		if (block == nullptr)
			std::abort();   // out of memory is fatal: lesh builds without exceptions
		return block;
	}
	static constexpr void release(char* block, size_type count) noexcept {
		if (block == nullptr)
			return;
		if (std::is_constant_evaluated())
			std::allocator<char>{}.deallocate(block, count);
		else
			tl::free(block);
	}

	char* _data = nullptr;
	size_type _size = 0;
	size_type _capacity = 0;
};

} // namespace lesh::tl
