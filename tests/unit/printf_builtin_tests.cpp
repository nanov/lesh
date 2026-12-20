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

// `printf` (#299). The byte-for-byte reference is dash, and the differential
// corpus (tests/spec/printf.spec) is where most of that is asserted; these are
// the parts a differential run cannot see - the bytes a NUL makes, the variable
// `-v` writes, and the two escapes where lesh is not dash.

namespace {

class PrintfFixture : public ::testing::Test {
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
		const std::string path = scratch.file("printf_capture.out");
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

	std::string value(std::string_view name) {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}
};

// Dash's reading is the sh preset's.
class PrintfTest : public PrintfFixture {
protected:
	PrintfTest() { state.install_emulation({emulation::sh, true}); }
};

// A default state is the lesh preset, whose printf is zsh's.
class PrintfZshTest : public PrintfFixture {};

} // namespace

TEST_F(PrintfTest, IsABuiltinReportedByPathname) {
	EXPECT_EQ(classify_builtin("printf"), builtin_kind::regular);
}

TEST_F(PrintfTest, TheFormatIsReusedUntilTheArgumentsAreGone) {
	EXPECT_EQ(capture("printf '%s-%s\\n' a b c"), "a-b\nc-\n");
	EXPECT_EQ(capture("printf 'x\\n' a b"), "x\n");
	EXPECT_EQ(capture("printf '%s\\n'"), "\n");
}

TEST_F(PrintfTest, AMissingCharacterArgumentIsANulByte) {
	// dash and zsh both print a NUL here; bash prints nothing.
	EXPECT_EQ(capture("printf '%c'"), std::string(1, '\0'));
	EXPECT_EQ(capture("printf '%3c|' ''"), std::string("  \0|", 4));
}

TEST_F(PrintfTest, PercentBKeepsNulBytesAndPadsAroundThem) {
	EXPECT_EQ(capture("printf '%b|' 'a\\0b'"), std::string("a\0b|", 4));
	EXPECT_EQ(capture("printf '%5b|' 'a\\0b'"), std::string("  a\0b|", 6));
	EXPECT_EQ(capture("printf '%.2b|' 'a\\0b'"), std::string("a\0|", 3));
}

TEST_F(PrintfTest, BackslashCInPercentBEndsEverything) {
	int status = -1;
	EXPECT_EQ(capture("printf '%s %b %s\\n' a 'b\\cc' d e f", &status), "a b");
	EXPECT_EQ(status, 0);
	// The status a bad number earned before the `\c` is kept.
	EXPECT_EQ(capture("printf '%d %b\\n' x 'y\\cz'", &status), "0 y");
	EXPECT_EQ(status, 1);
}

TEST_F(PrintfTest, AnInvalidNumberStillPrintsAndFailsWithOne) {
	int status = -1;
	EXPECT_EQ(capture("printf '%d|' 12abc x 3", &status), "12|0|3|");
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("printf '%d\\n' 99999999999999999999", &status), "9223372036854775807\n");
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("printf '%u\\n' -1", &status), "18446744073709551615\n");
	EXPECT_EQ(status, 0);
}

TEST_F(PrintfTest, ARefusedDirectiveStopsWithTwoAfterWhatCameBefore) {
	int status = -1;
	EXPECT_EQ(capture("printf 'ab%zcd'", &status), "ab");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("printf '%ld' 5", &status), "");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("printf 'a%'", &status), "a");
	EXPECT_EQ(status, 2);
}

// #380: glibc's fprintf wrote two gigabytes of blanks before refusing
// `%*s 2147483648`, and only Apple's libc refused first. A refusal now writes
// nothing of the conversion on either. The subshell's file-size limit bounds a
// regression to a SIGXFSZ status instead of a disk filled.
TEST_F(PrintfTest, AConversionPastIntMaxWritesNothingBeforeItIsRefused) {
	int status = -1;
	EXPECT_EQ(capture("( ulimit -f 64; printf 'a%*s|' 2147483648 x )", &status), "a");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("( ulimit -f 64; printf 'b%*s|' -2147483648 x )", &status), "b");
	EXPECT_EQ(status, 2);
	EXPECT_EQ(capture("( ulimit -f 64; printf 'c%+.2147483647d|' 5 )", &status), "c");
	EXPECT_EQ(status, 2);
	// Measured first, and still printed: a large precision that fits.
	EXPECT_EQ(capture("printf '%.100000000s|%.*s|' abc 100000000 de", &status), "abc|de|");
	EXPECT_EQ(status, 0);
}

TEST_F(PrintfZshTest, AConversionPastIntMaxWritesNothingBeforeItIsRefused) {
	int status = -1;
	EXPECT_EQ(capture("( ulimit -f 64; printf 'a%*s|' 2147483648 x )", &status), "a");
	EXPECT_NE(status, 0);
	EXPECT_LT(status, 128);
}

