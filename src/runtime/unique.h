#pragma once

// THE FIRST OF EQUAL ELEMENTS KEPT (#479): `typeset -U`, a tied scalar with -U
// and `${(u)a}`. And which elements of one list are in another.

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

// Positions of a list, found by the element there.
template <typename At>
class position_table {
public:
	position_table(uint32_t count, const At& at) : _at(at) {
		size_t size = 16;
		while (size < size_t{count} * 2)
			size *= 2;
		_table.resize(size);
	}

	// Whether an element equal to `value` is in; if not, position `i` goes in,
	// which holds it, unless `i` is `none`.
	static constexpr uint32_t none = UINT32_MAX;
	bool holds(std::string_view value, uint32_t i = none) noexcept {
		const uint64_t hash = lesh::tl::hash_bytes(value);
		const uint64_t half = hash & 0xffffffff00000000u;
		size_t b = hash & (_table.size() - 1);
		uint64_t steps = 1;
		while (_table[b] != 0 && ((_table[b] & 0xffffffff00000000u) != half ||
		                          _at(static_cast<uint32_t>(_table[b]) - 1) != value)) {
			b = (b + 1) & (_table.size() - 1);
			++steps;
		}
		g_unique_steps += steps;
		if (_table[b] != 0)
			return true;
		if (i != none)
			_table[b] = half | (i + 1);
		return false;
	}

private:
	const At& _at;
	// Half the hash beside the position, plus one; zero is a free bucket.
	lesh::tl::vector<uint64_t> _table;
};

template <typename At>
void look_up_all(uint32_t count, const At& at, lesh::tl::vector<uint32_t>& repeats) {
	position_table<At> table{count, at};
	for (uint32_t i = 0; i < count; ++i)
		if (table.holds(at(i), i))
			repeats.push_back(i);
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

// `keep(i, in)` for each of the first list's elements in order, and whether the
// second list has one equal to it: `${a:|b}` and `${a:*b}`. `keep` may move
// earlier elements of the first list, which are not looked at again.
template <typename At, typename Other, typename Keep>
void for_each_in_other(uint32_t count, const At& at, uint32_t others, const Other& other,
                       Keep&& keep) {
	if (uint64_t{count} * others <= kUniqueComparisons * (uint64_t{count} + others)) {
		for (uint32_t i = 0; i < count; ++i)
			keep(i, unique_detail::among(other, 0, others, at(i)));
		return;
	}
	unique_detail::position_table<Other> table{others, other};
	for (uint32_t i = 0; i < others; ++i)
		(void)table.holds(other(i), i);
	for (uint32_t i = 0; i < count; ++i)
		keep(i, table.holds(at(i)));
}

} // namespace lesh::runtime
