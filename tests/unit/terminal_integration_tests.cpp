// THE TERMINAL'S SHELL INTEGRATION (#405), below the wire: where the layout
// puts the semantic prompt marks, how the blitter writes them among a
// repaint's cells, and the bytes of OSC 7, OSC 2, OSC 133 C/D and DECSCUSR.
// The wire itself is ui_pty_tests.cpp's.

#include "leshper/blit.h"
#include "leshper/layout.h"
#include "leshper/surface.h"
#include "leshper/text.h"
#include "ui/terminal_integration.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::leshper;
namespace integration = lesh::ui::terminal_integration;

namespace {

layout_input marked(std::uint16_t columns, std::uint16_t rows) {
	layout_input in;
	in.columns = columns;
	in.rows = rows;
	in.semantic_marks = true;
	return in;
}

std::vector<semantic_mark> marks_of(const layout& made) {
	return {made.prompt_marks.at.begin(), made.prompt_marks.at.begin() + made.prompt_marks.count};
}

constexpr semantic_mark A(std::uint16_t row, std::uint16_t column) {
	return {row, column, semantic_mark_kind::prompt_start};
}
constexpr semantic_mark P(std::uint16_t row, std::uint16_t column) {
	return {row, column, semantic_mark_kind::prompt_continuation};
}
constexpr semantic_mark B(std::uint16_t row, std::uint16_t column) {
	return {row, column, semantic_mark_kind::input_start};
}

std::string text_of(const lesh::tl::small_string& bytes) { return {bytes.data(), bytes.size()}; }

} // namespace

// ---------------------------------------------------------------------------
// Where the layout puts them
// ---------------------------------------------------------------------------

TEST(LeshperSemanticMarks, NoneUnlessAsked) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.semantic_marks = false;
	in.prompt = "$ ";
	EXPECT_TRUE(lay_out(pool, in).prompt_marks.empty());
}

TEST(LeshperSemanticMarks, APromptStartsAtTheOriginAndTheInputAfterIt) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "\x1b[1m$\x1b[m ";
	in.buffer = "ls";
	in.cursor = position::from_byte_offset(2);
	EXPECT_EQ(marks_of(lay_out(pool, in)), (std::vector<semantic_mark>{A(0, 0), B(0, 2)}));
}

TEST(LeshperSemanticMarks, EachLaterPromptLineIsAContinuation) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "top\nmid\n$ ";
	EXPECT_EQ(marks_of(lay_out(pool, in)),
	          (std::vector<semantic_mark>{A(0, 0), P(1, 0), P(2, 0), B(2, 2)}));
}

TEST(LeshperSemanticMarks, EachBufferLineHeadedByTheContinuationPromptIsMarked) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	in.continuation = "> ";
	in.buffer = "for x\ndo\n";
	in.cursor = position::from_byte_offset(9);
	EXPECT_EQ(marks_of(lay_out(pool, in)),
	          (std::vector<semantic_mark>{A(0, 0), B(0, 2), P(1, 0), B(1, 2), P(2, 0), B(2, 2)}));
}

TEST(LeshperSemanticMarks, APromptThatFillsItsRowPutsTheInputOnTheNext) {
	cluster_pool pool;
	layout_input in = marked(4, 4);
	in.prompt = "abcd";
	in.buffer = "x";
	in.cursor = position::from_byte_offset(1);
	EXPECT_EQ(marks_of(lay_out(pool, in)), (std::vector<semantic_mark>{A(0, 0), B(1, 0)}));
}

TEST(LeshperSemanticMarks, AScrolledWindowDropsTheMarksItDoesNotShow) {
	cluster_pool pool;
	layout_input in = marked(10, 3);
	in.prompt = "$ ";
	in.continuation = "> ";
	in.buffer = "a\nb\nc\nd\ne";
	in.cursor = position::from_byte_offset(in.buffer.size());
	const layout made = lay_out(pool, in);
	ASSERT_TRUE(made.scrolled());
	for (const semantic_mark& one : marks_of(made)) {
		EXPECT_LT(one.row, made.screen.rows());
		EXPECT_NE(one.kind, semantic_mark_kind::prompt_start) << "the prompt's row is scrolled away";
	}
	EXPECT_FALSE(made.prompt_marks.empty());
}

// ---------------------------------------------------------------------------
// How the blitter writes them
// ---------------------------------------------------------------------------

TEST(LeshperSemanticMarks, ARepaintWritesEachMarkBeforeItsCell) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	in.continuation = "> ";
	in.buffer = "ls\nx";
	in.cursor = position::from_byte_offset(4);
	const layout made = lay_out(pool, in);
	const blitter blit{pool};
	lesh::tl::small_string out;
	blit.paint_into(made.screen, out, &made.prompt_marks);
	EXPECT_EQ(text_of(out),
	          "\x1b]133;P;k=i\a\x1b]133;A;redraw=last;cl=line\a$ \x1b]133;B\als\x1b[K\r\x1b[1B"
	          "\x1b]133;P;k=s\a> \x1b]133;B\ax\x1b[K");
}

TEST(LeshperSemanticMarks, AnEmptyInputStillGetsItsB) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	const layout made = lay_out(pool, in);
	const blitter blit{pool};
	lesh::tl::small_string out;
	blit.paint_into(made.screen, out, &made.prompt_marks);
	// The blank tail is erased first, then B at the cell after the prompt -
	// where the cursor is placed anyway, so the move costs nothing extra.
	EXPECT_EQ(text_of(out), "\x1b]133;P;k=i\a\x1b]133;A;redraw=last;cl=line\a$\x1b[K\r\x1b[2C\x1b]133;B\a");
}

