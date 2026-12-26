#pragma once

// Where a byte first stands, for the short texts a shell is made of (#334): a
// name, an assignment, the inside of a `${ }`. `string_view::find` calls memchr,
// which costs more than looking at the few bytes there are.

#include <cstddef>
#include <cstring>
#include <string_view>

namespace lesh::tl {

[[nodiscard]] inline std::size_t find_byte(std::string_view text, char wanted) noexcept {
	const std::size_t near = text.size() < 16 ? text.size() : 16;
	for (std::size_t i = 0; i < near; ++i)
		if (text[i] == wanted)
			return i;
	if (near == text.size())
		return std::string_view::npos;
	const auto* const at =
		static_cast<const char*>(std::memchr(text.data() + near, wanted, text.size() - near));
	return at == nullptr ? std::string_view::npos : static_cast<std::size_t>(at - text.data());
}

} // namespace lesh::tl
