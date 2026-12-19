#pragma once

// OWNED BYTES WITH A NUL AFTER THEM (#350 stage 5): what `std::string` was in
// src/ where a string is a value someone keeps - a path, a message - rather
// than something built per word on a hot path (those are on the arena already).
//
// Bytes, not text: a NUL or invalid UTF-8 inside is kept, `size()` counts
// bytes, and `c_str()` is only a C string up to the first NUL inside, like
// `std::string`'s. The block is from `tl::alloc`. No small-string buffer: the
// values this replaces are paths and diagnostics, built a handful of times per
// process, and an SSO would make every one of them a branch.
//
// Converts implicitly to `std::string_view`, which is how it is read and
// compared - and how a `std::string` (a test's, or an unmigrated caller's)
// gets in, through the explicit constructor or `assign`.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

namespace lesh::tl {

class string {
public:
	string() noexcept = default;
	explicit string(std::string_view text) { assign(text); }

	string(const string& other) { assign(other.view()); }
	string(string&& other) noexcept
		: _data(other._data), _size(other._size), _capacity(other._capacity) {
		other._data = nullptr;
		other._size = 0;
		other._capacity = 0;
	}

	string& operator=(const string& other) {
		if (this != &other)
			assign(other.view());
		return *this;
	}
	string& operator=(string&& other) noexcept {
		if (this != &other) {
			tl::free(_data);
			_data = other._data;
			_size = other._size;
			_capacity = other._capacity;
			other._data = nullptr;
			other._size = 0;
			other._capacity = 0;
		}
		return *this;
	}
	string& operator=(std::string_view text) {
		assign(text);
		return *this;
	}

	~string() { tl::free(_data); }

	[[nodiscard]] std::size_t size() const noexcept { return _size; }
	[[nodiscard]] bool empty() const noexcept { return _size == 0; }
	[[nodiscard]] const char* data() const noexcept { return _data != nullptr ? _data : ""; }
	[[nodiscard]] char* data() noexcept { return _data; }
	// Always NUL-terminated, and "" for an empty string that never allocated.
	[[nodiscard]] const char* c_str() const noexcept { return data(); }
	[[nodiscard]] std::string_view view() const noexcept { return {data(), _size}; }
	operator std::string_view() const noexcept { return view(); }

	[[nodiscard]] char operator[](std::size_t at) const noexcept { return _data[at]; }
	[[nodiscard]] char back() const noexcept { return _data[_size - 1]; }

	string& assign(std::string_view text) {
		// `text` may be a view of these very bytes; `memmove` and a reserve that
		// only grows keep that safe.
		if (text.size() > _capacity) {
			string fresh;
			fresh.reserve(text.size());
			std::memcpy(fresh._data, text.data(), text.size());
			fresh._size = text.size();
			fresh._data[fresh._size] = '\0';
			*this = std::move(fresh);
			return *this;
		}
		if (!text.empty())
			std::memmove(_data, text.data(), text.size());
		_size = text.size();
		if (_data != nullptr)
			_data[_size] = '\0';
		return *this;
	}

	string& append(std::string_view text) {
		if (text.empty())
			return *this;
		if (_size + text.size() > _capacity) {
			// Grown into a fresh block before the copy, so `text` may still
			// point into the old one.
			std::size_t next = _capacity < 16 ? 32 : _capacity * 2;
			if (next < _size + text.size())
				next = _size + text.size();
			char* const fresh = allocate(next);
			if (_size != 0)
				std::memcpy(fresh, _data, _size);
			std::memcpy(fresh + _size, text.data(), text.size());
			tl::free(_data);
			_data = fresh;
			_capacity = next;
		} else {
			std::memmove(_data + _size, text.data(), text.size());
		}
		_size += text.size();
		_data[_size] = '\0';
		return *this;
	}

	string& append(const char* bytes, std::size_t count) { return append(std::string_view{bytes, count}); }
	string& push_back(char one) { return append(std::string_view{&one, 1}); }
	string& operator+=(std::string_view text) { return append(text); }
	string& operator+=(char one) { return push_back(one); }

	void reserve(std::size_t wanted) {
		if (wanted <= _capacity)
			return;
		char* const fresh = allocate(wanted);
		if (_size != 0)
			std::memcpy(fresh, _data, _size);
		fresh[_size] = '\0';
		tl::free(_data);
		_data = fresh;
		_capacity = wanted;
	}

	void clear() noexcept {
		_size = 0;
		if (_data != nullptr)
			_data[0] = '\0';
	}

	// Cut to `wanted` bytes, or grown with NULs to it.
	void resize(std::size_t wanted) {
		if (wanted > _size) {
			reserve(wanted);
			std::memset(_data + _size, 0, wanted - _size);
		}
		_size = wanted;
		if (_data != nullptr)
			_data[_size] = '\0';
	}

	void pop_back() noexcept {
		--_size;
		_data[_size] = '\0';
	}

	[[nodiscard]] std::size_t capacity() const noexcept { return _capacity; }
	[[nodiscard]] const char* begin() const noexcept { return data(); }
	[[nodiscard]] const char* end() const noexcept { return data() + _size; }

	friend bool operator==(const string& a, std::string_view b) noexcept { return a.view() == b; }
	friend bool operator==(const string& a, const string& b) noexcept { return a.view() == b.view(); }

private:
	// One more byte than asked for: the NUL.
	static char* allocate(std::size_t capacity) {
		char* const block = static_cast<char*>(tl::alloc(capacity + 1));
		if (block == nullptr)
			throw std::bad_alloc{};
		return block;
	}

	char* _data = nullptr;
	std::size_t _size = 0;
	std::size_t _capacity = 0;
};

// `left + right`, for the paths built from a directory and a file name.
[[nodiscard]] inline string concat(std::string_view left, std::string_view right) {
	string out;
	out.reserve(left.size() + right.size());
	out.append(left);
	out.append(right);
	return out;
}

} // namespace lesh::tl
