#pragma once

// OSC 8 HYPERLINKS (#410), as bytes: the one spelling the line editor's
// blitter, the completion popup and leshnici's `ls` share.
//
//   ESC ] 8 ; params ; URI ESC \   text   ESC ] 8 ; ; ESC \
//
// The text between the two is what the terminal shows and what a click opens:
// the sequences take no columns, so nothing that measures text ever sees them
// (the blitter writes them between cells, `ls` outside its padding).
//
// A FILE'S URI is `file://HOST/abs/path`, every byte of HOST and PATH outside
// RFC 3986's path set percent-encoded - controls, spaces, `%`, `;` and every
// byte of a multi-byte character included - so the URI is printable ASCII
// whatever the name, as the OSC 8 spec requires, and a terminal that splits on
// `;` cannot cut it. HOST is `gethostname`'s answer: a terminal compares it
// with its own to tell a local file from one over ssh.
//
// WHERE THEY GO is the caller's gate, never this file's: only to a terminal
// that is a tty and a host known to read them (`host_reads_hyperlinks`),
// never into a pipe or a file.

#include "substrate/terminal_host.h"

#include <cstddef>
#include <string_view>

namespace lesh::hyperlink {

inline constexpr std::string_view kOpenHead = "\x1b]8;";
inline constexpr std::string_view kClose = "\x1b]8;;\x1b\\";
inline constexpr std::string_view kTerminator = "\x1b\\";

// Bytes a URI path carries as they are: the unreserved set, the sub-delims
// but `;`, and `:`, `@` and `/`.
[[nodiscard]] constexpr bool path_safe(unsigned char byte) noexcept {
	if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9'))
		return true;
	switch (byte) {
		case '-': case '.': case '_': case '~': case '/':
		case '!': case '$': case '&': case '\'': case '(': case ')': case '*': case '+':
		case ',': case '=': case ':': case '@':
			return true;
		default:
			return false;
	}
}

// `text` percent-encoded onto `out` (anything with `append(const char*,
// size_t)`); a `/` passes only with `slash`. Runs of safe bytes go in one
// append: a path is nearly all of them.
template <typename Out>
void append_encoded(Out& out, std::string_view text, bool slash = true) {
	constexpr char hex[] = "0123456789ABCDEF";
	std::size_t run = 0;
	for (std::size_t at = 0; at < text.size(); ++at) {
		const auto byte = static_cast<unsigned char>(text[at]);
		if (path_safe(byte) && (slash || byte != '/'))
			continue;
		if (at > run)
			out.append(text.data() + run, at - run);
		const char escaped[3] = {'%', hex[byte >> 4], hex[byte & 0x0F]};
		out.append(escaped, 3);
		run = at + 1;
	}
	if (text.size() > run)
		out.append(text.data() + run, text.size() - run);
}

// `file://HOST` and the absolute `directory` joined to `name` (either may be
// empty; one `/` between them), encoded.
template <typename Out>
void append_file_uri(Out& out, std::string_view host, std::string_view directory,
                     std::string_view name = {}) {
	out.append("file://", 7);
	append_encoded(out, host, false);
	if (directory.empty() || directory.front() != '/')
		out.push_back('/');
	append_encoded(out, directory);
	if (!name.empty()) {
		if (!directory.empty() && directory.back() != '/')
			out.push_back('/');
		append_encoded(out, name);
	}
}

// The opening sequence for `uri` (already encoded), with `id=ID` when `id` is
// not empty.
template <typename Out>
void append_open(Out& out, std::string_view uri, std::string_view id = {}) {
	out.append(kOpenHead.data(), kOpenHead.size());
	if (!id.empty()) {
		out.append("id=", 3);
		out.append(id.data(), id.size());
	}
	out.push_back(';');
	out.append(uri.data(), uri.size());
	out.append(kTerminator.data(), kTerminator.size());
}

template <typename Out>
void append_close(Out& out) {
	out.append(kClose.data(), kClose.size());
}

// THE HOSTS THAT READ OSC 8, named rather than probed: no query answers it.
// Ghostty (and Rex, libghostty inside), kitty, iTerm2 and WezTerm each open a
// link on a click. Every other terminal, and one not known yet, gets none.
[[nodiscard]] constexpr bool host_reads_hyperlinks(terminal_host host) noexcept {
	switch (host) {
		case terminal_host::rex:
		case terminal_host::ghostty:
		case terminal_host::kitty:
		case terminal_host::iterm:
		case terminal_host::wezterm:
			return true;
		default:
			return false;
	}
}

} // namespace lesh::hyperlink
