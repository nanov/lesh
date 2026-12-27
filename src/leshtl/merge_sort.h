#pragma once

#include <cstddef>

namespace lesh::tl {

// A stable merge sort of `n` trivially copyable items, step for step the one
// glibc's qsort is. For an order that may contradict itself: strcoll ignores a
// `-` where zsh's `(n)` compares numbers, so three words can each come before
// the next (#498). std::sort may read past the ends on such an order; this may
// not, and gives the answer zsh gets there. `order(a, b)` is below, at or above
// 0, `spare` holds `n` items.
template <class T, class Order>
void merge_sort(T* items, std::size_t n, T* spare, const Order& order) {
	if (n <= 1)
		return;
	const std::size_t half = n / 2;
	T* left = items;
	T* right = items + half;
	merge_sort(left, half, spare, order);
	merge_sort(right, n - half, spare, order);
	T* const left_end = right;
	T* const right_end = items + n;
	T* out = spare;
	while (left != left_end && right != right_end)
		*out++ = order(*left, *right) <= 0 ? *left++ : *right++;
	while (left != left_end)
		*out++ = *left++;
	// What is left of the right half is in place.
	for (T* from = spare; from != out; ++from)
		*items++ = *from;
}

} // namespace lesh::tl
