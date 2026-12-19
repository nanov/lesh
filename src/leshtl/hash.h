#pragma once

// A FAST BYTE HASH (#350 stage 2), for keys a table compares in full anyway.
//
// The shape is wyhash's and rapidhash's: read the key eight bytes at a time and
// fold each pair of words through one 64x64->128 multiply. A name of up to 16
// bytes - nearly every shell variable - is two overlapping loads and two
// multiplies, with no loop and no byte-at-a-time chain. libc++'s
// `std::hash<string_view>` (CityHash64) was what `_vars` paid before, and
// FNV-1a, which `seen_commands` used until stage 4, is one dependent multiply
// per byte.
//
// NOT a checksum and NOT seeded per process. Every table that hashes with it
// compares the key's bytes on a match, so a collision costs a probe, never a
// wrong answer. The keys are names the shell's own user wrote; there is no
// attacker who gains from flooding one bucket of their own shell.

#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::tl {

namespace hash_detail {

inline constexpr std::uint64_t kSecret0 = 0x2d358dccaa6c78a5ull;
inline constexpr std::uint64_t kSecret1 = 0x8bb84b93962eacc9ull;
inline constexpr std::uint64_t kSecret2 = 0x4b33a62ed433d4a3ull;

[[nodiscard]] inline std::uint64_t read64(const unsigned char* p) noexcept {
	std::uint64_t v;
	std::memcpy(&v, p, sizeof v);
	return v;
}

[[nodiscard]] inline std::uint64_t read32(const unsigned char* p) noexcept {
	std::uint32_t v;
	std::memcpy(&v, p, sizeof v);
	return v;
}

// The 128-bit product folded to 64 bits: both halves carry every input bit.
[[nodiscard]] inline std::uint64_t mix(std::uint64_t a, std::uint64_t b) noexcept {
	const unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
	return static_cast<std::uint64_t>(r) ^ static_cast<std::uint64_t>(r >> 64);
}

} // namespace hash_detail

[[nodiscard]] inline std::uint64_t hash_bytes(std::string_view key) noexcept {
	using namespace hash_detail;
	const auto* p = reinterpret_cast<const unsigned char*>(key.data());
	const std::size_t n = key.size();
	std::uint64_t seed = kSecret0 ^ (n * kSecret2);
	std::uint64_t a = 0;
	std::uint64_t b = 0;
	if (n <= 16) {
		if (n >= 8) {
			a = read64(p);
			b = read64(p + n - 8);
		} else if (n >= 4) {
			a = read32(p);
			b = read32(p + n - 4);
		} else if (n > 0) {
			a = (static_cast<std::uint64_t>(p[0]) << 16) |
			    (static_cast<std::uint64_t>(p[n >> 1]) << 8) | p[n - 1];
		}
	} else {
		std::size_t left = n;
		while (left > 16) {
			seed = mix(read64(p) ^ kSecret1, read64(p + 8) ^ seed);
			p += 16;
			left -= 16;
		}
		// The last 16 bytes of the key, overlapping what the loop took.
		a = read64(p + left - 16);
		b = read64(p + left - 8);
	}
	return mix(a ^ kSecret1 ^ n, mix(a ^ kSecret1, b ^ seed) ^ kSecret2);
}

} // namespace lesh::tl
