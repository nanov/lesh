#include "ui/terminal_integration.h"

#include "leshtl/decimal.h"

namespace lesh::ui::terminal_integration {

namespace {

[[nodiscard]] bool is_control(unsigned char byte) noexcept {
	// C0, DEL and C1. A C1 byte on its own is never valid UTF-8 text, and a
	// terminal reading 8-bit controls would take 0x9C as ST.
	return byte < 0x20 || byte == 0x7F;
}

// Bytes RFC 3986 lets a path carry as they are: the unreserved set, the
// sub-delims, ':', '@' and '/'. Everything else is %XX.
[[nodiscard]] bool path_safe(unsigned char byte) noexcept {
	if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9'))
		return true;
	switch (byte) {
		case '-': case '.': case '_': case '~': case '/':
		case '!': case '$': case '&': case '\'': case '(': case ')': case '*': case '+':
		case ',': case ';': case '=': case ':': case '@':
			return true;
		default:
			return false;
	}
}

void append_encoded(tl::small_string& out, std::string_view text, bool allow_slash) {
	constexpr char hex[] = "0123456789ABCDEF";
	for (const char c : text) {
		const auto byte = static_cast<unsigned char>(c);
		if (is_control(byte))
			continue;
		if (path_safe(byte) && (allow_slash || byte != '/')) {
			out.push_back(c);
			continue;
		}
		const char escaped[3] = {'%', hex[byte >> 4], hex[byte & 0x0F]};
		out.append(std::string_view{escaped, 3});
	}
}

// `text` with its controls dropped (tab and newline as a space), up to `room`
// bytes, ending on a UTF-8 boundary.
void append_clean(tl::small_string& out, std::string_view text, std::size_t room) {
	std::size_t end = text.size() < room ? text.size() : room;
	// Back off a cut that lands inside a multi-byte sequence.
	if (end < text.size())
		while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
			--end;
	for (std::size_t i = 0; i < end; ++i) {
		const auto byte = static_cast<unsigned char>(text[i]);
		if (byte == '\n' || byte == '\t')
			out.push_back(' ');
		else if (!is_control(byte))
			out.push_back(text[i]);
	}
}

} // namespace

void append_command_start(tl::small_string& out) { out.append("\x1b]133;C;\a"); }

void append_command_end(tl::small_string& out, bool ran, int status, std::string_view aid) {
	if (!ran) {
		out.append("\x1b]133;D\a");
		return;
	}
	out.append("\x1b]133;D;");
	out.append(tl::decimal{status}.view());
	if (!aid.empty()) {
		out.append(";aid=");
		out.append(aid);
	}
	out.push_back('\a');
}

void append_cwd(tl::small_string& out, std::string_view host, std::string_view path) {
	if (path.empty())
		return;
	out.append("\x1b]7;file://");
	append_encoded(out, host, false);
	append_encoded(out, path, true);
	out.push_back('\a');
}

void append_title(tl::small_string& out, std::string_view text) {
	out.append("\x1b]2;");
	append_clean(out, text, kTitleBytes);
	out.push_back('\a');
}

void append_directory_title(tl::small_string& out, std::string_view pwd, std::string_view home) {
	// `~` for $HOME and below it, as `%~` does; a $HOME of `/` stays `/`.
	std::string_view lead;
	std::string_view rest = pwd;
	if (!home.empty() && home != "/" && pwd.starts_with(home)
	    && (pwd.size() == home.size() || pwd[home.size()] == '/')) {
		lead = "~";
		rest = pwd.substr(home.size());
	}
	// The components below the lead: `rest` is empty or starts with '/'.
	std::size_t components = 0;
	for (std::size_t i = 0; i < rest.size(); ++i)
		if (rest[i] == '/' && i + 1 < rest.size() && rest[i + 1] != '/')
			++components;
	// `%(4~|…/%3~|%~)`: four or more path elements - `~` counts as one, `/`
	// as none - is the last three behind an ellipsis.
	std::string_view shown;
	tl::small_string piece;
	if (components + (lead.empty() ? 0 : 1) >= 4) {
		std::size_t at = rest.size();
		for (int kept = 0; kept < 3 && at > 0;) {
			--at;
			if (rest[at] == '/' && at + 1 < rest.size() && rest[at + 1] != '/')
				++kept;
		}
		piece.append("\xE2\x80\xA6");  // …
		piece.append(rest.substr(at));
		shown = piece;
	} else if (!lead.empty()) {
		piece.append(lead);
		piece.append(rest);
		shown = piece;
	} else {
		shown = rest.empty() ? std::string_view{"/"} : rest;
	}
	append_title(out, shown);
}

std::uint8_t cursor_shape(bool block, bool steady) noexcept {
	if (block)
		return steady ? 2 : 1;
	return steady ? 6 : 5;
}

void append_cursor_shape(tl::small_string& out, std::uint8_t shape) {
	out.append("\x1b[");
	out.append(tl::decimal{static_cast<unsigned>(shape)}.view());
	out.append(" q");
}

} // namespace lesh::ui::terminal_integration
