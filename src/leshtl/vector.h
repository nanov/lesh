#pragma once

// A GROWABLE ARRAY ON THE ENTRY POINT (#350 stage 5): what `std::vector` was
// used for in src/, with its block from `tl::alloc`.
//
// Deliberately a subset. Append at the end, remove from the end, index,
// iterate, reserve, resize and clear - the operations the history store and its
// files use. No allocator parameter, no `insert` in the middle, no
// `shrink_to_fit`: a caller that needs one of those has a different shape and
// should say so.
//
// GROWTH RELOCATES. An element's address is stable only until the next call
// that can grow the array (`push_back`, `emplace_back`, `reserve`, `resize`),
// exactly as `std::vector`'s. A reader that must keep its place across growth
// keeps an INDEX, which is what the history store's walks do. A type that needs
// stable addresses wants `name_table`'s chunks or `stable_bytes`, not this.
//
// Copyable, because `std::vector` was and a value type that holds one should
// not lose its copy for this; the copy is deep and exact-sized.

#include "leshtl/heap.h"

#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <type_traits>
#include <utility>

namespace lesh::tl {

template <typename T>
class vector {
	// T may be incomplete where the vector is declared, as std::vector allows
	// (a member of a class that the element type's header only names); the
	// alignment is checked where a block is taken.
public:
	using value_type = T;
	using size_type = std::size_t;
	using iterator = T*;
	using const_iterator = const T*;
	using reference = T&;
	using const_reference = const T&;

	vector() noexcept = default;

	// `count` value-initialised elements, or `count` copies of `value` (#350
	// stage 6c: what `std::vector`'s two sized constructors did for the UI).
	explicit vector(size_type count) { resize(count); }
	vector(size_type count, const T& value) { assign(count, value); }

	// A copy of [first, last), from any input range of T-convertible values.
	template <typename It>
		requires(!std::is_integral_v<It>)
	vector(It first, It last) {
		for (; first != last; ++first)
			emplace_back(*first);
	}

	vector(std::initializer_list<T> items) {
		reserve(items.size());
		for (const T& one : items)
			push_back(one);
	}

	vector(const vector& other) {
		reserve(other._size);
		for (size_type at = 0; at < other._size; ++at)
			::new (static_cast<void*>(_data + at)) T(other._data[at]);
		_size = other._size;
	}

	vector(vector&& other) noexcept
		: _data(other._data), _size(other._size), _capacity(other._capacity) {
		other._data = nullptr;
		other._size = 0;
		other._capacity = 0;
	}

	vector& operator=(const vector& other) {
		if (this != &other) {
			vector copy{other};
			swap(copy);
		}
		return *this;
	}

	vector& operator=(vector&& other) noexcept {
		if (this != &other) {
			release();
			_data = other._data;
			_size = other._size;
			_capacity = other._capacity;
			other._data = nullptr;
			other._size = 0;
			other._capacity = 0;
		}
		return *this;
	}

	~vector() { release(); }

	[[nodiscard]] size_type size() const noexcept { return _size; }
	[[nodiscard]] size_type capacity() const noexcept { return _capacity; }
	[[nodiscard]] bool empty() const noexcept { return _size == 0; }

	[[nodiscard]] T* data() noexcept { return _data; }
	[[nodiscard]] const T* data() const noexcept { return _data; }

	[[nodiscard]] iterator begin() noexcept { return _data; }
	[[nodiscard]] iterator end() noexcept { return _data + _size; }
	[[nodiscard]] const_iterator begin() const noexcept { return _data; }
	[[nodiscard]] const_iterator end() const noexcept { return _data + _size; }

	[[nodiscard]] reference operator[](size_type at) noexcept { return _data[at]; }
	[[nodiscard]] const_reference operator[](size_type at) const noexcept { return _data[at]; }
	[[nodiscard]] reference front() noexcept { return _data[0]; }
	[[nodiscard]] const_reference front() const noexcept { return _data[0]; }
	[[nodiscard]] reference back() noexcept { return _data[_size - 1]; }
	[[nodiscard]] const_reference back() const noexcept { return _data[_size - 1]; }

	void push_back(const T& one) { emplace_back(one); }
	void push_back(T&& one) { emplace_back(std::move(one)); }

