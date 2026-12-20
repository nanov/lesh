#include "runtime/builtins.h"

#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

using namespace lesh::runtime;
using namespace lesh::syntax;

// `print` (#294). The reference is `zsh -f`, and tests/spec_zsh/print.spec is
// where most of that is asserted; these are the bytes a differential run shows
// least plainly - NULs, high bytes, and what a refusal leaves behind.

namespace {

class PrintTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		return ex.run(parse(pool, source));
	}

	// Standard output of `src`, through a file so NUL bytes survive.
	std::string capture(std::string_view src, int* status = nullptr) {
		const std::string path = scratch.file("print_capture.out");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > ";
		wrapped += path;
		wrapped += " 2>/dev/null";
		const int got = run(wrapped);
		if (status != nullptr)
			*status = got;
		std::ifstream in{path, std::ios::binary};
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}
};

} // namespace

TEST_F(PrintTest, IsARegularBuiltinReportedByName) {
	EXPECT_EQ(classify_builtin("print"), builtin_kind::regular);
	EXPECT_EQ(capture("command -v print"), "print\n");
}

TEST_F(PrintTest, TheFourOptions) {
	EXPECT_EQ(capture("print a b"), "a b\n");
	EXPECT_EQ(capture("print -l a b"), "a\nb\n");
	EXPECT_EQ(capture("print -n a b"), "a b");
	EXPECT_EQ(capture("print -N a b"), std::string("a\0b\0", 4));
	EXPECT_EQ(capture("print -lN a b"), std::string("a\nb\0", 4));
	EXPECT_EQ(capture("print -nN a b"), std::string("a\0b", 3));
	EXPECT_EQ(capture("print -r 'a\\tb'"), "a\\tb\n");
	EXPECT_EQ(capture("print -N"), std::string(1, '\0'));
	EXPECT_EQ(capture("print"), "\n");
}

TEST_F(PrintTest, TheOptionsEndWhereZshEndsThem) {
	EXPECT_EQ(capture("print -- -n"), "-n\n");
	EXPECT_EQ(capture("print - -n"), "-n\n");
	EXPECT_EQ(capture("print -n -- -"), "-");
	EXPECT_EQ(capture("print -1n a"), "-1n a\n");
	EXPECT_EQ(capture("print +n a"), "+n a\n");
	EXPECT_EQ(capture("print a -n"), "a -n\n");
	EXPECT_EQ(capture("print -n- a"), "a");
}

TEST_F(PrintTest, EscapesDecodeToBytes) {
	EXPECT_EQ(capture("print 'a\\0b'"), std::string("a\0b\n", 4));
	EXPECT_EQ(capture("print '\\0101|\\101|\\777'"), "\b1|A|\xff\n");
	EXPECT_EQ(capture("print '\\x41\\x4g|\\x|'"), std::string("A\x04g|\0|\n", 7));
	EXPECT_EQ(capture("print '\\e\\E\\q\\-'"), "\x1b\x1bq-\n");
	EXPECT_EQ(capture("print 'a\\'"), "a\\\n");
}

TEST_F(PrintTest, UnicodeEscapesAreUtf8AsZshWritesIt) {
	EXPECT_EQ(capture("print '\\u00e9|\\U0001F600|\\u41'"), "\xc3\xa9|\xf0\x9f\x98\x80|A\n");
	EXPECT_EQ(capture("print '\\ud800|\\U110000'"), "\xed\xa0\x80|\xf4\x90\x80\x80\n");
	EXPECT_EQ(capture("print '\\UFFFFFFFF'"), "\xff\xbf\xbf\xbf\xbf\xbf\n");
	EXPECT_EQ(capture("print '\\uZ'"), std::string("\0Z\n", 3));
}

TEST_F(PrintTest, MetaAndControlModifyTheNextByte) {
	EXPECT_EQ(capture("print '\\M-a|\\C-a|\\C-?|\\M-\\C-?|\\C-\\M-?|\\M\\x41'"),
	          "\xe1|\x01|\x7f|\xff|\x9f|\xc1\n");
	EXPECT_EQ(capture("print '\\M\\u00e9a|x\\M'"), "\xc3\xa9" "a|x\n");
}

TEST_F(PrintTest, BackslashCEndsEverythingAfterTheSeparator) {
	int status = -1;
	EXPECT_EQ(capture("print a 'b\\cc' d", &status), "a b");
	EXPECT_EQ(status, 0);
	EXPECT_EQ(capture("print -l a '\\c' b"), "a\n");
	EXPECT_EQ(capture("print -r 'a\\c'"), "a\\c\n");
}

// `-u FD` writes to that descriptor, the number in the word or the next one,
// and a descriptor past 2 the command opened works as well as 1 and 2.
TEST_F(PrintTest, DashUWritesToTheDescriptorItNames) {
	EXPECT_EQ(capture("print -u1 a b; print -u 1 c"), "a b\nc\n");
	EXPECT_EQ(capture("print -u2 a 2>/dev/null; print -u 3 x 3>&1"), "x\n");
	int status = -1;
	EXPECT_EQ(capture("print -u 2>/dev/null", &status), "");
	EXPECT_EQ(status, 1);
}

// The options that build the arguments first: what each one leaves.
TEST_F(PrintTest, TheSlowPathOptions) {
	EXPECT_EQ(capture("print -R -n a -r 'b\\t'; print -R -e 'c\\t'"), "a -r b\\tc\t\n");
	EXPECT_EQ(capture("print -m '[0-9]' one 2 three 4"), "2 4\n");
	EXPECT_EQ(capture("print -o b C a; print -O b C a; print -io b C a"), "C a b\nb a C\na b C\n");
	EXPECT_EQ(capture("print -C2 a b c; print -aC2 a b c"), "a  c\nb\na  b\nc  \n")
		<< "across pads every cell outside the last column, as zsh does";
	EXPECT_EQ(capture("print -X4 'a\\tb'"), "a   b\n");
	EXPECT_EQ(capture("print -f '<%s>' a b"), "<a><b>");
	EXPECT_EQ(capture("print -v x a b; print -r -- \"[$x]\""), "[a b]\n");
	EXPECT_EQ(capture("HOME=/h; print -D /h/x /hx"), "~/x /hx\n");
	int status = -1;
	EXPECT_EQ(capture("print -f", &status), "");
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("print -C 0 a", &status), "");
	EXPECT_EQ(status, 1);
}

TEST_F(PrintTest, RefusedOptionsPrintNothingAndFailWithTwo) {
	int status = -1;
	for (const char* letter : {"z", "s", "b", "S"}) {
		EXPECT_EQ(capture(std::string("print -l") + letter + " a", &status), "") << letter;
		EXPECT_EQ(status, 2) << letter;
	}
	EXPECT_EQ(capture("print -p a", &status), "") << "-p with no coprocess";
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("print -Q a", &status), "");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("print -n1 a", &status), "");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("print -Q; echo after"), "after\n")
		<< "print is a regular builtin: its failure does not exit the shell";
}

TEST_F(PrintTest, DashPExpandsPromptSequencesAfterTheEscapes) {
	// #370: runtime/prompt_escapes.h's renderer, on what the escapes left.
	EXPECT_EQ(capture("print -P '100%%' 'a%(?.ok.no)'"), "100% aok\n");
	EXPECT_EQ(capture("print -P '\\x25%%'"), "%\n");
	EXPECT_EQ(capture("print -rP '\\x41%%'"), "\\x41%\n");
	EXPECT_EQ(capture("print -lP a%% b%%"), "a%\nb%\n");
}
