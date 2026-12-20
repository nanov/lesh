#include "leshper/banner.h"

#include <cerrno>
#include <cstdint>
#include <string_view>
#include <unistd.h>

#ifndef LESH_VERSION
#define LESH_VERSION "dev"
#endif

namespace lesh::leshper {

namespace {

struct banner_line {
	std::string_view text;
	std::uint8_t r, g, b;
};

// The owner's art, byte for byte. The rule and the dot are UTF-8.
constexpr banner_line kBanner[] = {
	{"      ..               .x+=:.                  .-.", 184, 196, 255},
	{"x .d88\"               z`    ^%    .uef^\"      (   )   o", 179, 189, 254},
	{" 5888R                   .   <k :d88E          `-'", 174, 181, 252},
	{" '888R        .u       .@8Ned8\" `888E", 169, 174, 251},
	{"  888R     ud8888.   .@^%8888\"   888E .z8k", 164, 167, 250},
	{"  888R   :888'8888. x88:  `)8b.  888E~?888L", 159, 159, 249},
	{"  888R   d888 '88%\" 8888N=*8888  888E  888E", 154, 152, 248},
	{"  888R   8888.+\"     %8\"    R88  888E  888E", 149, 145, 246},
	{"  888R   8888L        @8Wou 9%   888E  888E", 144, 137, 245},
	{" .888B . '8888c. .+ .888888P`    888E  888E", 139, 130, 244},
	{" ^*888%   \"88888%   `   ^\"F     m888N= 888>", 134, 123, 242},
	{"   \"%       \"YP'                 `Y\"   888", 129, 115, 241},
	{"                                      J8P ", 124, 108, 240},
	{"", 107, 115, 148},
	{"───────────────────────────────────────────────────────", 107, 115, 148},
	{" a shell that speaks lua                       ·  v" LESH_VERSION, 107, 115, 148},
};

struct cursor {
	char* out;
	std::size_t capacity;
	std::size_t used = 0;
	bool ok = true;

	void put(std::string_view s) noexcept {
		if (!ok || s.size() > capacity - used) {
			ok = false;
			return;
		}
		for (char c : s)
			out[used++] = c;
	}
	void number(unsigned n) noexcept {
		char digits[3];
		int count = 0;
		do {
			digits[count++] = static_cast<char>('0' + n % 10);
			n /= 10;
		} while (n != 0);
		while (count > 0)
			put({&digits[--count], 1});
	}
};

} // namespace

std::size_t render_banner(color_depth depth, char* out, std::size_t capacity) noexcept {
	cursor c{out, capacity};
	for (const banner_line& line : kBanner) {
		if (depth == color_depth::truecolor) {
			c.put("\x1b[38;2;");
			c.number(line.r);
			c.put(";");
			c.number(line.g);
			c.put(";");
			c.number(line.b);
			c.put("m");
		} else if (depth == color_depth::indexed_256) {
			c.put("\x1b[38;5;");
			c.number(quantize_to_256(line.r, line.g, line.b));
			c.put("m");
		}
		c.put(line.text);
		if (depth != color_depth::monochrome)
			c.put("\x1b[0m");
		c.put("\n");
	}
	return c.ok ? c.used : 0;
}

bool write_banner(int fd, terminal_capabilities caps) noexcept {
	char bytes[kBannerCapacity];
	const std::size_t length =
		render_banner(banner_depth(::isatty(fd) == 1, caps), bytes, sizeof bytes);
	std::size_t done = 0;
	while (done < length) {
		const ssize_t n = ::write(fd, bytes + done, length - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		done += static_cast<std::size_t>(n);
	}
	return true;
}

} // namespace lesh::leshper
