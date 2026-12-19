#pragma once

// EDITS IN THE MIDDLE OF A `tl::vector` (#350 stage 6b), as free functions.
//
// `tl::vector` is deliberately append-at-the-end (stage 5). The line editor has
// a few lists that are kept sorted or edited by position - a keymap's entries,
// the decoration layers, the kill store - and these are the two operations they
// need, written over its public surface so the container itself stays the
// subset it is. Both move elements one by one, O(n) from the position to the
// end, as `std::vector::insert` and `erase` do.

#include "leshtl/vector.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace lesh::tl {

// Puts `value` at `at`, moving what was there and after it up by one.
template <typename T>
T& insert_at(vector<T>& into, std::size_t at, T value) {
	into.push_back(std::move(value));
	std::rotate(into.begin() + at, into.end() - 1, into.end());
	return into[at];
}

// Removes `count` elements from `at`, moving the rest down.
template <typename T>
void erase_at(vector<T>& from, std::size_t at, std::size_t count = 1) {
	std::move(from.begin() + at + count, from.end(), from.begin() + at);
	from.truncate(from.size() - count);
}

// `count` copies of `value`, and nothing else. The capacity stays.
template <typename T>
void assign(vector<T>& into, std::size_t count, const T& value) {
	// Grown the way `std::vector::assign` grows: to at least twice what it held,
	// so a size that goes back and forth settles instead of reallocating.
	if (count > into.capacity()) {
		const std::size_t doubled = 2 * into.capacity();
		into.reserve(count > doubled ? count : doubled);
	}
	into.resize(count);
	std::fill(into.begin(), into.end(), value);
}

// Removes every element `drop` says yes to, keeping the order of the rest, and
// answers how many went.
template <typename T, typename Drop>
std::size_t erase_if(vector<T>& from, Drop&& drop) {
	T* const kept = std::remove_if(from.begin(), from.end(), drop);
	const std::size_t gone = static_cast<std::size_t>(from.end() - kept);
	from.truncate(from.size() - gone);
	return gone;
}

} // namespace lesh::tl