TEST(LeshperSemanticMarks, ThePromptStartCarriesTheAid) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	in.buffer = "ls";
	in.cursor = position::from_byte_offset(2);
	in.mark_aid = "4242";
	const layout made = lay_out(pool, in);
	const blitter blit{pool};
	lesh::tl::small_string out;
	blit.paint_into(made.screen, out, &made.prompt_marks);
	EXPECT_EQ(text_of(out),
	          "\x1b]133;P;k=i\a\x1b]133;A;redraw=last;cl=line;aid=4242\a$ \x1b]133;B\als\x1b[K");
}

TEST(LeshperSemanticMarks, ADiffWritesNoMark) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	in.buffer = "l";
	in.cursor = position::from_byte_offset(1);
	const layout before = lay_out(pool, in);
	in.buffer = "ls";
	in.cursor = position::from_byte_offset(2);
	const layout after = lay_out(pool, in);
	const blitter blit{pool};
	lesh::tl::small_string out;
	blit.update_into(before.screen, after.screen, out);
	EXPECT_EQ(text_of(out).find("\x1b]"), std::string::npos) << text_of(out);
}

TEST(LeshperSemanticMarks, WithoutMarksARepaintIsTheSameBytesAsBefore) {
	cluster_pool pool;
	layout_input in = marked(20, 4);
	in.prompt = "$ ";
	in.buffer = "ls";
	in.cursor = position::from_byte_offset(2);
	const layout made = lay_out(pool, in);
	const blitter blit{pool};
	lesh::tl::small_string with_none;
	lesh::tl::small_string plain;
	blit.paint_into(made.screen, with_none, nullptr);
	blit.paint_into(made.screen, plain);
	EXPECT_EQ(text_of(with_none), text_of(plain));
	EXPECT_EQ(text_of(plain), "$ ls\x1b[K");
}

// ---------------------------------------------------------------------------
// The other sequences
// ---------------------------------------------------------------------------

TEST(UiTerminalIntegration, CommandStartAndEnd) {
	lesh::tl::small_string out;
	integration::append_command_start(out);
	integration::append_command_end(out, true, 127, "4242");
	integration::append_command_end(out, true, 0);
	integration::append_command_end(out, false, 3, "4242");
	EXPECT_EQ(text_of(out),
	          "\x1b]133;C;\a\x1b]133;D;127;aid=4242\a\x1b]133;D;0\a\x1b]133;D\a");
}

TEST(UiTerminalIntegration, TheCwdIsAFileUrlWithItsPathEncoded) {
	lesh::tl::small_string out;
	integration::append_cwd(out, "my host", "/tmp/a b/\xC3\xA9/100%/x#y?z");
	EXPECT_EQ(text_of(out), "\x1b]7;file://my%20host/tmp/a%20b/%C3%A9/100%25/x%23y%3Fz\a");
}

TEST(UiTerminalIntegration, ControlBytesNeverReachTheCwd) {
	lesh::tl::small_string out;
	integration::append_cwd(out, "host\a", "/tmp/evil\x1b]2;pwned\a/dir\x7f");
	EXPECT_EQ(text_of(out), "\x1b]7;file://host/tmp/evil%5D2;pwned/dir\a");
	lesh::tl::small_string none;
	integration::append_cwd(none, "host", "");
	EXPECT_TRUE(none.empty());
}

TEST(UiTerminalIntegration, TheTitleDropsControlsAndKeepsUtf8Whole) {
	lesh::tl::small_string out;
	integration::append_title(out, "make\tall\n&& \x1b]0;x\a done");
	EXPECT_EQ(text_of(out), "\x1b]2;make all && ]0;x done\a");

	// Cut at the limit, backed off to the start of the sequence it would split.
	std::string long_title(integration::kTitleBytes - 1, 'a');
	long_title += "\xC3\xA9tail";
	lesh::tl::small_string cut;
	integration::append_title(cut, long_title);
	EXPECT_EQ(text_of(cut), "\x1b]2;" + std::string(integration::kTitleBytes - 1, 'a') + "\a");
}

TEST(UiTerminalIntegration, TheDirectoryTitleIsZshsShortPath) {
	const auto title = [](std::string_view pwd, std::string_view home) {
		lesh::tl::small_string out;
		integration::append_directory_title(out, pwd, home);
		const std::string text = text_of(out);
		return text.substr(4, text.size() - 5);  // between `ESC]2;` and BEL
	};
	EXPECT_EQ(title("/home/me", "/home/me"), "~");
	EXPECT_EQ(title("/home/me/src", "/home/me"), "~/src");
	EXPECT_EQ(title("/home/me/a/b", "/home/me"), "~/a/b");
	EXPECT_EQ(title("/home/me/a/b/c", "/home/me"), "\xE2\x80\xA6/a/b/c");
	EXPECT_EQ(title("/home/me/a/b/c/d", "/home/me"), "\xE2\x80\xA6/b/c/d");
	EXPECT_EQ(title("/home/mine", "/home/me"), "/home/mine");
	EXPECT_EQ(title("/", "/home/me"), "/");
	EXPECT_EQ(title("/usr/local/bin", "/home/me"), "/usr/local/bin");
	EXPECT_EQ(title("/usr/local/share/man", "/home/me"), "\xE2\x80\xA6/local/share/man");
}

TEST(UiTerminalIntegration, CursorShapes) {
	EXPECT_EQ(integration::cursor_shape(true, false), 1);
	EXPECT_EQ(integration::cursor_shape(true, true), 2);
	EXPECT_EQ(integration::cursor_shape(false, false), 5);
	EXPECT_EQ(integration::cursor_shape(false, true), 6);
	lesh::tl::small_string out;
	integration::append_cursor_shape(out, 6);
	integration::append_cursor_shape(out, 0);
	EXPECT_EQ(text_of(out), "\x1b[6 q\x1b[0 q");
}
