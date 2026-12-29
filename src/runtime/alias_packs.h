#pragma once

// THE ALIAS PACKS (#519): what `lesh.plugins{ "git", "docker" }` turns on. The
// names are those oh-my-zsh users know, the texts are written for lesh.
//
// NOTHING IS MADE WHEN A PACK IS TURNED ON. Every alias of every pack is a row of
// one read-only table, sorted by name when lesh is compiled and without a pointer
// in it, so nothing is relocated and its pages are read when a name is looked up in
// a pack that is on. `shell_state` holds which packs are on and which rows are
// hidden, and asks here only for a word that is no alias of the user's and begins
// as an alias of such a pack does.
//
// NO NAME IS IN TWO PACKS, which the table's own making checks. So one search
// answers for all packs, however many are on, and their order means nothing.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime::alias_packs {

inline constexpr std::size_t kPacks = 10;
// The bit of a pack in `shell_state`'s set of those that are on.
using pack_set = std::uint16_t;

inline constexpr std::size_t kNone = ~std::size_t{0};

// THE NAMES WITHOUT ALIASES (#539): what turns them on is the same call and the same
// bit. Three are keys, which the session binds; the last is an environment for `man`,
// which the executor asks for. Nothing of them exists before.
inline constexpr std::size_t kColoredManPages = 1;
inline constexpr std::size_t kCopyBuffer = 2;
inline constexpr std::size_t kDirHistory = 3;
inline constexpr std::size_t kSudo = 9;
inline constexpr pack_set kWithoutAliases =
	1u << kColoredManPages | 1u << kCopyBuffer | 1u << kDirHistory | 1u << kSudo;

struct pack_info {
	std::string_view name;
	std::string_view about;
	std::size_t aliases;
	// The aliases call git_main_branch and its like, which exist while it is on.
	bool wants_functions;
};
[[nodiscard]] pack_info pack(std::size_t index) noexcept;
// Its index, or kNone.
[[nodiscard]] std::size_t pack_named(std::string_view name) noexcept;

// THE FIRST LETTERS, as bits: whether a word may be an alias of these packs is one
// shift, and most command words stop there.
[[nodiscard]] std::uint32_t letters_of(pack_set on) noexcept;
[[nodiscard]] inline bool may_have(std::uint32_t letters, std::string_view name) noexcept {
	if (letters == 0 || name.empty())
		return false;
	// `>> 6` is 0 for what is before the letters, so `./x` is not taken for an `n`.
	const auto first = static_cast<unsigned char>(name[0]);
	return (letters >> (first & 31) & (first >> 6) & 1) != 0;
}
// Those of all packs, for a caller that must not read the table to know them.
inline constexpr std::uint32_t kLetters = 1u << ('b' & 31) | 1u << ('d' & 31) | 1u << ('g' & 31)
                                        | 1u << ('k' & 31) | 1u << ('n' & 31);

struct row_info {
	std::string_view name;
	std::string_view text;
	std::size_t pack;
};
[[nodiscard]] std::size_t rows() noexcept;
[[nodiscard]] row_info row(std::size_t index) noexcept;
// The row of `name` in any pack, or kNone.
[[nodiscard]] std::size_t find(std::string_view name) noexcept;

// Whether a text an alias lookup answered is a pack's.
[[nodiscard]] bool owns(std::string_view text) noexcept;

} // namespace lesh::runtime::alias_packs
