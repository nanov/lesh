#pragma once

// THE SEARCH PART OF UGREP'S MATCHER (#436), ported onto lesh.
//
// FROM UGREP, commit f2cc252c011460f6c75b1fb591813b4b6b59c225, BSD-3-Clause:
//   `frequency`      Pattern::frequency          (include/reflex/pattern.h)
//   `bihash`         Pattern::bihash             (include/reflex/pattern.h)
//   `needle::find`   Matcher::advance_string and
//                    simd_advance_string_neon    (lib/matcher.cpp)
//   `pair_filter`    the bitap of hashed character pairs, `tap_`, and the loop
//                    of Matcher::advance_pattern_mink (lib/matcher.cpp)
// Changed by lesh: the buffer is two pointers instead of the matcher's window,
// a needle letter may stand for both of its cases, the pair table is built from
// lesh's NFA instead of ugrep's DFA, and it is 2 KiB instead of 16. NOT taken:
// the PM-k hash filter behind the bitap, the eager DFA, the opcode matcher, the
// pattern compiler, the Unicode tables. third_party/ugrep/README.lesh.md says
// why. What decides whether a line matches is regex.h, and all of that is ours.
//
//   RE/flex and ugrep, copyright (c) 2016-2025, Robert van Engelen,
//   Genivia Inc. All rights reserved. The licence is third_party/ugrep/LICENSE.txt:
//
//   Redistribution and use in source and binary forms, with or without
//   modification, are permitted provided that the following conditions are met:
//   (1) Redistributions of source code must retain the above copyright notice,
//       this list of conditions and the following disclaimer.
//   (2) Redistributions in binary form must reproduce the above copyright
//       notice, this list of conditions and the following disclaimer in the
//       documentation and/or other materials provided with the distribution.
//   (3) The name of the author may not be used to endorse or promote products
//       derived from this software without specific prior written permission.
//   THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
//   WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
//   MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO
//   EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
//   SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
//   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
//   OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
//   WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
//   OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
//   ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace lesh::leshnici::coreutils::grep {

// How common a byte is, 0 for never to 255: binaries and English text mixed.
[[nodiscard]] inline std::uint8_t frequency(std::uint8_t c) noexcept {
	static constexpr char kFrequency[] =
		"\377\101\14\22\15\21\10\10\24\73\41\10\11\41\6\51"
		"\16\4\3\3\3\3\3\3\6\3\3\2\3\4\4\12"
		"\377\0\1\1\0\0\16\33\6\6\7\0\27\11\27\14"
		"\13\14\10\5\4\5\4\4\4\7\12\21\10\14\10\0"
		"\0\11\2\3\5\16\2\2\7\10\0\1\4\3\7\10"
		"\2\0\6\7\12\3\1\3\0\2\0\70\1\70\0\1"
		"\0\237\35\64\133\373\53\47\170\205\3\20\115\64\202\227"
		"\45\2\162\170\272\64\23\56\3\47\2\3\15\3\0\0"
		"\47\47\47\47\47\47\47\47\47\47\47\47\47\47\47\47"
		"\45\45\45\45\45\45\45\45\45\45\45\45\45\45\45\45"
		"\45\45\45\45\45\45\45\45\45\45\45\45\45\45\45\45"
		"\42\44\42\44\44\44\44\44\44\44\44\44\42\44\44\44"
		"\0\0\5\5\5\5\0\5\5\5\5\5\5\5\0\5"
		"\0\5\5\5\0\5\5\5\5\5\5\5\5\5\5\5"
		"\40\72\76\100\100\100\100\100\100\100\76\100\100\40\100\77"
		"\73\0\0\0\0\0\0\0\0\0\0\0\0\0\0";
	static_assert(sizeof kFrequency == 256);
	return static_cast<std::uint8_t>(kFrequency[c]);
}

// A string every match contains. `fold[i]` is 0x20 where the pattern takes the
// letter in either case, and `text[i]` is then the lower case one.
class needle {
public:
	static constexpr std::size_t kMax = 64;

	void clear() noexcept { _size = 0; }
	// Bytes past kMax are dropped: a prefix of a required string is required.
	void push(char byte, bool either_case) noexcept {
		if (_size == kMax)
			return;
		_text[_size] = either_case ? static_cast<char>(byte | 0x20) : byte;
		_fold[_size++] = either_case ? 0x20 : 0;
	}
	[[nodiscard]] std::size_t size() const noexcept { return _size; }

	// The two rarest bytes, which are the ones looked for.
	void choose() noexcept {
		_first = 0;
		for (std::size_t i = 1; i < _size; ++i)
			if (weight(i) < weight(_first))
				_first = i;
		_second = _first == 0 && _size > 1 ? 1 : 0;
		for (std::size_t i = 0; i < _size; ++i)
			if (i != _first && weight(i) < weight(_second))
				_second = i;
	}
	// How common the needle's rarest byte is: what a search for it costs.
	[[nodiscard]] unsigned commonness() const noexcept { return weight(_first); }

	[[nodiscard]] bool at(const char* s) const noexcept {
		for (std::size_t i = 0; i < _size; ++i)
			if (static_cast<char>(s[i] | _fold[i]) != _text[i])
				return false;
		return true;
	}

