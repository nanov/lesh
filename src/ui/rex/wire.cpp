#include "ui/rex/wire.h"

#include "substrate/numeric.h"

#include <array>
#include <cstring>

namespace lesh::ui::rex {

// ---------------------------------------------------------------------------
// CRC-32C
// ---------------------------------------------------------------------------

namespace {

constexpr std::array<std::uint32_t, 256> crc32c_table() {
	std::array<std::uint32_t, 256> t{};
	for (std::uint32_t i = 0; i < 256; ++i) {
		std::uint32_t c = i;
		for (int k = 0; k < 8; ++k)
			c = (c >> 1) ^ ((c & 1u) ? 0x82F63B78u : 0u);
		t[i] = c;
	}
	return t;
}

constexpr std::array<std::uint32_t, 256> kCrc32c = crc32c_table();

} // namespace

std::uint32_t crc32c(std::uint32_t crc, std::string_view bytes) noexcept {
	crc = ~crc;
	for (const char ch : bytes)
		crc = (crc >> 8) ^ kCrc32c[(crc ^ static_cast<unsigned char>(ch)) & 0xFFu];
	return ~crc;
}

// ---------------------------------------------------------------------------
// base64
// ---------------------------------------------------------------------------

void base64_encode(std::string_view bytes, tl::small_string& out) {
	static constexpr char digits[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::size_t i = 0;
	for (; i + 3 <= bytes.size(); i += 3) {
		const std::uint32_t v = (static_cast<unsigned char>(bytes[i]) << 16)
		                        | (static_cast<unsigned char>(bytes[i + 1]) << 8)
		                        | static_cast<unsigned char>(bytes[i + 2]);
		const char four[4] = {digits[(v >> 18) & 63], digits[(v >> 12) & 63],
		                      digits[(v >> 6) & 63], digits[v & 63]};
		out.append(four, 4);
	}
	const std::size_t left = bytes.size() - i;
	if (left == 0)
		return;
	std::uint32_t v = static_cast<unsigned char>(bytes[i]) << 16;
	if (left == 2)
		v |= static_cast<unsigned char>(bytes[i + 1]) << 8;
	const char four[4] = {digits[(v >> 18) & 63], digits[(v >> 12) & 63],
	                      left == 2 ? digits[(v >> 6) & 63] : '=', '='};
	out.append(four, 4);
}

bool base64url_decode(std::string_view text, tl::small_string& out) {
	std::uint32_t acc = 0;
	int bits = 0;
	for (const char ch : text) {
		int v;
		if (ch >= 'A' && ch <= 'Z')
			v = ch - 'A';
		else if (ch >= 'a' && ch <= 'z')
			v = ch - 'a' + 26;
		else if (ch >= '0' && ch <= '9')
			v = ch - '0' + 52;
		else if (ch == '-' || ch == '+')
			v = 62;
		else if (ch == '_' || ch == '/')
			v = 63;
		else if (ch == '=')
			break;
		else
			return false;
		acc = (acc << 6) | static_cast<std::uint32_t>(v);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
		}
	}
	return true;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

namespace {

std::size_t skip_ws(std::string_view s, std::size_t i) noexcept {
	while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
		++i;
	return i;
}

// The index one past the string starting at `i` (a quote), or npos.
std::size_t skip_string(std::string_view s, std::size_t i) noexcept {
	for (++i; i < s.size(); ++i) {
		if (s[i] == '\\')
			++i;
		else if (s[i] == '"')
			return i + 1;
	}
	return std::string_view::npos;
}

// The index one past the value starting at `i`, or npos. Nesting is counted,
// with strings skipped whole so a brace inside one does not count.
std::size_t skip_value(std::string_view s, std::size_t i) noexcept {
	i = skip_ws(s, i);
	if (i >= s.size())
		return std::string_view::npos;
	if (s[i] == '"')
		return skip_string(s, i);
	if (s[i] == '{' || s[i] == '[') {
		int depth = 0;
		while (i < s.size()) {
			const char c = s[i];
			if (c == '"') {
				i = skip_string(s, i);
				if (i == std::string_view::npos)
					return i;
				continue;
			}
			if (c == '{' || c == '[')
				++depth;
			else if (c == '}' || c == ']') {
				if (--depth == 0)
					return i + 1;
			}
			++i;
		}
		return std::string_view::npos;
	}
	// A number, true, false or null: up to the next delimiter.
	const std::size_t start = i;
	while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && s[i] != ' '
	       && s[i] != '\n' && s[i] != '\r' && s[i] != '\t')
		++i;
	return i == start ? std::string_view::npos : i;
}

std::string_view trim(std::string_view s) noexcept {
	const std::size_t a = skip_ws(s, 0);
	std::size_t b = s.size();
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r'))
		--b;
	return s.substr(a, b - a);
}

} // namespace

bool json_next_member(std::string_view object, std::size_t& at, std::string_view& key,
                      std::string_view& value) noexcept {
	std::size_t i = skip_ws(object, at);
	if (i >= object.size() || object[i] != (at == 0 ? '{' : ','))
		return false;
	i = skip_ws(object, i + 1);
	if (i >= object.size() || object[i] != '"')
		return false;
	const std::size_t key_end = skip_string(object, i);
	if (key_end == std::string_view::npos)
		return false;
	key = object.substr(i + 1, key_end - i - 2);
	i = skip_ws(object, key_end);
	if (i >= object.size() || object[i] != ':')
		return false;
	i = skip_ws(object, i + 1);
	const std::size_t end = skip_value(object, i);
	if (end == std::string_view::npos)
		return false;
	value = object.substr(i, end - i);
	at = end;
	return true;
}

bool json_next_element(std::string_view array, std::size_t& at, std::string_view& value) noexcept {
	std::size_t i = skip_ws(array, at);
	if (i >= array.size() || array[i] != (at == 0 ? '[' : ','))
		return false;
	i = skip_ws(array, i + 1);
	if (i >= array.size() || array[i] == ']')
		return false;
	const std::size_t end = skip_value(array, i);
	if (end == std::string_view::npos)
		return false;
	value = array.substr(i, end - i);
	at = end;
	return true;
}

std::string_view json_member(std::string_view object, std::string_view key) noexcept {
	std::string_view name;
	std::string_view value;
	for (std::size_t at = 0; json_next_member(object, at, name, value);)
		if (name == key)
			return value;
	return {};
}

std::string_view json_element(std::string_view array, std::size_t index) noexcept {
	array = trim(array);
	if (array.size() < 2 || array.front() != '[')
		return {};
	std::size_t i = skip_ws(array, 1);
	if (i < array.size() && array[i] == ']')
		return {};
	for (std::size_t n = 0;; ++n) {
		const std::size_t at = skip_ws(array, i);
		const std::size_t end = skip_value(array, at);
		if (end == std::string_view::npos)
			return {};
		if (n == index)
			return array.substr(at, end - at);
		i = skip_ws(array, end);
		if (i >= array.size() || array[i] != ',')
			return {};
		++i;
	}
}

namespace {

void put_utf8(char32_t cp, tl::small_string& out) {
	char b[4];
	std::size_t n;
	if (cp < 0x80) {
		b[0] = static_cast<char>(cp);
		n = 1;
	} else if (cp < 0x800) {
		b[0] = static_cast<char>(0xC0 | (cp >> 6));
		b[1] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 2;
	} else if (cp < 0x10000) {
		b[0] = static_cast<char>(0xE0 | (cp >> 12));
		b[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		b[2] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 3;
	} else {
		b[0] = static_cast<char>(0xF0 | (cp >> 18));
		b[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
		b[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		b[3] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 4;
	}
	out.append(b, n);
}

bool hex4(std::string_view s, std::size_t at, std::uint32_t& v) noexcept {
	if (at + 4 > s.size())
		return false;
	v = 0;
	for (std::size_t k = at; k < at + 4; ++k) {
		const char c = s[k];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= static_cast<std::uint32_t>(c - '0');
		else if (c >= 'a' && c <= 'f')
			v |= static_cast<std::uint32_t>(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			v |= static_cast<std::uint32_t>(c - 'A' + 10);
		else
			return false;
	}
	return true;
}

} // namespace

bool json_string(std::string_view raw, tl::small_string& out) {
	raw = trim(raw);
	if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"')
		return false;
	const std::string_view s = raw.substr(1, raw.size() - 2);
	std::size_t run = 0;
	for (std::size_t i = 0; i < s.size(); ++i) {
		if (s[i] != '\\')
			continue;
		out.append(s.substr(run, i - run));
		if (i + 1 >= s.size())
			return false;
		const char e = s[++i];
		switch (e) {
			case '"': out.push_back('"'); break;
			case '\\': out.push_back('\\'); break;
			case '/': out.push_back('/'); break;
			case 'b': out.push_back('\b'); break;
			case 'f': out.push_back('\f'); break;
			case 'n': out.push_back('\n'); break;
			case 'r': out.push_back('\r'); break;
			case 't': out.push_back('\t'); break;
			case 'u': {
				std::uint32_t v;
				if (!hex4(s, i + 1, v))
					return false;
				i += 4;
				if (v >= 0xD800 && v < 0xDC00 && i + 6 < s.size() + 0 && s[i + 1] == '\\'
				    && s[i + 2] == 'u') {
					std::uint32_t low;
					if (hex4(s, i + 3, low) && low >= 0xDC00 && low < 0xE000) {
						v = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00);
						i += 6;
					}
				}
				if (v >= 0xD800 && v < 0xE000)
					v = 0xFFFD;
				put_utf8(static_cast<char32_t>(v), out);
				break;
			}
			default: return false;
		}
		run = i + 1;
	}
	out.append(s.substr(run));
	return true;
}

std::string_view json_plain_string(std::string_view raw) noexcept {
	raw = trim(raw);
	if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"')
		return {};
	const std::string_view s = raw.substr(1, raw.size() - 2);
	return s.find('\\') == std::string_view::npos ? s : std::string_view{};
}

bool json_integer(std::string_view raw, std::int64_t& out) noexcept {
	// No fraction, no exponent: every integer Rex sends is written plainly.
	const numeric_result read = parse_integer(trim(raw), numeric_site::rex_message);
	if (read.status != numeric_parse::ok)
		return false;
	out = read.value;
	return true;
}

bool json_true(std::string_view raw) noexcept { return trim(raw) == "true"; }

void json_quote(std::string_view text, tl::small_string& out) {
	static constexpr char hex[] = "0123456789abcdef";
	out.push_back('"');
	std::size_t run = 0;
	for (std::size_t i = 0; i < text.size(); ++i) {
		const unsigned char c = static_cast<unsigned char>(text[i]);
		if (c >= 0x20 && c != '"' && c != '\\')
			continue;
		out.append(text.substr(run, i - run));
		if (c == '"' || c == '\\') {
			out.push_back('\\');
			out.push_back(static_cast<char>(c));
		} else {
			const char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
			out.append(esc, 6);
		}
		run = i + 1;
	}
	out.append(text.substr(run));
	out.push_back('"');
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

void ws_upgrade_request(std::string_view path, std::string_view protocol, std::string_view key,
                        tl::small_string& out) {
	out.append("GET ");
	out.append(path);
	out.append(" HTTP/1.1\r\nHost: rex\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
	           "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ");
	out.append(key);
	out.append("\r\nSec-WebSocket-Protocol: ");
	out.append(protocol);
	out.append("\r\n\r\n");
}

std::size_t ws_head_length(std::string_view in) noexcept {
	const std::size_t at = in.find("\r\n\r\n");
	return at == std::string_view::npos ? 0 : at + 4;
}

namespace {

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool same_ignoring_case(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i)
		if (lower(a[i]) != lower(b[i]))
			return false;
	return true;
}

} // namespace

bool ws_upgrade_accepted(std::string_view head, std::string_view protocol) noexcept {
	const std::size_t line_end = head.find("\r\n");
	if (line_end == std::string_view::npos)
		return false;
	const std::string_view status = head.substr(0, line_end);
	if (!status.starts_with("HTTP/1.1 101"))
		return false;
	bool protocol_ok = false;
	std::size_t i = line_end + 2;
	while (i < head.size()) {
		const std::size_t end = head.find("\r\n", i);
		if (end == std::string_view::npos || end == i)
			break;
		const std::string_view line = head.substr(i, end - i);
		i = end + 2;
		const std::size_t colon = line.find(':');
		if (colon == std::string_view::npos)
			continue;
		const std::string_view name = line.substr(0, colon);
		const std::string_view value = trim(line.substr(colon + 1));
		if (same_ignoring_case(name, "Sec-WebSocket-Protocol"))
			protocol_ok = value == protocol;
		else if (same_ignoring_case(name, "Sec-WebSocket-Extensions") && !value.empty())
			return false;
	}
	return protocol_ok;
}

void ws_frame(ws_opcode op, std::string_view payload, const unsigned char* mask,
              tl::small_string& out) {
	unsigned char head[14];
	std::size_t n = 0;
	head[n++] = static_cast<unsigned char>(0x80u | static_cast<unsigned>(op));
	const unsigned char masked = mask != nullptr ? 0x80u : 0u;
	const std::size_t len = payload.size();
	if (len < 126) {
		head[n++] = static_cast<unsigned char>(masked | len);
	} else if (len < 65536) {
		head[n++] = static_cast<unsigned char>(masked | 126u);
		head[n++] = static_cast<unsigned char>(len >> 8);
		head[n++] = static_cast<unsigned char>(len);
	} else {
		head[n++] = static_cast<unsigned char>(masked | 127u);
		for (int s = 56; s >= 0; s -= 8)
			head[n++] = static_cast<unsigned char>(static_cast<std::uint64_t>(len) >> s);
	}
	if (mask != nullptr)
		for (int k = 0; k < 4; ++k)
			head[n++] = mask[k];
	out.append(reinterpret_cast<const char*>(head), n);
	if (mask == nullptr) {
		out.append(payload);
		return;
	}
	const std::size_t at = out.size();
	out.append(payload);
	char* p = out.data() + at;
	for (std::size_t i = 0; i < len; ++i)
		p[i] = static_cast<char>(p[i] ^ static_cast<char>(mask[i & 3]));
}

std::ptrdiff_t ws_parse(char* in, std::size_t size, ws_frame_view& frame,
                        std::size_t limit) noexcept {
	if (size < 2)
		return 0;
	const auto b0 = static_cast<unsigned char>(in[0]);
	const auto b1 = static_cast<unsigned char>(in[1]);
	if ((b0 & 0x70u) != 0)
		return -1;  // a reserved bit: no extension was negotiated
	const unsigned op = b0 & 0x0Fu;
	if (!(op <= 2 || (op >= 8 && op <= 10)))
		return -1;
	std::size_t at = 2;
	std::uint64_t len = b1 & 0x7Fu;
	if (len == 126) {
		if (size < 4)
			return 0;
		len = (static_cast<std::uint64_t>(static_cast<unsigned char>(in[2])) << 8)
		      | static_cast<unsigned char>(in[3]);
		at = 4;
	} else if (len == 127) {
		if (size < 10)
			return 0;
		len = 0;
		for (int k = 2; k < 10; ++k)
			len = (len << 8) | static_cast<unsigned char>(in[k]);
		at = 10;
	}
	if (op >= 8 && (len > 125 || (b0 & 0x80u) == 0))
		return -1;
	if (len > limit)
		return -1;
	unsigned char mask[4] = {};
	const bool masked = (b1 & 0x80u) != 0;
	if (masked) {
		if (size < at + 4)
			return 0;
		std::memcpy(mask, in + at, 4);
		at += 4;
	}
	if (size - at < len)
		return 0;
	char* payload = in + at;
	if (masked)
		for (std::size_t i = 0; i < len; ++i)
			payload[i] = static_cast<char>(payload[i] ^ static_cast<char>(mask[i & 3]));
	frame.op = static_cast<ws_opcode>(op);
	frame.fin = (b0 & 0x80u) != 0;
	frame.payload = std::string_view{payload, static_cast<std::size_t>(len)};
	return static_cast<std::ptrdiff_t>(at + len);
}

} // namespace lesh::ui::rex