	template <typename... Args>
	reference emplace_back(Args&&... args) {
		if (_size == _capacity) [[unlikely]]
			return emplace_back_grown(std::forward<Args>(args)...);
		::new (static_cast<void*>(_data + _size)) T(std::forward<Args>(args)...);
		return _data[_size++];
	}

	// Appends `count` elements copied from `first`. For trivially copyable
	// elements this is one `memcpy`, which is what a byte buffer wants.
	void append(const T* first, size_type count) {
		if (count == 0)
			return;
		if (_size + count > _capacity) {
			// `first` may point into this array; copy it out of harm's way.
			if (first >= _data && first < _data + _size) {
				vector copy;
				copy.append(first, count);
				append(copy.data(), copy.size());
				return;
			}
			grow(_size + count);
		}
		if constexpr (std::is_trivially_copyable_v<T>) {
			std::memcpy(static_cast<void*>(_data + _size), first, count * sizeof(T));
		} else {
			for (size_type at = 0; at < count; ++at)
				::new (static_cast<void*>(_data + _size + at)) T(first[at]);
		}
		_size += count;
	}

	void pop_back() noexcept {
		--_size;
		_data[_size].~T();
	}

	void reserve(size_type wanted) {
		if (wanted > _capacity)
			relocate(wanted);
	}

	// Grows with value-initialised elements, or destroys the tail.
	void resize(size_type wanted) {
		if (wanted < _size) {
			truncate(wanted);
			return;
		}
		reserve(wanted);
		for (size_type at = _size; at < wanted; ++at)
			::new (static_cast<void*>(_data + at)) T();
		_size = wanted;
	}

	// Destroys the elements from `wanted` on. The capacity stays.
	void truncate(size_type wanted) noexcept {
		while (_size > wanted)
			pop_back();
	}

	void clear() noexcept { truncate(0); }

	// `count` copies of `value`, and nothing else. The capacity stays, and it
	// grows the way `std::vector::assign` grows - to at least twice what it
	// held - so a size that goes back and forth settles instead of reallocating.
	void assign(size_type count, const T& value) {
		if (count > _capacity) {
			const size_type doubled = 2 * _capacity;
			reserve(count > doubled ? count : doubled);
		}
		const size_type kept = count < _size ? count : _size;
		for (size_type at = 0; at < kept; ++at)
			_data[at] = value;
		truncate(count);
		for (size_type at = _size; at < count; ++at)
			::new (static_cast<void*>(_data + at)) T(value);
		_size = count;
	}

	// Removes [first, last), moving the tail down over it; returns where the
	// tail now starts. O(tail): for the cold lists that need it (a registered
	// builtin removed, a directory-stack entry popped from the middle).
	iterator erase(const_iterator first, const_iterator last) {
		T* const to = _data + (first - _data);
		const size_type gone = static_cast<size_type>(last - first);
		if (gone == 0)
			return to;
		T* const from = to + gone;
		for (T* at = from; at != _data + _size; ++at)
			*(at - gone) = std::move(*at);
		truncate(_size - gone);
		return to;
	}
	iterator erase(const_iterator at) { return erase(at, at + 1); }

	// Inserts `one` before `at`, moving the tail up by one. O(tail), as `erase`.
	iterator insert(const_iterator at, T one) {
		const size_type index = static_cast<size_type>(at - _data);
		emplace_back(std::move(one));
		for (size_type i = _size - 1; i > index; --i)
			std::swap(_data[i], _data[i - 1]);
		return _data + index;
	}

	// Replaces the contents with a copy of [first, last), which must not be this
	// vector's own elements (#350 stage 6c).
	template <typename It>
		requires(!std::is_integral_v<It>)
	void assign(It first, It last) {
		clear();
		for (; first != last; ++first)
			emplace_back(*first);
	}

	// Inserts a copy of [first, last) before `at`. The range must not be this
	// vector's own elements (#350 stage 6c).
	template <typename It>
		requires(!std::is_integral_v<It>)
	iterator insert(const_iterator at, It first, It last) {
		const size_type index = static_cast<size_type>(at - _data);
		const size_type old_size = _size;
		for (; first != last; ++first)
			emplace_back(*first);
		rotate_tail(index, old_size);
		return _data + index;
	}

