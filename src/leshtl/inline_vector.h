#pragma once

// A sequence with room for N inline and a heap fallback past it.
//
// WHY IT EXISTS. `leshper::effects` is returned BY VALUE from `step`, once per
// keystroke, and as a `std::vector` that was one malloc and one free per key
// pressed for a list that is almost always two elements long (a repaint and a
// worker request). N-2 wants the hot path's allocation bounded; this is the
// bound.
//
// WHY IT HAS A FALLBACK RATHER THAN A CAP. The obvious shape - a fixed array and
// an assertion - needs a PROVABLE maximum, and `step` does not have one. Injected
// input (`lesh_inject`) is drained inside the same turn that produced it, one
// dispatch per codepoint, each dispatch free to emit; and an action may inject
// again from inside that drain. So the number of effects one turn can produce is
// bounded by what a binding chooses to inject, which is user code. Dropping the
// overflow would lose a `line_accepted`; asserting on it would turn a legal
// script into a crash. It spills instead, and the spill is a diagnosis - a
// keystroke that reaches it is doing something unusual - not a failure.
//
// ONCE SPILLED, IT STAYS SPILLED, including across `clear()`. The heap block has
// already been paid for and a member that is cleared and refilled every turn
// (the host's carried-effects buffer, the registry's pending queue) would
// otherwise pay for it again on the next long turn.
//
// THE STORAGE IS ONE OR THE OTHER, never both, so `data()` is contiguous in both
// states and a range-for is a pointer walk either way.
//
// `T` must be default-constructible: the inline slots are real objects, not
// aligned bytes. Every current instantiation holds a variant of small values, so
// that costs nothing; a type where it would is a type that wants a different
// container.
//
// THE SPILL IS A RAW BLOCK FROM `tl::alloc` (#350), not a `std::vector`: the
// elements past N are constructed in place, moved on growth and destroyed by
// hand, so this header needs nothing from the containers leshtl replaces.

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <new>
#include <utility>

#include "leshtl/heap.h"

namespace lesh::tl {

template <typename T, std::size_t N>
class inline_vector {
	static_assert(alignof(T) <= alignof(std::max_align_t),
	              "the spill block is only aligned to max_align_t");

public:
	using value_type = T;
	using size_type = std::size_t;
	using iterator = T*;
	using const_iterator = const T*;
	using reference = T&;
	using const_reference = const T&;

	inline_vector() = default;
	inline_vector(std::initializer_list<T> items) {
		for (const T& one : items)
			push_back(one);
	}

	inline_vector(const inline_vector& other)
		: _inline(other._inline), _count(other._count), _spilled(other._spilled) {
		if (other._spilled) {
			reserve_spill(other._spill_capacity);
			for (size_type at = 0; at < other._spill_size; ++at)
				::new (static_cast<void*>(_spill + at)) T(other._spill[at]);
			_spill_size = other._spill_size;
		}
	}

	// The moved-from vector is left empty and unspilled: its block went with the
	// move.
	inline_vector(inline_vector&& other) noexcept
		: _inline(std::move(other._inline)), _count(other._count), _spill(other._spill),
		  _spill_size(other._spill_size), _spill_capacity(other._spill_capacity),
		  _spilled(other._spilled) {
		other._count = 0;
		other._spill = nullptr;
		other._spill_size = 0;
		other._spill_capacity = 0;
		other._spilled = false;
	}

	// One operator for both assignments: the argument is a copy or a move, and
	// swapping it in hands the old storage to its destructor.
	inline_vector& operator=(inline_vector other) noexcept {
		swap(other);
		return *this;
	}

	~inline_vector() { release_spill(); }

	[[nodiscard]] size_type size() const noexcept { return _spilled ? _spill_size : _count; }
	[[nodiscard]] bool empty() const noexcept { return size() == 0; }

	[[nodiscard]] T* data() noexcept { return _spilled ? _spill : _inline.data(); }
	[[nodiscard]] const T* data() const noexcept {
		return _spilled ? _spill : _inline.data();
	}

