#pragma once

// The actions lesh ships with, as constant tables (#354).
//
// A start used to put 164 of them, and the `.name` original of each, into a
// table on the heap. Nothing before the first key asks for one, so they stay in
// the binary: an array of rows, and an index over it that the compiler makes.
// The registry keeps only what a user adds, replaces or removes.
//
// abi.h and nothing else of leshper: the files that define actions include this.

#include "leshper/abi.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

struct default_action {
	// With the dot: `.kill_line` is the original, and `kill_line` is behind it.
	const char* dotted;
	lesh_action_fn fn;
	// Null for all but one function registered several times and told apart by it.
	void* userdata = nullptr;

	[[nodiscard]] constexpr const char* name() const noexcept { return dotted + 1; }
};

// FNV-1a: it runs in the compiler and once per lookup.
[[nodiscard]] constexpr std::uint32_t default_action_hash(std::string_view name) noexcept {
	std::uint32_t hash = 2166136261u;
	for (const char c : name)
		hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
	return hash ^ (hash >> 15);
}

// One file's rows, and where the row of a hash is looked for first.
struct default_action_set {
	const default_action* rows;
	std::size_t count;
	const std::uint16_t* buckets;   // row + 1; 0 is the end of a run
	std::size_t mask;

	[[nodiscard]] const default_action* find(std::string_view name, std::uint32_t hash) const noexcept {
		for (std::size_t at = hash & mask; buckets[at] != 0; at = (at + 1) & mask)
			if (const default_action& row = rows[buckets[at] - 1]; name == row.name())
				return &row;
		return nullptr;
	}
};

// Twice the rows and more, so that a miss ends at once.
template <std::size_t Rows>
inline constexpr std::size_t default_action_buckets = [] {
	std::size_t size = 4;
	while (size < Rows * 2)
		size *= 2;
	return size;
}();

// Not constexpr, so calling one stops the build with its name in the message.
void default_action_name_needs_its_dot();
void two_default_actions_with_one_name();

template <std::size_t Rows>
consteval auto index_default_actions(const default_action (&rows)[Rows]) {
	std::array<std::uint16_t, default_action_buckets<Rows>> buckets{};
	for (std::size_t row = 0; row < Rows; ++row) {
		const std::string_view name = rows[row].name();
		if (rows[row].dotted[0] != '.' || name.empty())
			default_action_name_needs_its_dot();
		std::size_t at = default_action_hash(name) & (buckets.size() - 1);
		for (; buckets[at] != 0; at = (at + 1) & (buckets.size() - 1))
			if (name == rows[buckets[at] - 1].name())
				two_default_actions_with_one_name();
		buckets[at] = static_cast<std::uint16_t>(row + 1);
	}
	return buckets;
}

template <std::size_t Rows, std::size_t Buckets>
[[nodiscard]] constexpr default_action_set
default_actions_of(const default_action (&rows)[Rows],
                   const std::array<std::uint16_t, Buckets>& buckets) noexcept {
	return {rows, Rows, buckets.data(), Buckets - 1};
}

// Hands a set to the registry, which keeps the pointer. `userdata` is what every
// row without its own gets. Answers how many rows there are.
std::size_t add_default_actions(lesh_registry& reg, const default_action_set& set,
                                void* userdata = nullptr);

} // namespace lesh::leshper
