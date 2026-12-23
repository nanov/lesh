#include "ui/terminal_signals.h"

#include "leshtl/decimal.h"
#include "ui/clipboard.h"

#include <cstring>

// See terminal_signals.h.

namespace lesh::ui::terminal_signals {

namespace {

constexpr std::string_view kST = "\x1b\\";

// A notification's title and body, at most this long once cleaned: a
// desktop banner shows a line or two, and a terminal's OSC buffer is finite.
constexpr std::size_t kTitleBytes = 256;
constexpr std::size_t kBodyBytes = 1024;

void append_base64(tl::small_string& out, std::string_view bytes) {
	const std::size_t at = out.size();
	out.resize(at + base64_size(bytes.size()));
	encode_base64(bytes, out.data() + at);
}

// The length of the valid UTF-8 sequence at `i`, or 0.
[[nodiscard]] std::size_t sequence_at(const unsigned char* bytes, std::size_t i,
                                      std::size_t n) noexcept {
	const unsigned char b = bytes[i];
	if (b < 0x80)
		return 1;
	std::size_t length = 0;
	if (b >= 0xC2 && b <= 0xDF)
		length = 2;
	else if (b >= 0xE0 && b <= 0xEF)
		length = 3;
	else if (b >= 0xF0 && b <= 0xF4)
		length = 4;
	if (length == 0 || i + length > n)
		return 0;
	for (std::size_t k = 1; k < length; ++k)
		if ((bytes[i + k] & 0xC0) != 0x80)
			return 0;
	// Overlong three- and four-byte forms, surrogates, past U+10FFFF.
	if (b == 0xE0 && bytes[i + 1] < 0xA0)
		return 0;
	if (b == 0xED && bytes[i + 1] >= 0xA0)
		return 0;
	if (b == 0xF0 && bytes[i + 1] < 0x90)
		return 0;
	if (b == 0xF4 && bytes[i + 1] >= 0x90)
		return 0;
	return length;
}

// --- SHA-256 (FIPS 180-4) -------------------------------------------------------

constexpr std::uint32_t kRound[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

[[nodiscard]] constexpr std::uint32_t rotr(std::uint32_t x, int n) noexcept {
	return x >> n | x << (32 - n);
}

struct sha256 {
	std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	unsigned char block[64] = {};
	std::size_t used = 0;
	std::uint64_t total = 0;

	void compress() noexcept {
		std::uint32_t w[64];
		for (int i = 0; i < 16; ++i)
			w[i] = std::uint32_t{block[4 * i]} << 24 | std::uint32_t{block[4 * i + 1]} << 16
			       | std::uint32_t{block[4 * i + 2]} << 8 | std::uint32_t{block[4 * i + 3]};
		for (int i = 16; i < 64; ++i) {
			const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
			const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
		for (int i = 0; i < 64; ++i) {
			const std::uint32_t t1 = k + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g))
			                         + kRound[i] + w[i];
			const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
			k = g;
			g = f;
			f = e;
			e = d + t1;
			d = c;
			c = b;
			b = a;
			a = t1 + t2;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		h[4] += e; h[5] += f; h[6] += g; h[7] += k;
	}

	void feed(std::string_view bytes) noexcept {
		total += bytes.size();
		for (const char c : bytes) {
			block[used++] = static_cast<unsigned char>(c);
			if (used == 64) {
				compress();
				used = 0;
			}
		}
	}

	void finish(char hex[64]) noexcept {
		const std::uint64_t bits = total * 8;
		block[used++] = 0x80;
		if (used > 56) {
			std::memset(block + used, 0, 64 - used);
			compress();
			used = 0;
		}
		std::memset(block + used, 0, 56 - used);
		for (int i = 0; i < 8; ++i)
			block[56 + i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
		compress();
		constexpr char digits[] = "0123456789abcdef";
		for (int i = 0; i < 8; ++i)
			for (int j = 0; j < 8; ++j)
				hex[8 * i + j] = digits[h[i] >> (28 - 4 * j) & 0xF];
	}
};

void append_resume(tl::small_string& out, std::string_view body, std::string_view token) {
	char mac[64];
	sha256_hex(body, ":", token, mac);
	out.append("\x1b]7577;");
	out.append(body);
	out.append(":mac=");
	out.append(std::string_view{mac, sizeof mac});
	out.append(kST);
}

void append_pid_time(tl::small_string& body, long long pid, long long time) {
	body.append("pid=");
	body.append(tl::decimal{pid}.view());
	body.append(":time=");
	body.append(tl::decimal{time}.view());
}

} // namespace

void append_line(tl::small_string& out, std::string_view text, std::size_t room) {
	const auto* const bytes = reinterpret_cast<const unsigned char*>(text.data());
	const std::size_t n = text.size();
	std::size_t written = 0;
	for (std::size_t i = 0; i < n;) {
		const std::size_t length = sequence_at(bytes, i, n);
		if (length == 0) {
			++i;  // not UTF-8: dropped
			continue;
		}
		const unsigned char b = bytes[i];
		if (length == 1 && (b < 0x20 || b == 0x7F)) {
			if ((b == '\n' || b == '\t') && written < room) {
				out.push_back(' ');
				++written;
			}
			++i;
			continue;
		}
		if (length == 2 && b == 0xC2 && bytes[i + 1] < 0xA0) {
			i += 2;  // C1, U+0080..U+009F
			continue;
		}
		if (written + length > room)
			break;
		out.append(text.substr(i, length));
		written += length;
		i += length;
	}
}

void append_program_status(tl::small_string& out, program_state state, std::string_view msg) {
	if (state == program_state::none)
		return;
	out.append("\x1b]7501;state=");
	switch (state) {
		case program_state::idle: out.append("idle"); break;
		case program_state::working: out.append("working"); break;
		default: out.append("error"); break;
	}
	out.append(":id=lesh:app=lesh");
	if (!msg.empty()) {
		tl::small_string line;
		append_line(line, msg, kStatusMessageBytes);
		if (!line.empty()) {
			out.append(":msg=");
			append_base64(out, std::string_view{line.data(), line.size()});
		}
	}
	out.append(kST);
}

void append_program_status_clear(tl::small_string& out) {
	out.append("\x1b]7501;state=clear:id=lesh");
	out.append(kST);
}

bool resume_token_valid(std::string_view token) noexcept {
	if (token.size() < 22 || token.size() > 64)
		return false;
	for (const char c : token)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'
		      || c == '-'))
			return false;
	return true;
}

void append_program_resume(tl::small_string& out, long long pid, long long time,
                           std::string_view program, std::string_view cwd,
                           std::string_view token) {
	if (program.empty() || program.front() != '/')
		return;
	tl::small_string body;
	append_pid_time(body, pid, time);
	body.append(":argv=");
	append_base64(body, program);
	if (!cwd.empty() && cwd.front() == '/') {
		body.append(":cwd=");
		append_base64(body, cwd);
	}
	append_resume(out, std::string_view{body.data(), body.size()}, token);
}

void append_program_resume_clear(tl::small_string& out, long long pid, long long time,
                                 std::string_view token) {
	tl::small_string body;
	append_pid_time(body, pid, time);
	body.append(":clear=1");
	append_resume(out, std::string_view{body.data(), body.size()}, token);
}

void sha256_hex(std::string_view a, std::string_view b, std::string_view c, char hex[64]) noexcept {
	sha256 hash;
	hash.feed(a);
	hash.feed(b);
	hash.feed(c);
	hash.finish(hex);
}

bool host_takes_progress(terminal_host host) noexcept {
	// Ghostty reads 9;4 since 1.2 and Rex embeds it. Others are left out
	// until known: to one that reads only iTerm2's OSC 9 the bytes are a
	// notification saying "4;3".
	return host == terminal_host::ghostty || host == terminal_host::rex;
}

void append_progress(tl::small_string& out, progress_state state, int percent) {
	out.append("\x1b]9;4;");
	out.append(tl::decimal{static_cast<int>(state)}.view());
	const bool with = state == progress_state::value
	                  || ((state == progress_state::error || state == progress_state::paused)
	                      && percent >= 0);
	if (with) {
		out.push_back(';');
		out.append(tl::decimal{percent < 0 ? 0 : percent > 100 ? 100 : percent}.view());
	}
	out.append(kST);
}

notify_form notification_form(terminal_host host) noexcept {
	switch (host) {
		case terminal_host::kitty: return notify_form::osc99;
		case terminal_host::ghostty:
		case terminal_host::rex:
		case terminal_host::wezterm: return notify_form::osc777;
		case terminal_host::iterm: return notify_form::osc9;
		default: return notify_form::none;
	}
}

void append_notification(tl::small_string& out, notify_form form, std::string_view title,
                         std::string_view body, bool unfocused_only) {
	tl::small_string head;
	append_line(head, title, kTitleBytes);
	tl::small_string rest;
	append_line(rest, body, kBodyBytes);
	const std::string_view t{head.data(), head.size()};
	const std::string_view b{rest.data(), rest.size()};
	switch (form) {
		case notify_form::none:
			return;
		case notify_form::osc9:
			out.append("\x1b]9;");
			out.append(t);
			if (!b.empty()) {
				out.append(": ");
				out.append(b);
			}
			out.append(kST);
			return;
		case notify_form::osc99:
			if (b.empty()) {
				out.append(unfocused_only ? std::string_view{"\x1b]99;o=unfocused;"}
				                          : std::string_view{"\x1b]99;;"});
				out.append(t);
				out.append(kST);
				return;
			}
			// The title not yet done (d=0), then the body that completes it.
			out.append(unfocused_only ? std::string_view{"\x1b]99;i=1:d=0:o=unfocused;"}
			                          : std::string_view{"\x1b]99;i=1:d=0;"});
			out.append(t);
			out.append(kST);
			out.append("\x1b]99;i=1:p=body;");
			out.append(b);
			out.append(kST);
			return;
		case notify_form::osc777:
			// The title ends at the first ';': one inside it is a comma.
			out.append("\x1b]777;notify;");
			for (const char c : t)
				out.push_back(c == ';' ? ',' : c);
			out.push_back(';');
			out.append(b);
			out.append(kST);
			return;
	}
}

bool append_finished_notification(tl::small_string& out, notify_form form,
                                  std::uint32_t threshold_ms, std::string_view line,
                                  std::uint64_t ms, int status, bool unfocused) {
	if (threshold_ms == 0 || ms < threshold_ms || status == 130 || form == notify_form::none)
		return false;
	const bool kitty = form == notify_form::osc99;
	if (!kitty && !unfocused)
		return false;
	tl::small_string body;
	const tl::decimal seconds{static_cast<long long>(ms / 1000)};
	if (status == 0) {
		body.append("finished in ");
	} else {
		body.append("failed (exit ");
		body.append(tl::decimal{status}.view());
		body.append(") after ");
	}
	body.append(seconds.view());
	body.push_back('s');
	append_notification(out, form, line, std::string_view{body.data(), body.size()}, kitty);
	return true;
}

} // namespace lesh::ui::terminal_signals
