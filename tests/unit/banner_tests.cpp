// The banner (leshper/banner.h): the three depths through the render core,
// `lesh --banner` through the real binary, and `lesh.banner` from Lua.

#include "leshper/banner.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <unistd.h>

#ifndef LESH_VERSION
#define LESH_VERSION "dev"
#endif

namespace {

using lesh::leshper::color_depth;

// The owner's art, spelled independently of the table it is checked against.
const std::string kPlain = std::string{
	"      ..               .x+=:.                  .-.\n"
	"x .d88\"               z`    ^%    .uef^\"      (   )   o\n"
	" 5888R                   .   <k :d88E          `-'\n"
	" '888R        .u       .@8Ned8\" `888E\n"
	"  888R     ud8888.   .@^%8888\"   888E .z8k\n"
	"  888R   :888'8888. x88:  `)8b.  888E~?888L\n"
	"  888R   d888 '88%\" 8888N=*8888  888E  888E\n"
	"  888R   8888.+\"     %8\"    R88  888E  888E\n"
	"  888R   8888L        @8Wou 9%   888E  888E\n"
	" .888B . '8888c. .+ .888888P`    888E  888E\n"
	" ^*888%   \"88888%   `   ^\"F     m888N= 888>\n"
	"   \"%       \"YP'                 `Y\"   888\n"
	"                                      J8P \n"
	"\n"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
	"\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\n"
	" a shell that speaks lua                       \xc2\xb7  v" LESH_VERSION "\n"};

std::string render(color_depth depth) {
	char bytes[lesh::leshper::kBannerCapacity];
	const std::size_t n = lesh::leshper::render_banner(depth, bytes, sizeof bytes);
	return {bytes, n};
}

std::size_t count(const std::string& text, std::string_view needle) {
	std::size_t n = 0;
	for (std::size_t at = text.find(needle); at != std::string::npos;
	     at = text.find(needle, at + needle.size()))
		++n;
	return n;
}

TEST(LeshperBanner, MonochromeIsTheArtWithTheVersionFilled) {
	EXPECT_EQ(render(color_depth::monochrome), kPlain);
}

TEST(LeshperBanner, TruecolorWrapsEveryLineInItsExactEscape) {
	const std::string text = render(color_depth::truecolor);
	EXPECT_EQ(text.rfind("\x1b[38;2;184;196;255m      ..   ", 0), 0u) << text;
	EXPECT_NE(text.find("\x1b[38;2;124;108;240m                                      J8P \x1b[0m\n"),
	          std::string::npos);
	EXPECT_NE(text.find("\x1b[38;2;107;115;148m\x1b[0m\n"), std::string::npos);
	EXPECT_EQ(count(text, "\x1b[38;2;"), 16u);
	EXPECT_EQ(count(text, "\x1b[0m\n"), 16u);
	EXPECT_EQ(count(text, "\x1b[38;5;"), 0u);
}

TEST(LeshperBanner, TwoFiftySixColoursUsesTheBlittersQuantizerAndNoTruecolor) {
	const std::string text = render(color_depth::indexed_256);
	EXPECT_EQ(count(text, "\x1b[38;2;"), 0u);
	EXPECT_EQ(count(text, "\x1b[38;5;"), 16u);
	const std::string first = "\x1b[38;5;" +
		std::to_string(lesh::leshper::quantize_to_256(184, 196, 255)) + "m      ..";
	EXPECT_EQ(text.rfind(first, 0), 0u) << text;
}

TEST(LeshperBanner, TheDepthIsPlainOffATerminalAndTheCapabilitiesOnOne) {
	using lesh::leshper::banner_depth;
	using lesh::leshper::terminal_capabilities;
	const auto caps = [](const char* term, const char* colorterm, const char* no_color) {
		return terminal_capabilities::from_env(term, colorterm, no_color);
	};
	EXPECT_EQ(banner_depth(false, caps("xterm-256color", "truecolor", nullptr)),
	          color_depth::monochrome);
	EXPECT_EQ(banner_depth(true, caps("xterm-256color", "truecolor", nullptr)),
	          color_depth::truecolor);
	EXPECT_EQ(banner_depth(true, caps("xterm-256color", nullptr, nullptr)),
	          color_depth::indexed_256);
	EXPECT_EQ(banner_depth(true, caps("xterm-256color", "truecolor", "1")),
	          color_depth::monochrome);
	EXPECT_EQ(banner_depth(true, caps("dumb", "truecolor", nullptr)), color_depth::monochrome);
}

TEST(LeshperBanner, ATooSmallBufferAnswersZero) {
	char bytes[64];
	EXPECT_EQ(lesh::leshper::render_banner(color_depth::monochrome, bytes, sizeof bytes), 0u);
}

// Through a pipe, so the best stdout supports is plain.
TEST(LeshperBanner, TheCommandLinePrintsThePlainArtOnAPipeAndExitsZero) {
	std::FILE* const out = ::popen(LESH_BINARY " --banner", "r");
	ASSERT_NE(out, nullptr);
	std::string text;
	char chunk[256];
	while (const std::size_t n = std::fread(chunk, 1, sizeof chunk, out))
		text.append(chunk, n);
	EXPECT_EQ(::pclose(out), 0);
	EXPECT_EQ(text, kPlain);
}

// --- lesh.banner ----------------------------------------------------------------

class LuaBanner : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;
	lesh::runtime::tree_walking_executor executor{pool, state};
	lesh::lua::runtime lua{state, executor, {dir.file("config/lesh"), dir.file("cache/luac")}};
	void SetUp() override { lua.set_reporting(false); }
	bool run(std::string_view code) { return lua.run_string(code, "t"); }
};

// Under ctest stdout is a pipe, so the best it supports is plain.
TEST_F(LuaBanner, TextIsTheSameBytesAndTheTableIsCallable) {
	if (::isatty(STDOUT_FILENO) == 1)
		GTEST_SKIP() << "stdout is a terminal";
	ASSERT_TRUE(run("lesh.var.banner_text = lesh.banner.text()\n"
	                "assert(getmetatable(lesh.banner).__call ~= nil)"))
		<< lua.last_error();
	std::string_view text;
	ASSERT_TRUE(state.lookup("banner_text", text));
	EXPECT_EQ(std::string{text}, kPlain);
}

// `lesh.banner()` is `write_banner` on fd 1: on a pipe, the plain art.
TEST_F(LuaBanner, CallingItWritesThePlainArtToAPipe) {
	int fds[2];
	ASSERT_EQ(::pipe(fds), 0);
	std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	::dup2(fds[1], STDOUT_FILENO);
	const bool ran = run("lesh.banner()");
	::dup2(saved, STDOUT_FILENO);
	::close(saved);
	::close(fds[1]);
	std::string text;
	char chunk[512];
	ssize_t n = 0;
	while ((n = ::read(fds[0], chunk, sizeof chunk)) > 0)
		text.append(chunk, static_cast<std::size_t>(n));
	::close(fds[0]);
	ASSERT_TRUE(ran) << lua.last_error();
	EXPECT_EQ(text, kPlain);
}

} // namespace