TEST_F(PrintfTest, BackslashEIsEscapeWhereDashPrintsItAsWritten) {
	// The divergence #299 was opened for: macOS's /usr/bin/printf has no `\e`.
	EXPECT_EQ(capture("printf '\\e[1m|\\E|'"), "\x1b[1m|\x1b|");
	EXPECT_EQ(capture("printf '%b' '\\e\\E'"), "\x1b\x1b");
}

TEST_F(PrintfTest, MinusVAssignsTheWholeOutputAndWritesNothing) {
	EXPECT_EQ(capture("printf -v x '%s-%s\\n' a b c"), "");
	EXPECT_EQ(value("x"), "a-b\nc-\n");
	EXPECT_EQ(run("printf -vy '<%d>' 7"), 0);
	EXPECT_EQ(value("y"), "<7>");
	EXPECT_EQ(run("printf -v z -- '%s' -v"), 0);
	EXPECT_EQ(value("z"), "-v");
}

TEST_F(PrintfTest, MinusVAssignsWhatCameBeforeABackslashC) {
	EXPECT_EQ(run("printf -v x '%b%s' 'a\\cb' c"), 0);
	EXPECT_EQ(value("x"), "a");
}

TEST_F(PrintfTest, MinusVLeavesTheVariableAloneWhenADirectiveIsRefused) {
	ASSERT_EQ(run("x=old"), 0);
	EXPECT_EQ(run("printf -v x 'ab%z' 2>/dev/null"), 2);
	EXPECT_EQ(value("x"), "old");
}

TEST_F(PrintfTest, MinusVOnAReadonlyVariableIsRefused) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#329, D11)
	ASSERT_EQ(run("readonly x=1"), 0);
	EXPECT_EQ(run("printf -v x hi 2>/dev/null"), 2);
	EXPECT_EQ(value("x"), "1");
	EXPECT_EQ(capture("printf -v x hi; echo after"), "after\n")
		<< "printf is a regular builtin: its failure does not exit the shell";
}

TEST_F(PrintfTest, MinusVRefusesANameNoExpansionCouldReach) {
	EXPECT_EQ(capture("printf -v 1x hi"), "");
	EXPECT_EQ(run("printf -v 1x hi 2>/dev/null"), 2);
	EXPECT_EQ(run("printf -v '' hi 2>/dev/null"), 2);
}

TEST_F(PrintfTest, UsageErrorsAreTwo) {
	EXPECT_EQ(run("printf 2>/dev/null"), 2);
	EXPECT_EQ(run("printf -x 2>/dev/null"), 2);
	EXPECT_EQ(run("printf -v 2>/dev/null"), 2);
	EXPECT_EQ(run("printf -v x 2>/dev/null"), 2);
	EXPECT_EQ(capture("printf -- -x"), "-x");
	EXPECT_EQ(capture("printf -"), "-");
}

// The zsh reading's operands are arithmetic: a bad one prints 0, the rest still
// print, and the status is 1.
TEST_F(PrintfZshTest, NumbersAreArithmetic) {
	EXPECT_EQ(capture("printf '%d|' 1+2 123.45 0x10 ''"), "3|123|16|0|");
	int status = -1;
	EXPECT_EQ(capture("printf '%d|%d' 3a 4", &status), "0|4");
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("printf '%d' \"'\xc3\xa9\""), "233") << "a quoted character's code point";
}

TEST_F(PrintfZshTest, ArgumentNumbersAndOutOfRangeStopping) {
	EXPECT_EQ(capture("printf '%2$d%1$d,' 1 2 3 4"), "21,43,");
	EXPECT_EQ(capture("printf '%*1$.*d|' 5 2 3 4"), "   03|   0|");
	int status = -1;
	EXPECT_EQ(capture("printf '%2$s,' 1 2 3", &status), "2,");
	EXPECT_EQ(status, 1);
	EXPECT_EQ(capture("printf '%0$s' a", &status), "");
	EXPECT_EQ(status, 1);
}

TEST_F(PrintfZshTest, PercentNCountsThePassAndPercentQQuotes) {
	EXPECT_EQ(capture("printf '%d%n' 123 val val val; printf '|%d' val"), "1233|1");
	EXPECT_EQ(capture("printf '%q|' '' 'a b' '~x' 'x~' $'\\t'"), "''|a\\ b|\\~x|x~|$'\\t'|");
}

TEST_F(PrintfZshTest, BackslashCAndHexInTheFormatAndTheOptions) {
	EXPECT_EQ(capture("printf '\\x25s|1\\c2' a; printf x"), "%s|1x");
	EXPECT_EQ(capture("printf -x; printf -; printf -- --"), "-x---");
	int status = -1;
	EXPECT_EQ(capture("printf --", &status), "");
	EXPECT_EQ(status, 1);
}

TEST_F(PrintfZshTest, MinusVIntoAnArrayTakesOnePassAnElement) {
	EXPECT_EQ(capture("typeset -a a; printf -v a '%s-' x y; print -l $a"), "x-\ny-\n");
	EXPECT_EQ(capture("typeset -a a; printf -v a '%s-' x; print ${(t)a}"), "scalar\n");
}
