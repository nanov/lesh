#pragma once

// WHAT zsh's url-quote-magic AND bracketed-paste-magic DO (#418), in C++: a
// character the shell would read as a pattern or a separator gets a backslash
// when it lands in a URL. An rc file asks for them with `zle -N self-insert
// url-quote-magic` and `zle -N bracketed-paste bracketed-paste-magic`; the
// editor's console is what hears that, and nothing here runs before.

#include "leshtl/small_string.h"

#include <cstdint>
#include <string_view>

namespace lesh::runtime {

class shell_state;

// Whether `typed`, put after `left`, needs a backslash: the word it lands in is
// a URL outside quotes, and the character is one of `url-metas` or `url-seps`.
[[nodiscard]] bool url_quote_wants(const shell_state& state, std::string_view left, char typed);

enum class paste_magic : std::uint8_t {
	none,
	as_typed,   // bracketed-paste-magic over url-quote-magic: as if typed on an empty line
	whole_url,  // bracketed-paste-url-magic: a paste that begins with a URL, quoted whole
};

// `pasted` as `how` puts it in the line. False, and `into` untouched, when it
// is as it came.
[[nodiscard]] bool rewrite_paste(const shell_state& state, paste_magic how,
                                 std::string_view pasted, tl::small_string& into);

} // namespace lesh::runtime