	// Its first occurrence in [s, e), or null.
	[[nodiscard]] const char* find(const char* s, const char* e) const noexcept {
		if (static_cast<std::size_t>(e - s) < _size)
			return nullptr;
		const char* const last = e - _size;  // the last place it could start
#if defined(__ARM_NEON) && defined(__aarch64__)
		const uint8x16_t first = vdupq_n_u8(static_cast<std::uint8_t>(_text[_first]));
		const uint8x16_t second = vdupq_n_u8(static_cast<std::uint8_t>(_text[_second]));
		const uint8x16_t first_fold = vdupq_n_u8(static_cast<std::uint8_t>(_fold[_first]));
		const uint8x16_t second_fold = vdupq_n_u8(static_cast<std::uint8_t>(_fold[_second]));
		const auto block = [&](const char* at) {
			const auto* const bytes = reinterpret_cast<const std::uint8_t*>(at);
			return vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(bytes + _first), first_fold), first),
			                vceqq_u8(vorrq_u8(vld1q_u8(bytes + _second), second_fold), second));
		};
		// Four blocks a turn: the common turn has no candidate in any of them.
		while (last - s >= 63) {
			const uint8x16_t any = vorrq_u8(vorrq_u8(block(s), block(s + 16)),
			                                vorrq_u8(block(s + 32), block(s + 48)));
			if (vmaxvq_u8(any) == 0) {
				s += 64;
				continue;
			}
			for (int part = 0; part < 4; ++part, s += 16)
				if (const char* const hit = in_block(block(s), s); hit != nullptr)
					return hit;
		}
		while (last - s >= 15) {
			if (const char* const hit = in_block(block(s), s); hit != nullptr)
				return hit;
			s += 16;
		}
#else
		// ugrep's scalar loop, for a needle whose rarest byte is one byte.
		if (_fold[_first] == 0) {
			while (s <= last) {
				const void* const hit = std::memchr(s + _first, _text[_first],
				                                    static_cast<std::size_t>(last - s) + 1);
				if (hit == nullptr)
					return nullptr;
				s = static_cast<const char*>(hit) - _first;
				if (at(s))
					return s;
				++s;
			}
			return nullptr;
		}
#endif
		for (; s <= last; ++s)
			if (at(s))
				return s;
		return nullptr;
	}

private:
	[[nodiscard]] unsigned weight(std::size_t i) const noexcept {
		const auto c = static_cast<std::uint8_t>(_text[i]);
		return _fold[i] == 0 ? frequency(c) : frequency(c) + frequency(c & 0xDF);
	}
#if defined(__ARM_NEON) && defined(__aarch64__)
	[[nodiscard]] const char* in_block(uint8x16_t hits, const char* s) const noexcept {
		// Four bits a byte, the narrowing that stands in for SSE's movemask.
		std::uint64_t mask = vget_lane_u64(
			vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hits), 4)), 0);
		while (mask != 0) {
			const int at_byte = std::countr_zero(mask) / 4;
			if (at(s + at_byte))
				return s + at_byte;
			mask &= ~(std::uint64_t{0xF} << (at_byte * 4));
		}
		return nullptr;
	}
#endif

	std::array<char, kMax> _text{};
	std::array<char, kMax> _fold{};
	std::size_t _size = 0;
	std::size_t _first = 0;
	std::size_t _second = 0;
};

// THE PREDICT-MATCH FILTER: a bitap over hashed pairs of neighbouring bytes.
// Bit i of a table entry is CLEAR when the pair may stand at bytes i and i+1 of
// a match. A place whose pairs 0..length-2 are all clear is a candidate.
//
// IT CAN ONLY LET EXTRA PLACES THROUGH. `allow` is called for every pair a match
// can have at every position below `length`, and a clear bit is never set again;
// a hash collision clears more bits, not fewer. So a match is always a
// candidate. What `allow` is called for is regex.cpp's `build_filter`.
class pair_filter {
public:
	static constexpr std::size_t kPairs = 0x800;
	static constexpr unsigned kMaxLength = 8;

	void reset() noexcept {
		std::memset(_tap.data(), 0xFF, _tap.size());
		_length = 0;
	}
	[[nodiscard]] static std::uint32_t bihash(std::uint8_t a, std::uint8_t b) noexcept {
		return (a ^ (static_cast<std::uint32_t>(b) << 3)) & (kPairs - 1);
	}
	void allow(unsigned position, std::uint8_t a, std::uint8_t b) noexcept {
		_tap[bihash(a, b)] &= static_cast<std::uint8_t>(~(1U << position));
	}
	// The bytes a match has at least, counted to kMaxLength. Below 2 there is no
	// pair and no filter.
	void set_length(unsigned bytes) noexcept { _length = bytes; }
	[[nodiscard]] bool usable() const noexcept { return _length >= 2; }

	// The first candidate in [s, e), or null.
	[[nodiscard]] const char* find(const char* s, const char* e) const noexcept {
		if (static_cast<std::size_t>(e - s) < _length)
			return nullptr;
		const std::uint32_t done = 1U << (_length - 2);
		std::uint32_t state = ~0U;
		auto before = static_cast<std::uint8_t>(*s);
		for (++s; e - s >= 2; ++s) {
			const auto one = static_cast<std::uint8_t>(*s);
			const auto two = static_cast<std::uint8_t>(s[1]);
			const std::uint32_t mid = (state << 1) | _tap[bihash(before, one)];
			state = (mid << 1) | _tap[bihash(one, two)];
			before = two;
			if ((mid & done) == 0)
				return s - (_length - 1);
			++s;
			if ((state & done) == 0)
				return s - (_length - 1);
		}
		if (s < e) {
			state = (state << 1) | _tap[bihash(before, static_cast<std::uint8_t>(*s))];
			if ((state & done) == 0)
				return s - (_length - 1);
		}
		return nullptr;
	}

private:
	std::array<std::uint8_t, kPairs> _tap;
	unsigned _length = 0;
};

} // namespace lesh::leshnici::coreutils::grep
