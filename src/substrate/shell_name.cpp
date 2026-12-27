#include "substrate/shell_name.h"

#include "substrate/unicode_ctype.h"

namespace lesh::shell_name {

bool holds_beyond(char32_t c) noexcept {
	return (ascii_only.options == nullptr || (*ascii_only.options & ascii_only.bit) == 0) &&
	       unicode::is_alnum(c);
}

namespace detail {

std::size_t letter_beyond(const char* at, const char* stop) noexcept {
	const grapheme::decoded d = grapheme::decode({at, static_cast<std::size_t>(stop - at)}, 0);
	return d.valid && holds_beyond(d.cp) ? d.length : 0;
}

bool is_beyond(std::string_view text) noexcept {
	return starts(text) && is_run(text);
}

const char* end_beyond(const char* at, const char* stop) noexcept {
	while (at < stop) {
		const std::size_t n = (kind(*at) & kBeyond) != 0 ? letter_beyond(at, stop) : is_ascii_rest(*at) ? 1 : 0;
		if (n == 0)
			break;
		at += n;
	}
	return at;
}

std::size_t begin_beyond(std::string_view text, std::size_t at) noexcept {
	while (at > 0) {
		std::size_t first = at - 1;
		if ((kind(text[first]) & kBeyond) != 0) {
			while (first > 0 && at - first < 4 && grapheme::is_continuation(static_cast<unsigned char>(text[first])))
				--first;
			if (letter_beyond(text.data() + first, text.data() + at) != at - first)
				break;
		} else if (!is_ascii_rest(text[first])) {
			break;
		}
		at = first;
	}
	return at;
}

} // namespace detail

} // namespace lesh::shell_name
