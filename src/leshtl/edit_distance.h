#pragma once

// How many letters apart two names are (Levenshtein), for "did you mean" (#406,
// #519). Two rows, capped: only on a failure's path.

#include <cstddef>
#include <string_view>

namespace lesh::tl {

[[nodiscard]] inline std::size_t edit_distance(std::string_view a, std::string_view b) noexcept {
	constexpr std::size_t kLongest = 63;
	if (a.size() > kLongest || b.size() > kLongest)
		return kLongest + 1;
	std::size_t row[kLongest + 1];
	for (std::size_t j = 0; j <= b.size(); ++j)
		row[j] = j;
	for (std::size_t i = 1; i <= a.size(); ++i) {
		std::size_t diagonal = row[0];
		row[0] = i;
		for (std::size_t j = 1; j <= b.size(); ++j) {
			const std::size_t above = row[j];
			const std::size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
			std::size_t best = diagonal + cost;
			if (above + 1 < best)
				best = above + 1;
			if (row[j - 1] + 1 < best)
				best = row[j - 1] + 1;
			row[j] = best;
			diagonal = above;
		}
	}
	return row[b.size()];
}

} // namespace lesh::tl