	// Back to front, for the callers that walked a `std::vector` newest first.
	[[nodiscard]] std::reverse_iterator<iterator> rbegin() noexcept {
		return std::reverse_iterator<iterator>{end()};
	}
	[[nodiscard]] std::reverse_iterator<iterator> rend() noexcept {
		return std::reverse_iterator<iterator>{begin()};
	}
	[[nodiscard]] std::reverse_iterator<const_iterator> rbegin() const noexcept {
		return std::reverse_iterator<const_iterator>{end()};
	}
	[[nodiscard]] std::reverse_iterator<const_iterator> rend() const noexcept {
		return std::reverse_iterator<const_iterator>{begin()};
	}

	void swap(vector& other) noexcept {
		std::swap(_data, other._data);
		std::swap(_size, other._size);
		std::swap(_capacity, other._capacity);
	}

	friend bool operator==(const vector& a, const vector& b) {
		if (a._size != b._size)
			return false;
		for (size_type at = 0; at < a._size; ++at)
			if (!(a._data[at] == b._data[at]))
				return false;
		return true;
	}

private:
	// emplace_back when the array is full. The argument may live in this array
	// (`v.push_back(v[0])`): build the element first, then grow, then move it in.
	//
	// OUT OF LINE ON PURPOSE (#350 stage 6d). Inlined, the temporary `made` sits
	// in the CALLER's frame on every path. An element with a char array in it
	// (a `small_string`) then gives the caller a stack protector under
	// -fstack-protector-strong, Apple clang's default: a canary stored on entry
	// and checked on exit of every call, grow or not. That is what made
	// `apply_prefix` 20 instructions dearer per call once `tl::out_of_memory`
	// stopped this path from throwing and it became small enough to inline.
	template <typename... Args>
	[[gnu::noinline]] reference emplace_back_grown(Args&&... args) {
		T made(std::forward<Args>(args)...);
		grow(_size + 1);
		::new (static_cast<void*>(_data + _size)) T(std::move(made));
		return _data[_size++];
	}

	// Brings [middle, _size) down in front of [index, middle): what an `insert`
	// appended lands at `index`, and what was there follows it.
	void rotate_tail(size_type index, size_type middle) {
		if (index == middle || middle == _size)
			return;
		// Three reversals: no extra storage, every element moved by swap.
		reverse_range(_data + index, _data + middle);
		reverse_range(_data + middle, _data + _size);
		reverse_range(_data + index, _data + _size);
	}
	static void reverse_range(T* first, T* last) noexcept {
		while (first != last && first != --last) {
			std::swap(*first, *last);
			++first;
		}
	}

	void grow(size_type needed) {
		size_type next = _capacity == 0 ? 8 : _capacity * 2;
		if (next < needed)
			next = needed;
		relocate(next);
	}

	void relocate(size_type wanted) {
		static_assert(alignof(T) <= alignof(std::max_align_t),
		              "the block is only aligned to max_align_t");
		T* const fresh = static_cast<T*>(tl::alloc(wanted * sizeof(T)));
		if (fresh == nullptr)
			tl::out_of_memory();
		if constexpr (std::is_trivially_copyable_v<T>) {
			if (_size != 0)
				std::memcpy(static_cast<void*>(fresh), _data, _size * sizeof(T));
		} else {
			for (size_type at = 0; at < _size; ++at) {
				::new (static_cast<void*>(fresh + at)) T(std::move(_data[at]));
				_data[at].~T();
			}
		}
		tl::free(_data);
		_data = fresh;
		_capacity = wanted;
	}

	void release() noexcept {
		clear();
		tl::free(_data);
		_data = nullptr;
		_capacity = 0;
	}

	T* _data = nullptr;
	size_type _size = 0;
	size_type _capacity = 0;
};

// `std::erase_if` and `std::erase` for this vector: the kept elements moved down
// in order, one pass. Answers how many went.
template <typename T, typename Predicate>
std::size_t erase_if(vector<T>& v, Predicate drop) {
	std::size_t kept = 0;
	for (std::size_t at = 0; at < v.size(); ++at) {
		if (drop(v[at]))
			continue;
		if (kept != at)
			v[kept] = std::move(v[at]);
		++kept;
	}
	const std::size_t gone = v.size() - kept;
	v.truncate(kept);
	return gone;
}

template <typename T, typename U>
std::size_t erase(vector<T>& v, const U& value) {
	return erase_if(v, [&value](const T& one) { return one == value; });
}

} // namespace lesh::tl
