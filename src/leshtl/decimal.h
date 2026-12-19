#pragma once

// A NUMBER'S DIGITS ON THE STACK (#350 stage 6): what `std::to_string` was in
// src/, without the heap string and without libc++'s exported formatter.
//
// `tl::decimal{n}` holds the digits of any integer up to 64 bits, sign included,
// NUL-terminated, and reads as a `std::string_view` or a C string. It lives as
// long as the full expression that made it when used as a temporary, which is
// exactly long enough to pass to `set(name, value)`, a write or an append.

#include <charconv>
#include <cstddef>
#include <string_view>
#include <type_traits>

namespace lesh::tl {

class decimal {
public:
	template <typename Integer>
		requires std::is_integral_v<Integer>
	explicit decimal(Integer value) noexcept {
		const auto [end, ec] = std::to_chars(_digits, _digits + sizeof(_digits) - 1, value);
		(void)ec;  // 21 bytes hold every 64-bit integer and its sign
		_size = static_cast<unsigned char>(end - _digits);
		_digits[_size] = '\0';
	}

	[[nodiscard]] std::string_view view() const noexcept { return {_digits, _size}; }
	operator std::string_view() const noexcept { return view(); }
	[[nodiscard]] const char* c_str() const noexcept { return _digits; }
	[[nodiscard]] std::size_t size() const noexcept { return _size; }

private:
	char _digits[22];
	unsigned char _size = 0;
};

} // namespace lesh::tl
