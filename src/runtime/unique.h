#pragma once

// THE FIRST OF EQUAL ELEMENTS KEPT (#479): `typeset -U`, a tied scalar with -U
// and `${(u)a}`.

#include "leshtl/hash.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

// Comparisons and table probes made searching for repeats, since the start. For
// tests.
inline uint64_t g_unique_steps = 0;

// Every element is compared with the earlier ones while that averages fewer
// comparisons an element than this; past it, a table made for the one call.
// Measured on release, building a list: names of one length break even at 5
// elements and pathnames of mixed lengths at 16; this changes over at 10.
inline constexpr uint64_t kUniqueComparisons = 4;

namespace unique_detail {

template <typename At>
[[nodiscard]] bool among(const At& at, uint32_t from, uint32_t to, std::string_view value) noexcept {
	uint32_t i = from;
	for (; i < to; ++i) {
		const std::string_view e = at(i);
		if (e.size() == value.size() &&
		    (e.empty() || std::memcmp(e.data(), value.data(), e.size()) == 0))
			break;
	}
	g_unique_steps += i - from;
	return i < to;
}

template <typename At>
void compare_all(uint32_t count, uint32_t first, uint32_t last, const At& at,
                 lesh::tl::vector<uint32_t>& repeats) {
	for (uint32_t i = first; i < last; ++i)
		if (among(at, 0, i, at(i)))
			repeats.push_back(i);
	for (uint32_t i = last; i < count; ++i)
		if (among(at, first, last, at(i)))
			repeats.push_back(i);
}

template <typename At>
void look_up_all(uint32_t count, const At& at, lesh::tl::vector<uint32_t>& repeats) {
	// Half the hash beside the position, plus one; zero is a free bucket.
	lesh::tl::vector<uint64_t> table;
	size_t size = 16;
	while (size < size_t{count} * 2)
		size *= 2;
	table.resize(size);
	uint64_t steps = count;
	for (uint32_t i = 0; i < count; ++i) {
		const std::string_view value = at(i);
		const uint64_t hash = lesh::tl::hash_bytes(value);
		const uint64_t half = hash & 0xffffffff00000000u;
		size_t b = hash & (size - 1);
		while (table[b] != 0 && ((table[b] & 0xffffffff00000000u) != half ||
		                         at(static_cast<uint32_t>(table[b]) - 1) != value)) {
			b = (b + 1) & (size - 1);
			++steps;
		}
		if (table[b] != 0)
			repeats.push_back(i);
		else
			table[b] = half | (i + 1);
	}
	g_unique_steps += steps;
}

} // namespace unique_detail

// The positions, ascending, of the elements equal to an earlier one. Only
// [first, last) may repeat anything: the other elements are known to differ
// from each other, so one appended element costs one pass.
template <typename At>
void find_repeats(uint32_t count, uint32_t first, uint32_t last, const At& at,
                  lesh::tl::vector<uint32_t>& repeats) {
	const uint64_t added = last - first;
	if (added == 0)
		return;
	const uint64_t comparisons = added * (first + (count - last)) + added * (added - 1) / 2;
	if (comparisons <= kUniqueComparisons * count)
		unique_detail::compare_all(count, first, last, at, repeats);
	else
		unique_detail::look_up_all(count, at, repeats);
}

} // namespace lesh::runtime