	[[nodiscard]] iterator begin() noexcept { return data(); }
	[[nodiscard]] iterator end() noexcept { return data() + size(); }
	[[nodiscard]] const_iterator begin() const noexcept { return data(); }
	[[nodiscard]] const_iterator end() const noexcept { return data() + size(); }
	[[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }
	[[nodiscard]] const_iterator cend() const noexcept { return end(); }

	[[nodiscard]] reference operator[](size_type at) noexcept { return data()[at]; }
	[[nodiscard]] const_reference operator[](size_type at) const noexcept {
		return data()[at];
	}
	[[nodiscard]] reference front() noexcept { return data()[0]; }
	[[nodiscard]] const_reference front() const noexcept { return data()[0]; }
	[[nodiscard]] reference back() noexcept { return data()[size() - 1]; }
	[[nodiscard]] const_reference back() const noexcept { return data()[size() - 1]; }

	void push_back(const T& one) {
		if (!_spilled && _count < N) {
			_inline[_count++] = one;
			return;
		}
		emplace_spill(one);
	}

	void push_back(T&& one) {
		if (!_spilled && _count < N) {
			_inline[_count++] = std::move(one);
			return;
		}
		emplace_spill(std::move(one));
	}

	template <typename Iterator>
	void append(Iterator first, Iterator last) {
		for (; first != last; ++first)
			push_back(*first);
	}

	// The size goes to zero. The inline slots are NOT destroyed - they are real
	// objects for the life of this container and are overwritten by the next
	// `push_back` - so clearing is two stores rather than a walk, at the cost of
	// holding whatever the tail elements own until something replaces them. For
	// a variant of small values, which is every instantiation here, that is
	// nothing. The spilled elements ARE destroyed; their block is kept.
	void clear() noexcept {
		_count = 0;
		destroy_spilled();
	}

	void swap(inline_vector& other) noexcept {
		_inline.swap(other._inline);
		std::swap(_count, other._count);
		std::swap(_spill, other._spill);
		std::swap(_spill_size, other._spill_size);
		std::swap(_spill_capacity, other._spill_capacity);
		std::swap(_spilled, other._spilled);
	}

	friend bool operator==(const inline_vector& a, const inline_vector& b) {
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
	}

private:
	template <typename U>
	void emplace_spill(U&& one) {
		if (!_spilled)
			spill();
		if (_spill_size == _spill_capacity)
			reserve_spill(_spill_capacity * 2);
		::new (static_cast<void*>(_spill + _spill_size)) T(std::forward<U>(one));
		++_spill_size;
	}

	// The inline elements move into a fresh block, and from here on the block is
	// the storage.
	void spill() {
		reserve_spill(N * 2 > 4 ? N * 2 : 4);
		for (size_type at = 0; at < _count; ++at)
			::new (static_cast<void*>(_spill + at)) T(std::move(_inline[at]));
		_spill_size = _count;
		_count = 0;
		_spilled = true;
	}

	void reserve_spill(size_type wanted) {
		if (wanted <= _spill_capacity)
			return;
		T* const fresh = static_cast<T*>(tl::alloc(wanted * sizeof(T)));
		if (fresh == nullptr)
			throw std::bad_alloc{};
		for (size_type at = 0; at < _spill_size; ++at) {
			::new (static_cast<void*>(fresh + at)) T(std::move(_spill[at]));
			_spill[at].~T();
		}
		tl::free(_spill);
		_spill = fresh;
		_spill_capacity = wanted;
	}

	void destroy_spilled() noexcept {
		for (size_type at = 0; at < _spill_size; ++at)
			_spill[at].~T();
		_spill_size = 0;
	}

	void release_spill() noexcept {
		destroy_spilled();
		tl::free(_spill);
		_spill = nullptr;
		_spill_capacity = 0;
	}

	std::array<T, N> _inline{};
	size_type _count = 0;
	T* _spill = nullptr;
	size_type _spill_size = 0;
	size_type _spill_capacity = 0;
	bool _spilled = false;
};

} // namespace lesh::tl
