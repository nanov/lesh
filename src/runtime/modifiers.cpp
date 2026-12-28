#include "runtime/modifiers.h"

#include "runtime/nul_values.h"

#include "substrate/grapheme.h"
#include "substrate/unicode_ctype.h"
#include "syntax/lexer.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>

namespace lesh::runtime::modifier {

namespace {

void put(tl::arena_array<char>& out, std::string_view bytes) noexcept {
	if (!bytes.empty())
		std::memcpy(out.extend(bytes.size()), bytes.data(), bytes.size());
}

// The bytes zsh's `:q` escapes wherever they stand; `=` and `~` only lead.
constexpr bool is_quoted_special(char c) noexcept {
	switch (c) {
		case ' ': case '"': case '#': case '$': case '&': case '\'': case '(': case ')':
		case '*': case ';': case '<': case '>': case '?': case '[': case '\\': case ']':
		case '^': case '`': case '{': case '|': case '}':
			return true;
		default:
			return false;
	}
}

void put_octal(tl::arena_array<char>& out, unsigned char byte, char next = '0') noexcept {
	// zsh spells a NUL `\0` unless an octal digit follows it.
	if (byte == 0 && (next < '0' || next > '7')) {
		put(out, "$'\\0'");
		return;
	}
	const char text[] = {'$', '\'', '\\', static_cast<char>('0' + (byte >> 6)),
	                     static_cast<char>('0' + ((byte >> 3) & 7)),
	                     static_cast<char>('0' + (byte & 7)), '\''};
	put(out, {text, sizeof text});
}

} // namespace

std::string_view head(std::string_view path, int64_t count) noexcept {
	ptrdiff_t s = static_cast<ptrdiff_t>(path.size()) - 1;
	while (s >= 0 && path[static_cast<size_t>(s)] == '/')
		--s;
	if (count <= 0) {
		while (s >= 0 && path[static_cast<size_t>(s)] != '/')
			--s;
		if (s < 0)
			return !path.empty() && path[0] == '/' ? std::string_view{"/"} : std::string_view{"."};
		while (s > 0 && path[static_cast<size_t>(s) - 1] == '/')
			--s;
		if (s == 0) {
			// Never the root slash; and a leading `//`, which some systems
			// give a meaning, stays two.
			s = 1;
			if (path.size() > 1 && path[1] == '/' && (path.size() == 2 || path[2] != '/'))
				s = 2;
		}
		return path.substr(0, static_cast<size_t>(s));
	}
	// The first `count` components, the leading slash one of them.
	for (ptrdiff_t p = 0; p < s; ++p) {
		if (path[static_cast<size_t>(p)] != '/')
			continue;
		if (--count <= 0)
			return path.substr(0, static_cast<size_t>(p == 0 ? 1 : p));
		while (static_cast<size_t>(p) + 1 < path.size() && path[static_cast<size_t>(p) + 1] == '/')
			++p;
	}
	return path;
}

std::string_view tail(std::string_view path, int64_t count) noexcept {
	size_t end = path.size();
	while (end > 0 && path[end - 1] == '/')
		--end;
	ptrdiff_t i = static_cast<ptrdiff_t>(end) - 1;
	while (i >= 0) {
		if (path[static_cast<size_t>(i)] != '/') {
			--i;
			continue;
		}
		if (--count > 0) {
			while (i > 0 && path[static_cast<size_t>(i) - 1] == '/')
				--i;
			--i;
			continue;
		}
		return path.substr(static_cast<size_t>(i) + 1, end - static_cast<size_t>(i) - 1);
	}
	return path.substr(0, end);
}

std::string_view root(std::string_view path) noexcept {
	for (size_t i = path.size(); i > 0 && path[i - 1] != '/'; --i)
		if (path[i - 1] == '.')
			return path.substr(0, i - 1);
	return path;
}

std::string_view extension(std::string_view path) noexcept {
	for (size_t i = path.size(); i > 0 && path[i - 1] != '/'; --i)
		if (path[i - 1] == '.')
			return path.substr(i);
	return {};
}

void change_case(std::string_view text, bool upper, tl::arena_array<char>& out) noexcept {
	unicode::change_case(text, upper ? unicode::case_change::upper : unicode::case_change::lower,
	                     [&](char c) { out.push(c); });
}

void quote(std::string_view text, tl::arena_array<char>& out) noexcept {
	for (size_t i = 0; i < text.size();) {
		const char c = text[i];
		const auto byte = static_cast<unsigned char>(c);
		if (byte >= 0x80) {
			const grapheme::decoded d = grapheme::decode(text, i);
			if (d.valid) {
				put(out, text.substr(i, d.length));
				i += d.length;
			} else {
				put_octal(out, byte);
				++i;
			}
			continue;
		}
		++i;
		if (byte < 0x20 || byte == 0x7F) {
			const char* named = nullptr;
			switch (c) {
				case '\n': named = "$'\\n'"; break;
				case '\t': named = "$'\\t'"; break;
				case '\r': named = "$'\\r'"; break;
				case '\a': named = "$'\\a'"; break;
				case '\b': named = "$'\\b'"; break;
				case '\f': named = "$'\\f'"; break;
				case '\v': named = "$'\\v'"; break;
				default: break;
			}
			if (named != nullptr)
				put(out, named);
			else
				put_octal(out, byte, i < text.size() ? text[i] : '\\');
			continue;
		}
		if (is_quoted_special(c) || (i == 1 && (c == '=' || c == '~')))
			out.push('\\');
		out.push(c);
	}
}

void unquote(std::string_view text, tl::arena_array<char>& out) noexcept {
	const size_t n = text.size();
	for (size_t i = 0; i < n;) {
		const char c = text[i];
		if (c == '\\') {
			if (i + 1 < n)
				out.push(text[i + 1]);
			i += 2;
		} else if ((c == '\'' || c == '"') && text.find(c, i + 1) == std::string_view::npos) {
			// A quote nothing closes is a byte, as zsh keeps it.
			out.push(c);
			++i;
		} else if (c == '\'') {
			size_t j = i + 1;
			while (j < n && text[j] != '\'')
				out.push(text[j++]);
			i = j + 1;
		} else if (c == '"') {
			size_t j = i + 1;
			for (; j < n && text[j] != '"'; ++j) {
				if (text[j] == '\\' && j + 1 < n && text[j + 1] != '\0' &&
				    std::strchr("$`\"\\\n", text[j + 1]) != nullptr)
					++j;
				out.push(text[j]);
			}
			i = j + 1;
		} else if (c == '$' && i + 1 < n && text[i + 1] == '\'') {
			size_t j = i + 2;
			while (j < n && text[j] != '\'')
				j += text[j] == '\\' ? 2 : 1;
			const std::string_view inner = text.substr(i + 2, (j < n ? j : n) - i - 2);
			for (size_t k = 0; k < inner.size();) {
				const syntax::ansi_c_step step = syntax::decode_zsh_escape(inner, k);
				nul_in_values = nul_in_values || step.truncates;
				for (uint8_t b = 0; b < step.count; ++b)
					out.push(static_cast<char>(step.bytes[b]));
				k += step.consumed;
			}
			i = j + 1;
		} else {
			out.push(c);
			++i;
		}
	}
}

void absolute(std::string_view path, std::string_view pwd, tl::arena_array<char>& out) noexcept {
	const size_t start = out.size();
	out.push('/');
	// Each component of `pwd` (when `path` is relative) and then of `path`,
	// with `.` dropped and `..` taking one back - never past the root.
	const auto take = [&out, start](std::string_view text) {
		size_t at = 0;
		while (at < text.size()) {
			while (at < text.size() && text[at] == '/')
				++at;
			size_t end = at;
			while (end < text.size() && text[end] != '/')
				++end;
			const std::string_view part = text.substr(at, end - at);
			at = end;
			if (part.empty() || part == ".")
				continue;
			if (part == "..") {
				size_t keep = out.size();
				while (keep > start + 1 && out[keep - 1] != '/')
					--keep;
				if (keep > start + 1)
					--keep;  // the slash before the component
				out.truncate(keep);
				continue;
			}
			if (out.size() > start + 1)
				out.push('/');
			put(out, part);
		}
	};
	if (path.empty() || path[0] != '/')
		take(pwd);
	take(path);
}

resolved_path resolve_prefix(std::string_view path, char* resolved) noexcept {
	char copy[PATH_MAX];
	if (path.size() >= sizeof copy)
		return {{}, path};
	std::memcpy(copy, path.data(), path.size());
	for (size_t end = path.size(); end > 0;) {
		copy[end] = '\0';
		if (::realpath(copy, resolved) != nullptr) {
			const std::string_view done{resolved, std::strlen(resolved)};
			std::string_view rest = path.substr(end);
			if (done.ends_with('/'))
				while (!rest.empty() && rest[0] == '/')
					rest.remove_prefix(1);
			return {done, rest};
		}
		if (end == 1)
			break;
		while (end > 0 && path[end - 1] != '/')
			--end;
		while (end > 1 && path[end - 1] == '/')
			--end;
	}
	return {{}, path};
}

void resolve_links(std::string_view path, tl::arena_array<char>& out) noexcept {
	char resolved[PATH_MAX];
	const resolved_path parts = resolve_prefix(path, resolved);
	put(out, parts.done);
	put(out, parts.rest);
}

bool substitute(std::string_view value, std::string_view left, std::string_view right,
                bool global, tl::arena_array<char>& out) noexcept {
	if (left.empty())
		return false;
	size_t at = value.find(left);
	if (at == std::string_view::npos)
		return false;
	// Each match can be replaced by something many times as long. The caller
	// says that the limit was passed (#505).
	const auto room_for = [&out](size_t more) {
		const size_t wanted = out.size() + more;
		if (wanted < tl::memory_limit::kCounted || wanted <= out.capacity() ||
		    tl::memory_limit::has_room(std::max(wanted, out.capacity() * 2))) [[likely]]
			return true;
		tl::memory_limit::pass();
		return false;
	};
	size_t from = 0;
	while (at != std::string_view::npos) {
		if (!room_for(at - from + right.size()))
			return true;
		put(out, value.substr(from, at - from));
		for (size_t i = 0; i < right.size(); ++i) {
			if (right[i] == '\\' && i + 1 < right.size())
				out.push(right[++i]);
			else if (right[i] == '&' && !room_for(left.size()))
				return true;
			else if (right[i] == '&')
				put(out, left);
			else
				out.push(right[i]);
		}
		from = at + left.size();
		if (!global)
			break;
		at = value.find(left, from);
	}
	put(out, value.substr(from));
	return true;
}

namespace {

// The bytes of the character at `i` that prints, 0 for a byte that does not: a
// control, or part of no UTF-8 character.
size_t printed_at(std::string_view text, size_t i) noexcept {
	const auto lead = static_cast<unsigned char>(text[i]);
	if (lead < 0x80)
		return lead >= 0x20 && lead != 0x7f ? 1 : 0;
	const size_t want = lead >= 0xF0 && lead < 0xF5 ? 4 : lead >= 0xE0 && lead < 0xF0 ? 3
	                    : lead >= 0xC2 && lead < 0xE0 ? 2 : 0;
	if (want == 0 || i + want > text.size())
		return 0;
	for (size_t k = 1; k < want; ++k)
		if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80)
			return 0;
	return lead == 0xC2 && static_cast<unsigned char>(text[i + 1]) < 0xA0 ? 0 : want;
}

} // namespace

bool append_ansi_c_quoted(std::string_view text, tl::string& out) {
	size_t at = 0;
	while (at < text.size()) {
		const size_t length = printed_at(text, at);
		if (length == 0)
			break;
		at += length;
	}
	if (at == text.size())
		return false;
	out += "$'";
	for (size_t i = 0; i < text.size();) {
		if (const size_t length = printed_at(text, i); length != 0) {
			if (text[i] == '\'' || text[i] == '\\')
				out += '\\';
			out += text.substr(i, length);
			i += length;
			continue;
		}
		const auto byte = static_cast<unsigned char>(text[i++]);
		out += '\\';
		if (byte >= 7 && byte <= 13) {
			out += "abtnvfr"[byte - 7];
		} else if (byte == 27) {
			out += 'E';
		} else {
			out += static_cast<char>('0' + (byte >> 6));
			out += static_cast<char>('0' + ((byte >> 3) & 7));
			out += static_cast<char>('0' + (byte & 7));
		}
	}
	out += '\'';
	return true;
}

} // namespace lesh::runtime::modifier
