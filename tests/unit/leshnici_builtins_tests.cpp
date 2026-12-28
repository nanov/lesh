#include "leshnici/leshnici.h"

#include "leshnici/coreutils/builtins.h"
#include "leshnici/coreutils/filevercmp.h"
#include "leshnici/coreutils/quoting.h"
#include "leshtl_print.h"
#include "runtime/builtins.h"
#include "runtime/cooperation.h"
#include "runtime/executor.h"
#include "runtime/invocation.h"
#include "runtime/shell_state.h"
#include "runtime/signals.h"
#include "syntax/parser.h"
#include "interactive_signal_guard.h"
#include "signal_before_the_wait.h"

#include "temp_path.h"
#include "working_directory.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <functional>
#include <sys/wait.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <locale.h>
#include <cstring>
#if defined(__APPLE__)
#include <xlocale.h>  // `strcoll_l`, which <string.h> declares only through it
#endif
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

// leshnici's extension builtins, and the gate they sit behind (#165).
//
// TWO THINGS ARE UNDER TEST HERE AND THEY FAIL DIFFERENTLY. The SEAM - a second
// builtin table, borrowed, consulted after the core one and only when
// `set -o leshnici` is on - is a property of `runtime/`, and getting it wrong
// changes what a POSIX script does: a name that shadows `/bin/ls` in a shell
// that never asked for it is a conformance regression wearing a feature's
// clothes. The four UTILITIES are ordinary code whose bugs are ordinary. The
// first half is why the option cases come first and why they assert the
// fall-through to PATH with a marker rather than by eye.
class LeshniciBuiltinsTest : public ::testing::Test {
protected:
	// 64 KB, AND THE SIZE IS STILL LOAD-BEARING - it is #226's proof, kept small
	// ON PURPOSE.
	//
	// Every `run()` here parses into this pool and the tree is retained
	// afterwards, so a case that runs thirty commands - which the long-name cases
	// below do, one per spelling - exhausts this arena part way through and every
	// allocation after that is `buffer_pool::allocate`'s malloc fallback. Before
	// #226 the runtime dropped those blocks and LeakSanitizer went red at process
	// exit on a suite where all the cases passed - which is how #219 found the
	// leak, and why that ticket parked the pool at a megabyte with a note pointing
	// here. Now the overflow blocks are owned (`arena_blocks`), and this fixture
	// crossing the boundary on every long-name case is precisely what proves it:
	// enlarging the pool again would put the overflow path back out of the gate's
	// reach.
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	// THREE DIRECTORIES, NOT ONE. `ls` lists a directory, so a test that puts its
	// fixtures and the capture file in the same place is a test that asserts the
	// capture file's name - which is a self-fulfilling listing. `data/` holds what
	// is listed, `bin/` holds the marker `ls` that PATH finds, and the capture
	// file stays in the root where nothing looks.
	std::string data;
	std::string bin;

	void SetUp() override {
		lesh::leshnici::install_builtins(state);
		data = scratch.file("data");
		bin = scratch.file("bin");
		ASSERT_EQ(::mkdir(data.c_str(), 0755), 0);
		ASSERT_EQ(::mkdir(bin.c_str(), 0755), 0);
	}

	[[nodiscard]] std::string data_file(std::string_view name) const {
		return data + "/" + std::string{name};
	}

	int run(std::string_view src) {
		// A copy that dies with this call: a function the snippet defines owns
		// its body (#234), so nothing may lean on the text outliving the run.
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source);
		return ex.run(parsed);
	}

	std::string capture(std::string_view src) {
		const std::string path = scratch.file("leshnici_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		std::remove(path.c_str());
		return text.str();
	}

	void write_file(std::string_view name, std::string_view contents) {
		std::ofstream out{data_file(name), std::ios::binary};
		out << contents;
	}

	// A `ls` on PATH that says which one ran. The only way to tell the builtin
	// from the external command apart without reading `/bin/ls`'s mind.
	void install_marker_ls() {
		const std::string path = bin + "/ls";
		{
			std::ofstream out{path};
			out << "#!/bin/sh\necho EXTERNAL-LS\n";
		}
		::chmod(path.c_str(), 0755);
		ASSERT_TRUE(state.set("PATH", bin));
	}
};

} // namespace

// --- the option, and what it gates -------------------------------------------

TEST_F(LeshniciBuiltinsTest, TheTableIsInstalledButInertUntilTheOptionIsOn) {
	// INSTALLED IN BOTH MODES is main.cpp's decision: a table that was handed over
	// only when interactive could not be turned on by `set -o leshnici` in a
	// script, and the option would gate nothing.
	EXPECT_FALSE(state.extension_builtins().empty());
	EXPECT_FALSE(state.opts().leshnici);
	EXPECT_FALSE(state.extension_builtins_enabled());
	EXPECT_EQ(classify_builtin(state, "ls"), builtin_kind::none);
	EXPECT_FALSE(builtin_has_handler(state, "ls"));

	state.mutable_opts().leshnici = true;
	EXPECT_TRUE(state.extension_builtins_enabled());
	// REGULAR, NEVER SPECIAL: POSIX 2.14's set is closed and a failing `ls` must
	// not end a non-interactive shell that turned the option on.
	EXPECT_EQ(classify_builtin(state, "ls"), builtin_kind::regular);
	EXPECT_TRUE(builtin_has_handler(state, "ls"));
	// The state-free form answers for the PROGRAM and must not have moved: it is
	// what the registry tests and #35's static_assert are about.
	EXPECT_EQ(classify_builtin("ls"), builtin_kind::none);
	EXPECT_FALSE(builtin_has_handler("ls"));
}

TEST_F(LeshniciBuiltinsTest, EveryExtensionNameIsVisibleExactlyWhenTheOptionIs) {
	for (const extension_builtin& one : state.extension_builtins()) {
		state.mutable_opts().leshnici = false;
		EXPECT_EQ(classify_builtin(state, one.name), builtin_kind::none) << one.name;
		state.mutable_opts().leshnici = true;
		EXPECT_EQ(classify_builtin(state, one.name), builtin_kind::regular) << one.name;
		EXPECT_TRUE(builtin_has_handler(state, one.name)) << one.name;
	}
}

TEST_F(LeshniciBuiltinsTest, HelpListsAndDescribesTheExtensionSetOnlyWhenTheOptionIsOn) {
	// `help` lists what the command search would find (#148): the same gate as
	// `classify_builtin(state, name)`, so an extension name is absent while the
	// option is off and `help ls` does not describe a builtin that will not run.
	const auto lines = [](const std::string& text) {
		std::vector<std::string> out;
		std::istringstream in{text};
		for (std::string line; std::getline(in, line);)
			out.push_back(line);
		return out;
	};
	const auto has = [](const std::vector<std::string>& v, std::string_view name) {
		return std::find(v.begin(), v.end(), name) != v.end();
	};

	const std::vector<std::string> off = lines(capture("help"));
	EXPECT_TRUE(std::is_sorted(off.begin(), off.end()));
	EXPECT_TRUE(has(off, "cd"));
	for (const extension_builtin& one : state.extension_builtins())
		EXPECT_FALSE(has(off, one.name)) << one.name;
	EXPECT_EQ(run("help ls 2>/dev/null"), 1);

	state.mutable_opts().leshnici = true;
	const std::vector<std::string> on = lines(capture("help"));
	EXPECT_TRUE(std::is_sorted(on.begin(), on.end()));
	EXPECT_EQ(on.size(), off.size() + state.extension_builtins().size());
	for (const extension_builtin& one : state.extension_builtins()) {
		EXPECT_TRUE(has(on, one.name)) << one.name;
		const std::string name{one.name};
		const std::string text = capture("help " + name);
		// `[-` for one with options, `[operand...]` for `zi`, which has none.
		EXPECT_EQ(text.rfind("usage: " + name + " [", 0), 0u) << text;
		EXPECT_EQ(run("help " + name + " >/dev/null"), 0) << name;
	}
	EXPECT_NE(capture("help head").find("  -n COUNT   "), std::string::npos)
		<< "an extension's usage is write_usage over its own spec";
}

TEST_F(LeshniciBuiltinsTest, WithTheOptionOffTheNameFallsThroughToPath) {
	install_marker_ls();
	EXPECT_EQ(capture("ls"), "EXTERNAL-LS\n")
		<< "a script that never asked for the extension set must reach PATH, or "
		<< "every conformance case that runs `ls` would be measuring a different "
		<< "utility";
	// `command -v` has to agree with what would RUN, or the two answers are #35
	// again in a new table.
	const std::string described = capture("command -v ls");
	EXPECT_NE(described.find("/ls\n"), std::string::npos) << described;

	state.mutable_opts().leshnici = true;
	EXPECT_EQ(capture("command -v ls"), "ls\n")
		<< "a regular built-in the shell really implements is written by name";
	EXPECT_EQ(capture("ls " + bin), "ls\n")
		<< "and the builtin runs instead of the marker script, listing the "
		<< "directory rather than announcing itself";
}

TEST_F(LeshniciBuiltinsTest, TheOptionIsListedAndTogglesLikeAnyOther) {
	const std::string listing = capture("set -o");
	EXPECT_NE(listing.find("leshnici              off\n"), std::string::npos) << listing;
	EXPECT_EQ(run("set -o leshnici"), 0);
	EXPECT_TRUE(state.opts().leshnici);
	EXPECT_EQ(run("set +o leshnici"), 0);
	EXPECT_FALSE(state.opts().leshnici);
}

TEST(LeshniciBuiltinsInvocation, TheCommandLineNamesTheOptionOrLeavesItToMain) {
	// The tri-state main() reads. Unset means "nobody said", which is the only
	// answer that lets `lesh -o leshnici script.sh` survive the interactive
	// default written over it a line later.
	char* plain[] = {const_cast<char*>("lesh"), const_cast<char*>("-c"),
	                 const_cast<char*>(":"), nullptr};
	EXPECT_FALSE(parse_invocation(3, plain).leshnici.has_value());

	char* on[] = {const_cast<char*>("lesh"), const_cast<char*>("-o"),
	              const_cast<char*>("leshnici"), const_cast<char*>("-c"),
	              const_cast<char*>(":"), nullptr};
	const invocation enabled = parse_invocation(5, on);
	ASSERT_TRUE(enabled.leshnici.has_value());
	EXPECT_TRUE(*enabled.leshnici);
	EXPECT_TRUE(enabled.options.leshnici);

	char* off[] = {const_cast<char*>("lesh"), const_cast<char*>("+o"),
	               const_cast<char*>("leshnici"), const_cast<char*>("-c"),
	               const_cast<char*>(":"), nullptr};
	const invocation disabled = parse_invocation(5, off);
	ASSERT_TRUE(disabled.leshnici.has_value());
	EXPECT_FALSE(*disabled.leshnici);

	// ANOTHER `-o` MUST NOT LOOK LIKE THIS ONE. The two-seed probe that answers
	// `-i` copies the whole option struct across on every `-o` occurrence, which
	// is why this tri-state is recorded directly instead of derived from it.
	char* other[] = {const_cast<char*>("lesh"), const_cast<char*>("-o"),
	                 const_cast<char*>("xtrace"), const_cast<char*>("-c"),
	                 const_cast<char*>(":"), nullptr};
	EXPECT_FALSE(parse_invocation(5, other).leshnici.has_value());

	// And the rule main() applies to it, written down where it can be checked.
	EXPECT_TRUE(parse_invocation(3, plain).leshnici.value_or(/*interactive=*/true));
	EXPECT_FALSE(parse_invocation(3, plain).leshnici.value_or(/*interactive=*/false));
	EXPECT_TRUE(parse_invocation(5, on).leshnici.value_or(/*interactive=*/false));
}

TEST_F(LeshniciBuiltinsTest, ACollisionWithACoreBuiltinIsRefusedWhole) {
	// CORE WINS, and the refusal takes the whole table with it: a partially
	// installed set is a shell whose behaviour depends on which row was wrong.
	static constexpr std::array<extension_builtin, 2> collides = {{
		{"ls", &lesh::leshnici::coreutils::builtin_ls},
		{"cd", &lesh::leshnici::coreutils::builtin_ls},
	}};
	shell_state fresh;
	EXPECT_FALSE(fresh.set_extension_builtins(
		std::span<const extension_builtin>{collides}));
	EXPECT_TRUE(fresh.extension_builtins().empty());
	fresh.mutable_opts().leshnici = true;
	EXPECT_EQ(classify_builtin(fresh, "ls"), builtin_kind::none);
	// `cd` is still exactly what it was.
	EXPECT_EQ(classify_builtin(fresh, "cd"), builtin_kind::regular);
	EXPECT_TRUE(builtin_has_handler("cd"));
}

TEST_F(LeshniciBuiltinsTest, AnEmptyTableLeavesTheShellUnchanged) {
	shell_state fresh;
	EXPECT_TRUE(fresh.set_extension_builtins({}));
	fresh.mutable_opts().leshnici = true;
	// The option alone is not a table: `enabled` asks both questions.
	EXPECT_FALSE(fresh.extension_builtins_enabled());
	EXPECT_EQ(classify_builtin(fresh, "ls"), builtin_kind::none);
}

// --- the utilities -----------------------------------------------------------

namespace {

class LeshniciUtilitiesTest : public LeshniciBuiltinsTest {
protected:
	void SetUp() override {
		LeshniciBuiltinsTest::SetUp();
		state.mutable_opts().leshnici = true;
	}

	// A COMMAND WITH A TERMINAL ON THE OTHER SIDE OF FD 1.
	//
	// Half of what POSIX says about `ls` is conditional on there being one: the
	// multi-column default, and `-q`'s. A pipe cannot answer `isatty` and the
	// process's own terminal is not a test's to borrow (#134's rule), so this
	// dup's the SLAVE of an `openpty` pair over standard output for exactly the
	// length of one command and reads the master afterwards.
	//
	// KEEP THE OUTPUT SMALL. Nothing reads the master while the command runs, so
	// a listing bigger than the terminal's output queue would block inside the
	// builtin and hang the suite. Every caller here writes a handful of names.
	std::string capture_on_tty(const std::string& src, unsigned short columns = 80) {
		int master = -1;
		int slave = -1;
		struct winsize size {};
		size.ws_col = columns;
		size.ws_row = 24;
		if (::openpty(&master, &slave, nullptr, nullptr, &size) != 0)
			return {};
		::fcntl(master, F_SETFL, O_NONBLOCK);

		std::fflush(stdout);
		const int saved = ::dup(STDOUT_FILENO);
		(void)::dup2(slave, STDOUT_FILENO);
		(void)run(src);
		std::fflush(stdout);
		(void)::dup2(saved, STDOUT_FILENO);
		::close(saved);

		// DRAINED BEFORE THE SLAVE IS CLOSED. Closing a terminal descriptor with
		// output still queued waits for it to go out and then throws it away, which
		// is 600 ms of nothing per call - the same trap `ui_loop_tests`' pty pair
		// documents at its destructor.
		std::string raw;
		for (;;) {
			char buffer[4096];
			const ssize_t got = ::read(master, buffer, sizeof buffer);
			if (got <= 0)
				break;
			raw.append(buffer, static_cast<std::size_t>(got));
		}
		::close(slave);
		::close(master);
		// A terminal turns every `\n` into `\r\n` on the way out (ONLCR). The
		// carriage returns are the pty's and not the utility's.
		std::string text;
		for (const char c : raw)
			if (c != '\r')
				text.push_back(c);
		return text;
	}

	// A file's three times, set to `when`. `-t` and the long format's date rule
	// are both about times a test has to CHOOSE; letting the files carry whatever
	// the clock said would make the order they come out in a coincidence.
	void set_time(std::string_view name, std::time_t when) const {
		struct timeval times[2];
		times[0].tv_sec = when;
		times[0].tv_usec = 0;
		times[1] = times[0];
		ASSERT_EQ(::utimes(data_file(name).c_str(), times), 0);
	}
};

} // namespace

TEST_F(LeshniciUtilitiesTest, LsListsOneNamePerLineIntoAPipeOrAFile) {
	write_file("b.txt", "");
	write_file("a.txt", "");
	write_file(".hidden", "");
	// Sorted by bytes, and the dotfile left out. Output is a file here, so the
	// one-name-per-line form is the one POSIX asks for.
	EXPECT_EQ(capture("ls " + data), "a.txt\nb.txt\n");
	EXPECT_EQ(capture("ls -1 " + data), "a.txt\nb.txt\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusAIncludesTheDotFiles) {
	write_file(".hidden", "");
	write_file("plain", "");
	const std::string listing = capture("ls -a " + data);
	EXPECT_NE(listing.find(".hidden\n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("plain\n"), std::string::npos) << listing;
	// `.` and `..` are entries of the directory and `-a` means all of them.
	EXPECT_NE(listing.find("..\n"), std::string::npos) << listing;
}

TEST_F(LeshniciUtilitiesTest, LsMinusLWritesATotalAModeStringAndTheName) {
	write_file("sized", "0123456789");
	const std::string listing = capture("ls -l " + data);
	// THE `total` LINE COMES FIRST, and POSIX owes it for every long listing of a
	// DIRECTORY's contents - `ls -l dir`, never `ls -l file`, which is the case
	// below. #165's `ls` did not write one; a listing without it is not the
	// utility POSIX describes.
	EXPECT_EQ(listing.compare(0, 6, "total "), 0) << listing;
	const std::string row = listing.substr(listing.find('\n') + 1);
	EXPECT_EQ(row.compare(0, 1, "-"), 0) << row;
	EXPECT_NE(row.find(" 10 "), std::string::npos) << "the size column: " << row;
	EXPECT_NE(row.find("sized\n"), std::string::npos) << row;

	// A FILE OPERAND HAS NO TOTAL. There is no directory whose blocks it could
	// be the sum of, which is the line coreutils draws too.
	const std::string one = capture("ls -l " + data_file("sized"));
	EXPECT_EQ(one.compare(0, 1, "-"), 0) << one;
	EXPECT_EQ(one.find("total"), std::string::npos) << one;
}

TEST_F(LeshniciUtilitiesTest, LsNamesEachDirectoryOnlyWhenMoreThanOneWasAsked) {
	write_file("one", "");
	const std::string sub = data_file("sub");
	::mkdir(sub.c_str(), 0755);
	{
		std::ofstream out{sub + "/two"};
		out << "";
	}
	EXPECT_EQ(capture("ls " + sub), "two\n") << "one operand gets bytes, no header";
	const std::string both = capture("ls " + data + " " + sub);
	EXPECT_NE(both.find(data + ":\n"), std::string::npos) << both;
	EXPECT_NE(both.find(sub + ":\n"), std::string::npos) << both;
}

TEST_F(LeshniciUtilitiesTest, LsReportsAnOperandItCannotReachAndLeavesItOutOfTheListing) {
	write_file("here", "");
	// 2, AND THE LINE IS WHERE THE NAME CAME FROM. coreutils' `file_failure`
	// passes `command_line_arg` straight through to `set_exit_status`: an OPERAND
	// that is not there is the script naming something wrong, which is serious,
	// and an entry that turned up inside a directory and could not be stat'd is
	// the filesystem moving under a command that was right, which is minor. #165
	// answered 1 to both and said coreutils did too; it does not.
	EXPECT_EQ(run("ls " + data_file("nosuch") + " 2>/dev/null"), 2);

	// NOTHING ON STANDARD OUTPUT. The diagnostic is stderr's and the listing must
	// not name a path that is not there - `gobble_file` returns before the entry
	// joins the block, so `ls a b > names` leaves a file the next command can
	// read. Asserting only that the GOOD operand appears is what let this ship
	// wrong: the bad one was being printed beside it.
	EXPECT_EQ(capture("ls " + data_file("nosuch") + " 2>/dev/null"), "");
	const std::string listing =
		capture("ls " + data_file("nosuch") + " " + data + " 2>/dev/null");
	EXPECT_EQ(listing, "here\n") << listing;
	EXPECT_EQ(listing.find("nosuch"), std::string::npos)
		<< "the operand that was not there must not be in the listing: " << listing;

	// A directory it cannot OPEN is an operand too, and answers the same way -
	// with nothing on standard output, not even a header.
	const std::string locked = data_file("locked");
	ASSERT_EQ(::mkdir(locked.c_str(), 0755), 0);
	ASSERT_EQ(::chmod(locked.c_str(), 0), 0);
	if (::geteuid() != 0) {
		EXPECT_EQ(run("ls " + locked + " 2>/dev/null"), 2);
		EXPECT_EQ(capture("ls " + locked + " 2>/dev/null"), "");
	}
	ASSERT_EQ(::chmod(locked.c_str(), 0755), 0);
}

TEST_F(LeshniciUtilitiesTest, LsStillListsAnEntryInsideADirectoryThatItCannotStat) {
	// THE OTHER HALF OF THE RULE ABOVE, and the reason the two cases are not one
	// branch. A directory that is READABLE but not SEARCHABLE hands out its names
	// through `readdir` and refuses every `stat` on them, so the entry provably
	// exists and its attributes provably do not. Dropping it would make the
	// listing lie about what the directory holds, so it keeps a row of `?`s - and
	// the status is 1, because the command line was right.
	if (::geteuid() == 0)
		GTEST_SKIP() << "root is not refused the stat this case is about";
	const std::string closed = data_file("closed");
	ASSERT_EQ(::mkdir(closed.c_str(), 0755), 0);
	{
		std::ofstream out{closed + "/entry"};
		out << "x";
	}
	ASSERT_EQ(::chmod(closed.c_str(), 0600), 0);

	const std::string listing = capture("ls -l " + closed + " 2>/dev/null");
	EXPECT_NE(listing.find("?????????? "), std::string::npos) << listing;
	EXPECT_NE(listing.find(" entry\n"), std::string::npos)
		<< "the name readdir handed over is still listed: " << listing;
	EXPECT_EQ(run("ls -l " + closed + " >/dev/null 2>&1"), 1);
	// A format that needs no stat is not affected by one it never asked for.
	EXPECT_EQ(capture("ls " + closed + " 2>/dev/null"), "entry\n");
	EXPECT_EQ(run("ls " + closed + " >/dev/null 2>&1"), 0);

	ASSERT_EQ(::chmod(closed.c_str(), 0755), 0);
}

TEST_F(LeshniciUtilitiesTest, LsRefusesALetterItDoesNotHave) {
	// 2, and the shell survives: an extension builtin is regular, so a usage
	// error in one never ends a non-interactive shell however POSIX 2.8.1 reads.
	EXPECT_EQ(run("ls -Z 2>/dev/null"), 2);
	EXPECT_EQ(capture("ls -Z 2>/dev/null; echo reached"), "reached\n");
}

// --- ls: the five formats ----------------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsWritesColumnsAtATerminalAndOneNamePerLineIntoAPipe) {
	write_file("a", "");
	write_file("b", "");
	write_file("c", "");
	// THE DEFAULT IS A PROPERTY OF FD 1 and of nothing else (ls.c:2270), which is
	// the one rule #165 got right only by accident of having no other format.
	EXPECT_EQ(capture("ls " + data), "a\nb\nc\n");
	EXPECT_EQ(capture_on_tty("ls " + data), "a  b  c\n");
	// And the letters override it in both directions.
	EXPECT_EQ(capture_on_tty("ls -1 " + data), "a\nb\nc\n");
	EXPECT_EQ(capture("ls -C " + data), "a  b  c\n");
}

TEST_F(LeshniciUtilitiesTest, LsFillsColumnsDownwardsAndRowsAcross) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// FOUR NAMES, and the two formats disagree about which name goes where: `-C`
	// reads DOWN the first column and `-x` reads ACROSS the first row. It is the
	// single most visible difference between them and the one a hand-rolled
	// layout gets backwards.
	//
	// THE COUNTS ARE GNU coreutils', 9.11 and 9.12 alike (#219, #266). This case
	// asserted two columns for both until the column solver was ported whole: eight
	// columns hold `a  b  c` across, because the LAST column carries no gutter and the
	// candidate ceiling rounds up for exactly that reason. `/bin/ls -x -w 8` over
	// these four names answers `a  b  c` then `d`, and now so does this.
	EXPECT_EQ(capture("COLUMNS=8; ls -C " + data), "a  c\nb  d\n");
	EXPECT_EQ(capture("COLUMNS=8; ls -x " + data), "a  b  c\nd\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusMWrapsTheCommaListAtTheLineWidth) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// The wrap is decided BEFORE the comma is written, so a line never ends in a
	// bare comma-space; coreutils' `print_with_separator` is where that lives.
	EXPECT_EQ(capture("COLUMNS=8; ls -m " + data), "a, b, c,\nd\n");
	// ONLY A NAME THAT IS NOT THE LAST PAYS FOR ITS COMMA, and the line may be
	// filled exactly: coreutils 9.12 (#266). 9.11 wrapped the `d` at ten.
	EXPECT_EQ(capture("ls -m -w 10 " + data), "a, b, c, d\n");
	EXPECT_EQ(capture("ls -m -w 9 " + data), "a, b, c,\nd\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusMQuotesACommaInTheStylesThatCan) {
	write_file("a,b", "");
	write_file("c", "");
	// 9.12 (#266): under `-m` a comma in a name is a reason to quote it, in the
	// styles that have a way to - so `a,b` cannot read as two names. Literal has
	// none and leaves it be; gls 9.12's bytes.
	EXPECT_EQ(capture("ls -m --quoting-style=shell " + data), "'a,b', c\n");
	EXPECT_EQ(capture("ls -m -b " + data), "a\\,b, c\n");
	EXPECT_EQ(capture("ls -m -N " + data), "a,b, c\n");
	EXPECT_EQ(capture("ls -1 --quoting-style=shell " + data), "a,b\nc\n");
}

TEST_F(LeshniciUtilitiesTest, LsWritesANewlineInANameAsAQuestionMarkWhereItWouldSeparate) {
	write_file("n\nl", "");
	write_file("z", "");
	// coreutils 9.12's `qmark_newline` (#266): into a PIPE too, where `-q` is
	// off, a newline that would read as the line separator is a `?` - in the
	// partial styles, which are the ones that would otherwise write it raw.
	EXPECT_EQ(capture("ls " + data), "n?l\nz\n");
	EXPECT_EQ(capture("ls -C -w 20 " + data), "n?l  z\n");
	EXPECT_EQ(capture("ls --quoting-style=shell " + data), "'n?l'\nz\n");
	EXPECT_EQ(capture("ls -m " + data), "n?l, z\n");
	// Not where nothing separates by newline, and not when asked for raw bytes.
	EXPECT_EQ(capture("ls -m -w 0 " + data), "n\nl, z\n");
	EXPECT_EQ(capture("ls -C -w 0 " + data), "n\nl  z\n");
	EXPECT_EQ(capture("ls --show-control-chars " + data), "n\nl\nz\n");
	EXPECT_EQ(capture("ls --zero " + data), std::string("n\nl\0z\0", 6));
	// The escaping styles never wrote it raw in the first place.
	EXPECT_EQ(capture("ls -b " + data), "n\\nl\nz\n");
}

TEST_F(LeshniciUtilitiesTest, LsFitsColumnsWithCoreutils912sArithmetic) {
	// #266's own fixture: thirty-four names at thirty columns are FOUR columns in
	// 9.12, three in 9.11. The final column counts one cell and the line may be
	// filled exactly. gls 9.12's bytes.
	for (const std::string_view name : {"a", "bb", "big", "ccc"})
		write_file(name, "");
	for (int i = 1; i <= 30; ++i)
		write_file("file" + std::to_string(i), "");
	const std::string listing = capture("ls -C -w 30 " + data);
	EXPECT_EQ(listing.substr(0, listing.find('\n')), "a\tfile14\tfile22\tfile30");
}

TEST_F(LeshniciUtilitiesTest, LsDecodesTheWidthAsCoreutilsDoes) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// xstrtoumax with base 0 (#266): C's bases and leading blanks are widths,
	// and a width too large to hold - overflow included - is NO LIMIT, the one
	// line `-w 0` writes, rather than a refusal.
	EXPECT_EQ(capture("ls -C -w 0x8 " + data), "a  c\nb  d\n");
	EXPECT_EQ(capture("ls -C -w 010 " + data), "a  c\nb  d\n");
	EXPECT_EQ(capture("ls -C -w ' 8' " + data), "a  c\nb  d\n");
	EXPECT_EQ(capture("ls -C -w 99999999999999999999 " + data), "a  b  c  d\n");
	EXPECT_EQ(capture("ls -C -w 9223372036854775808 " + data), "a  b  c  d\n");
	EXPECT_EQ(capture("COLUMNS=0x8; ls -C " + data), "a  c\nb  d\n");
	EXPECT_EQ(run("ls -w 08 " + data + " 2>/dev/null"), 2) << "8 is not an octal digit";
	EXPECT_EQ(run("ls -w '8 ' " + data + " 2>/dev/null"), 2) << "trailing blanks are not";
	EXPECT_EQ(run("ls -w 12k " + data + " 2>/dev/null"), 2);
	EXPECT_EQ(run("ls -w -0 " + data + " 2>/dev/null"), 2);
}

TEST_F(LeshniciUtilitiesTest, LsMeasuresItsColumnsAgainstColumnsAndFallsBackToEighty) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// `$COLUMNS` IS THE SHELL'S OWN VARIABLE and this builtin reads it there, not
	// out of the environment - which is the one thing a builtin can do better
	// than the `/bin/ls` it replaces, because the variable reaches that one only
	// when it has been exported.
	EXPECT_EQ(capture("COLUMNS=8; ls -C " + data), "a  c\nb  d\n");
	// FOUR COLUMNS STILL HOLD TWO NAMES, which is not the arithmetic it looks
	// like: the final column is not padded, so `a  c` is exactly four cells wide.
	// #180 divided the width by the three-cell minimum and truncated, and answered
	// one column here where GNU coreutils 9.11 and 9.12 answer two - measured on
	// this machine with `ls -C -w 4`, and now reproduced (#219).
	EXPECT_EQ(capture("COLUMNS=4; ls -C " + data), "a  c\nb  d\n");
	// Junk is ignored rather than diagnosed: 80 is a better answer than a
	// complaint on every `ls` of a session whose COLUMNS is wrong.
	EXPECT_EQ(capture("COLUMNS=nonsense; ls -C " + data), "a  b  c  d\n");
	EXPECT_EQ(capture("ls -C " + data), "a  b  c  d\n");
}

TEST_F(LeshniciUtilitiesTest, TheLastFormatLetterWinsExceptThatMinusOneIsInertAfterMinusL) {
	write_file("a", "");
	const std::string file = data_file("a");
	const auto is_long = [](const std::string& text) { return text.compare(0, 1, "-") == 0; };

	// LAST ONE WINS for the mode group, which is what binding them all to one
	// field buys - the same tie-break `cd -LP` gets.
	EXPECT_FALSE(is_long(capture("ls -l -C " + file)));
	EXPECT_TRUE(is_long(capture("ls -C -l " + file)));
	EXPECT_FALSE(is_long(capture("ls -l -m " + file)));
	EXPECT_FALSE(is_long(capture("ls -lx " + file)));

	// `-1` IS THE EXCEPTION, and coreutils writes it down in one line: "-1 has no
	// effect after -l". It is not last-one-wins, and it is not "-l wins" either -
	// a `-C` in between takes the long format away and the `-1` then lands.
	EXPECT_TRUE(is_long(capture("ls -l -1 " + file)));
	EXPECT_TRUE(is_long(capture("ls -1 -l " + file)));
	EXPECT_TRUE(is_long(capture("ls -C -l -1 " + file)));
	EXPECT_FALSE(is_long(capture("ls -l -C -1 " + file)));
	// `-n`, `-g` and `-o` are the long format too, and carry the rule with them.
	EXPECT_TRUE(is_long(capture("ls -n -1 " + file)));
	EXPECT_TRUE(is_long(capture("ls -g -1 " + file)));
	EXPECT_TRUE(is_long(capture("ls -o -1 " + file)));
}

// --- ls: what is listed ------------------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsMinusBigAKeepsTheDotFilesAndDropsDotAndDotDot) {
	write_file(".hidden", "");
	write_file("plain", "");
	EXPECT_EQ(capture("ls -A " + data), ".hidden\nplain\n");
	// LAST ONE WINS between them, like every other mode group here.
	EXPECT_EQ(capture("ls -A -a " + data), ".\n..\n.hidden\nplain\n");
	EXPECT_EQ(capture("ls -a -A " + data), ".hidden\nplain\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusDListsTheDirectoryItselfAndNotItsContents) {
	write_file("inside", "");
	EXPECT_EQ(capture("ls -d " + data), data + "\n");
	// TWO `-d` OPERANDS ARE ONE BLOCK, and a block never gets a header - which is
	// what makes `ls -d */` usable in a script.
	const std::string sub = data_file("sub");
	ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
	EXPECT_EQ(capture("ls -d " + data + " " + sub), data + "\n" + sub + "\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusBigRWalksTheTreeAndNamesEveryLevel) {
	write_file("one", "");
	const std::string sub = data_file("sub");
	const std::string deep = sub + "/deep";
	ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(deep.c_str(), 0755), 0);
	{
		std::ofstream a{sub + "/two"};
		std::ofstream b{deep + "/three"};
	}
	// A HEADER PER LEVEL even for the single operand that would otherwise get
	// none, because with `-R` the levels are the only thing that says where a
	// name lives. Depth first, in the same order the names sorted.
	EXPECT_EQ(capture("ls -R " + data),
	          data + ":\none\nsub\n" +
	              "\n" + sub + ":\ndeep\ntwo\n" +
	              "\n" + deep + ":\nthree\n");
	// A subdirectory stays in its parent's listing AND gets a level of its own;
	// `.` and `..` are neither, or the walk would not end.
	const std::string with_dots = capture("ls -Ra " + data);
	EXPECT_NE(with_dots.find("\n.\n"), std::string::npos) << with_dots;
	EXPECT_EQ(with_dots.find(data + "/.:"), std::string::npos)
		<< "`.` must not be descended into: " << with_dots;
}

TEST_F(LeshniciUtilitiesTest, LsMinusBigRRefusesToWalkALoopAndSaysSo) {
	const std::string cycle = data_file("cyc");
	ASSERT_EQ(::mkdir(cycle.c_str(), 0755), 0);
	ASSERT_EQ(::symlink(".", (cycle + "/self").c_str()), 0);
	// WITHOUT `-L` THERE IS NO LOOP: a symlink is listed as the link it is and
	// never descended, so the walk terminates on its own.
	EXPECT_EQ(run("ls -R " + cycle + " >/dev/null 2>&1"), 0);
	// WITH IT, the device and inode of the directory being opened are compared
	// against the chain that is still open above it. coreutils calls this
	// serious, not minor - a tree the command cannot finish walking is not the
	// filesystem being unlucky.
	EXPECT_EQ(run("ls -RL " + cycle + " >/dev/null 2>&1"), 2);
}

TEST_F(LeshniciUtilitiesTest, LsFollowsASymbolicLinkOperandOnlyWhereItShould) {
	const std::string sub = data_file("sub");
	ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
	{
		std::ofstream inner{sub + "/inner"};
	}
	const std::string link = data_file("tolink");
	ASSERT_EQ(::symlink("sub", link.c_str()), 0);

	// THE DEFAULT IS coreutils' DEREF_COMMAND_LINE_SYMLINK_TO_DIR: an operand
	// that is a symlink to a DIRECTORY is the directory, because that is what the
	// person meant by naming it.
	EXPECT_EQ(capture("ls " + link), "inner\n");
	// A format that describes the link does not follow it, and that is decided by
	// `-l`, `-F` and `-d` rather than said out loud.
	EXPECT_NE(capture("ls -l " + link).find("-> sub"), std::string::npos);
	EXPECT_EQ(capture("ls -d " + link), link + "\n");
	// `-L` follows everything and `-H` follows the operand.
	EXPECT_EQ(capture("ls -lH " + link).find("-> sub"), std::string::npos);
	EXPECT_NE(capture("ls -lL " + link).find("inner"), std::string::npos);
}

// --- ls: the order -----------------------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsSortsByNameByTimeBySizeAndInReverse) {
	write_file("a", "xxx");
	write_file("b", "x");
	write_file("c", "xx");
	const std::time_t now = std::time(nullptr);
	set_time("a", now - 300);
	set_time("b", now - 100);
	set_time("c", now - 200);

	EXPECT_EQ(capture("ls " + data), "a\nb\nc\n");
	EXPECT_EQ(capture("ls -t " + data), "b\nc\na\n") << "newest first";
	EXPECT_EQ(capture("ls -S " + data), "a\nc\nb\n") << "largest first";
	// `-r` REVERSES THE WHOLE COMPARISON, tie-break included, which is what
	// coreutils' `rev_cmp_*` do by swapping their arguments.
	EXPECT_EQ(capture("ls -r " + data), "c\nb\na\n");
	EXPECT_EQ(capture("ls -rt " + data), "a\nc\nb\n");
	EXPECT_EQ(capture("ls -rS " + data), "b\nc\na\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusFIsUnsortedAndShowsTheDotFiles) {
	write_file(".hidden", "");
	write_file("plain", "");
	// `-f` IS `-a -U` AND NOTHING ELSE - one letter, two facts, which is what the
	// row's companion field is for. The order is the directory's own, so the test
	// asserts the SET rather than a sequence no filesystem promises.
	const std::string listing = capture("ls -f " + data);
	EXPECT_NE(listing.find(".hidden\n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("plain\n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("..\n"), std::string::npos) << listing;
	// And a later `-A` still wins over the `-a` it implied.
	EXPECT_EQ(capture("ls -fA " + data).find("..\n"), std::string::npos);
}

// --- ls: the long format's columns -------------------------------------------

TEST_F(LeshniciUtilitiesTest, TheLongFormatDropsAColumnForMinusGAndMinusOAndNumbersThemForMinusN) {
	write_file("a", "0123456789");
	const std::string file = data_file("a");
	// THE COLUMN LIST IS THE PRINTER (#183's constraint): `-g` and `-o` are the
	// long format with one entry taken out of it, and `-n` is the same list with
	// two of them rendered differently.
	const std::string owner = capture("ls -l " + file);
	const std::string numeric = capture("ls -n " + file);
	const std::string no_owner = capture("ls -g " + file);
	const std::string no_group = capture("ls -o " + file);

	// The file's own: on macOS a new file takes its folder's group, which under
	// /tmp is not the process's.
	struct stat info{};
	ASSERT_EQ(::stat(file.c_str(), &info), 0);
	const std::string uid = std::to_string(static_cast<long long>(info.st_uid));
	const std::string gid = std::to_string(static_cast<long long>(info.st_gid));
	EXPECT_NE(numeric.find(" " + uid + " " + gid + " "), std::string::npos) << numeric;
	// Dropping a column shortens the row by exactly that column and its space.
	EXPECT_LT(no_owner.size(), owner.size()) << owner << no_owner;
	EXPECT_LT(no_group.size(), owner.size()) << owner << no_group;
	EXPECT_LT(capture("ls -go " + file).size(), no_owner.size());
	// Every one of them is still the long format, and still ends in the name.
	for (const std::string* one : {&owner, &numeric, &no_owner, &no_group}) {
		EXPECT_EQ(one->compare(0, 1, "-"), 0) << *one;
		EXPECT_NE(one->find(" 10 "), std::string::npos) << "the size column: " << *one;
		EXPECT_EQ(one->substr(one->size() - file.size() - 1), file + "\n") << *one;
	}
}

TEST_F(LeshniciUtilitiesTest, TheLongFormatNamesASymbolicLinksTarget) {
	write_file("target", "");
	const std::string link = data_file("alink");
	ASSERT_EQ(::symlink("target", link.c_str()), 0);
	const std::string listing = capture("ls -l " + link);
	EXPECT_EQ(listing.compare(0, 1, "l"), 0) << listing;
	// The arrow and the target are part of the NAME cell, which is what lets
	// #183 move that column without the arrow coming loose from it.
	EXPECT_NE(listing.find(link + " -> target\n"), std::string::npos) << listing;
	// `-F` marks the TARGET's type after the arrow and puts NOTHING on the link's
	// own name - `print_long_format` ends in an if/else, so the entry gets its
	// arrow OR its indicator and never both (#221, measured against GNU 9.11;
	// this line asserted an `alink@` divergence until that harness crossed
	// `-l -F` with a symlink). A directory target wears its `/`, so both halves
	// of the rule are visible; the `@` itself still appears in the columned
	// formats, asserted below.
	const std::string dir_target = data_file("subdir");
	ASSERT_EQ(::mkdir(dir_target.c_str(), 0755), 0);
	ASSERT_EQ(::symlink("subdir", data_file("dlink").c_str()), 0);
	const std::string marked = capture("ls -lF " + data);
	EXPECT_NE(marked.find("alink -> target\n"), std::string::npos) << marked;
	EXPECT_NE(marked.find("dlink -> subdir/\n"), std::string::npos) << marked;
	EXPECT_EQ(marked.find("alink@"), std::string::npos) << marked;
	EXPECT_EQ(capture("ls -F " + data_file("alink")), data_file("alink") + "@\n");
}

TEST_F(LeshniciUtilitiesTest, TheLongFormatDatesRecentFilesByClockAndOldOnesByYear) {
	write_file("recent", "");
	write_file("ancient", "");
	const std::time_t now = std::time(nullptr);
	set_time("recent", now - 60);
	// Older than coreutils' half a Gregorian year (31,556,952 / 2 seconds).
	const std::time_t old_when = now - 20000000;
	set_time("ancient", old_when);

	std::tm broken {};
	ASSERT_NE(::localtime_r(&old_when, &broken), nullptr);
	char year[8];
	ASSERT_NE(std::strftime(year, sizeof year, "%Y", &broken), 0u);

	const std::string listing = capture("ls -l " + data);
	// The old row carries a YEAR where the recent one carries a clock, which is
	// the whole of coreutils' rule and the reason both are twelve columns wide.
	EXPECT_NE(listing.find(std::string{"  "} + year + " ancient"), std::string::npos) << listing;
	EXPECT_EQ(listing.find(std::string{"  "} + year + " recent"), std::string::npos) << listing;
	EXPECT_NE(listing.find(":"), std::string::npos) << "the recent row's clock: " << listing;
}

// --- ls: the frills ----------------------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsMinusIWritesTheSerialNumberAndMinusSTheBlocks) {
	// BIG ENOUGH TO OCCUPY BLOCKS. An empty file uses none, and `-s` and `-sk`
	// would then agree at zero for the wrong reason.
	write_file("a", std::string(8 * 1024, 'x'));
	struct stat st {};
	ASSERT_EQ(::stat(data_file("a").c_str(), &st), 0);
	const std::string inode = std::to_string(static_cast<unsigned long long>(st.st_ino));
	EXPECT_EQ(capture("ls -i " + data), inode + " a\n");

	// `-s` COUNTS KIBIBYTES, which is coreutils' default block size and NOT the
	// 512 #180 shipped - see #220 and the retired divergence at the top of
	// ls.cpp. An eight-kibibyte file occupies eight of them, and `-k` asks for
	// the unit that is already in force, so the two listings agree.
	const std::string blocks = capture("ls -s " + data);
	const std::string kibi = capture("ls -sk " + data);
	EXPECT_EQ(blocks.compare(0, 6, "total "), 0) << blocks;
	EXPECT_EQ(kibi, blocks) << "`-k` asks for the unit that is already the default";
	// A directory listing owes a total; a file operand has no directory to total.
	EXPECT_EQ(capture("ls -s " + data_file("a")).find("total"), std::string::npos);
}

TEST_F(LeshniciUtilitiesTest, LsMinusPAndMinusFMarkWhatAThingIs) {
	write_file("plain", "");
	write_file("runnable", "");
	ASSERT_EQ(::chmod(data_file("runnable").c_str(), 0755), 0);
	const std::string sub = data_file("sub");
	ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
	ASSERT_EQ(::symlink("plain", data_file("alink").c_str()), 0);

	// `-p` MARKS DIRECTORIES AND NOTHING ELSE; `-F` names every type it can.
	EXPECT_EQ(capture("ls -p " + data), "alink\nplain\nrunnable\nsub/\n");
	EXPECT_EQ(capture("ls -F " + data), "alink@\nplain\nrunnable*\nsub/\n");
	// LAST ONE WINS, because they are one field.
	EXPECT_EQ(capture("ls -Fp " + data), "alink\nplain\nrunnable\nsub/\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusQWritesAQuestionMarkForAControlCharacter) {
	write_file("wi\tde", "");
	// INTO A PIPE THE NAME IS THE NAME. A `?` written where a script is about to
	// read the byte back would corrupt the very thing it is listing, which is why
	// POSIX makes the substitution a property of the terminal.
	EXPECT_EQ(capture("ls " + data), "wi\tde\n");
	EXPECT_EQ(capture("ls -q " + data), "wi?de\n");
	// And at a terminal it is the default, `-q` or not - under the bsd flavour.
	// The gnu flavour's terminal default is the shell-escape QUOTING STYLE
	// (#222), whose escape removes the control byte before the `?` substitution
	// finds it, so the same terminal shows `$'\t'` instead. Both sides are
	// asserted: this line follows the compiled flavour, and the pure-function
	// cases in the #222 section below hold both flavours in this one binary.
	EXPECT_EQ(capture_on_tty("ls -1 " + data),
	          lesh::leshnici::coreutils::kGFlavor == lesh::leshnici::coreutils::g_flavor::bsd
	              ? "wi?de\n"
	              : "'wi'$'\\t''de'\n");
}

// --- ls: coreutils' long spellings (#219) ------------------------------------

TEST_F(LeshniciUtilitiesTest, EveryLongNameIsTheLetterItSpells) {
	write_file(".hidden", "");
	write_file("plain", "");
	// COREUTILS' OWN NAMES, checked against the letters they stand for rather
	// than against a remembered listing: if the two agree, the row is right, and
	// the letter already has a case of its own above.
	const auto same = [this](const std::string& long_form, const std::string& letters) {
		EXPECT_EQ(capture("ls " + long_form + " " + data),
		          capture("ls " + letters + " " + data))
			<< long_form << " should be " << letters;
	};
	same("--all", "-a");
	same("--almost-all", "-A");
	same("--directory", "-d");
	same("--recursive", "-R");
	same("--reverse", "-r");
	same("--classify", "-F");
	same("--inode", "-i");
	same("--size", "-s");
	same("--kibibytes -s", "-sk");
	same("--human-readable -l", "-lh");
	same("--numeric-uid-gid", "-n");
	same("--dereference", "-L");
	same("--dereference-command-line", "-H");
	same("--hide-control-chars", "-q");
	same("--ignore-backups", "-B");
	same("--width=40 -C", "-w 40 -C");
	same("--tabsize=4 -C -w 40", "-T 4 -C -w 40");

	// `--no-group` IS COREUTILS' `-G`, which this table deliberately does not have
	// (#181 owns the letter, because GNU and BSD disagree about what it means). So
	// the behaviour arrives under the name alone - and it is NOT `-o`, which is
	// the long format AND the dropped column where this is only the column.
	const std::string plain = capture("ls --no-group " + data);
	EXPECT_EQ(plain, capture("ls " + data)) << "outside the long format it shows nothing";
	EXPECT_EQ(capture("ls --no-group -l " + data), capture("ls -o " + data));
}

TEST_F(LeshniciUtilitiesTest, LsFormatWordNamesTheSameFiveFormatsTheLettersDo) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	const std::string files = " " + data;
	EXPECT_EQ(capture("ls --format=single-column" + files), capture("ls -1" + files));
	EXPECT_EQ(capture("COLUMNS=8; ls --format=vertical" + files), capture("COLUMNS=8; ls -C" + files));
	EXPECT_EQ(capture("COLUMNS=8; ls --format=horizontal" + files), capture("COLUMNS=8; ls -x" + files));
	EXPECT_EQ(capture("COLUMNS=8; ls --format=across" + files), capture("COLUMNS=8; ls -x" + files));
	EXPECT_EQ(capture("COLUMNS=8; ls --format=commas" + files), capture("COLUMNS=8; ls -m" + files));
	EXPECT_EQ(capture("ls --format=long" + files), capture("ls -l" + files));
	EXPECT_EQ(capture("ls --format=verbose" + files), capture("ls -l" + files));

	// AN UNAMBIGUOUS PREFIX IS THE WORD, which is GNU's argmatch and not a
	// convenience this invented: `comm` names `commas` and nothing else does.
	EXPECT_EQ(capture("COLUMNS=8; ls --format=comm" + files), capture("COLUMNS=8; ls -m" + files));
	// `l` matches `long` AND `verbose`... no, `long` alone; but `v` matches
	// `verbose` and `vertical`, which name two different formats, so it is
	// refused rather than guessed.
	EXPECT_EQ(run("ls --format=v" + files + " 2>/dev/null"), 2);
	EXPECT_EQ(run("ls --format=bogus" + files + " 2>/dev/null"), 2);
	// And the whole group is still last-one-wins across the two spellings.
	EXPECT_EQ(capture("ls --format=long -1" + files), capture("ls -l -1" + files));
	EXPECT_EQ(capture("COLUMNS=8; ls -m --format=vertical" + files),
	          capture("COLUMNS=8; ls -C" + files));
}

TEST_F(LeshniciUtilitiesTest, LsTimeWordNamesTheSameThreeTimesMinusCAndMinusUDo) {
	write_file("a", "");
	const std::string files = " " + data;
	for (const std::string_view word : {"atime", "access", "use", "a"})
		EXPECT_EQ(capture("ls -l --time=" + std::string{word} + files), capture("ls -lu" + files))
			<< word;
	for (const std::string_view word : {"ctime", "status"})
		EXPECT_EQ(capture("ls -l --time=" + std::string{word} + files), capture("ls -lc" + files))
			<< word;
	for (const std::string_view word : {"mtime", "modification", "m"})
		EXPECT_EQ(capture("ls -l --time=" + std::string{word} + files), capture("ls -l" + files))
			<< word;
	EXPECT_EQ(run("ls -l --time=bogus" + files + " 2>/dev/null"), 2);
	// `birth` and `creation` arrived with #223 and made `c` AMBIGUOUS - it now
	// prefixes `ctime` AND `creation`, which name different clocks, so argmatch
	// refuses it exactly as coreutils does (measured; gls's argmatch exits 1
	// where every parse error in this tree is #219's 2, the same split the
	// `--time=bogus` line above already pins). `ct` is still one word.
	EXPECT_EQ(run("ls -l --time=c" + files + " 2>/dev/null"), 2);
	EXPECT_EQ(capture("ls -l --time=ct" + files), capture("ls -lc" + files));
}

TEST_F(LeshniciUtilitiesTest, LsIndicatorStyleNamesTheMarksAndFileTypeDropsTheStar) {
	write_file("plain", "");
	write_file("runnable", "");
	ASSERT_EQ(::chmod(data_file("runnable").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("plain", data_file("alink").c_str()), 0);

	EXPECT_EQ(capture("ls --indicator-style=none " + data), capture("ls " + data));
	EXPECT_EQ(capture("ls --indicator-style=slash " + data), capture("ls -p " + data));
	EXPECT_EQ(capture("ls --indicator-style=classify " + data), capture("ls -F " + data));
	// `--file-type` IS `-F` WITHOUT THE `*`, and that is the whole of it: a
	// directory, a symlink, a fifo and a socket all still get their mark, and an
	// executable regular file gets nothing. coreutils' own wording is "likewise,
	// except do not append `*`".
	EXPECT_EQ(capture("ls --file-type " + data), "alink@\nplain\nrunnable\nsub/\n");
	EXPECT_EQ(capture("ls --indicator-style=file-type " + data), capture("ls --file-type " + data));
	EXPECT_EQ(capture("ls --indicator-style=f " + data), capture("ls --file-type " + data));
	// One field, so the last of them wins whichever way it was spelled.
	EXPECT_EQ(capture("ls -F --indicator-style=none " + data), capture("ls " + data));
	EXPECT_EQ(run("ls --indicator-style=bogus " + data + " 2>/dev/null"), 2);
}

// --- ls: what is left out (#219) ---------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsMinusBigBSkipsTheBackupNamesEvenUnderMinusA) {
	write_file("keep", "");
	write_file("keep~", "");
	write_file(".dot", "");
	write_file(".dot~", "");
	EXPECT_EQ(capture("ls -B " + data), "keep\n");
	// `-B` IS TWO IGNORE PATTERNS AND NOT A FLAG - coreutils adds `*~` and `.*~`
	// to the list `-a` does NOT turn off - so `ls -aB` shows the dot file and
	// still hides the dot file's backup.
	const std::string all = capture("ls -aB " + data);
	EXPECT_NE(all.find(".dot\n"), std::string::npos) << all;
	EXPECT_EQ(all.find(".dot~"), std::string::npos) << all;
	EXPECT_EQ(all.find("keep~"), std::string::npos) << all;
}

TEST_F(LeshniciUtilitiesTest, LsIgnoreAndHideDifferOnlyInWhetherMinusAOverridesThem) {
	write_file("keep", "");
	write_file("drop.o", "");
	write_file("drop.a", "");
	EXPECT_EQ(capture("ls --ignore=drop.o " + data), "drop.a\nkeep\n");
	EXPECT_EQ(capture("ls --hide=drop.o " + data), "drop.a\nkeep\n");
	// EVERY OCCURRENCE COUNTS, which is what the sink in args exists for: a
	// second `--ignore` that replaced the first would silently list a file the
	// command line asked to hide.
	EXPECT_EQ(capture("ls -I drop.o -I drop.a " + data), "keep\n");
	EXPECT_EQ(capture("ls --ignore=drop.o --ignore=drop.a " + data), "keep\n");

	// AND HERE IS THE DIFFERENCE. `-a` and `-A` turn `--hide` off and leave
	// `--ignore` standing, which is coreutils' `ignore_mode == IGNORE_DEFAULT`
	// guard around one list and not the other.
	const std::string hidden_all = capture("ls -a --hide=drop.o " + data);
	EXPECT_NE(hidden_all.find("drop.o\n"), std::string::npos) << hidden_all;
	const std::string hidden_almost = capture("ls -A --hide=drop.o " + data);
	EXPECT_NE(hidden_almost.find("drop.o\n"), std::string::npos) << hidden_almost;
	const std::string ignored_all = capture("ls -a --ignore=drop.o " + data);
	EXPECT_EQ(ignored_all.find("drop.o\n"), std::string::npos) << ignored_all;

	// A PATTERN NEVER TOUCHES AN OPERAND. The person named the file; the option
	// is about what a DIRECTORY hands over.
	EXPECT_EQ(capture("ls --ignore='*' " + data_file("keep")), data_file("keep") + "\n");
}

// --- ls: the layout knobs (#219) ---------------------------------------------

TEST_F(LeshniciUtilitiesTest, LsMinusWBeatsColumnsAndZeroMeansNoLimitAtAll) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// THE FLAG BEATS THE VARIABLE, which is coreutils' order: `width_opt` is
	// consulted first and the environment only when the flag was absent.
	EXPECT_EQ(capture("COLUMNS=80; ls -C -w 8 " + data), "a  c\nb  d\n");
	EXPECT_EQ(capture("COLUMNS=8; ls -C -w 80 " + data), "a  b  c  d\n");

	// ZERO IS NO LIMIT, and what that MEANS is not "very many columns": coreutils
	// sends `-C` and `-x` to the separator printer, which writes one row of
	// space-separated names and never consults a column solver at all.
	EXPECT_EQ(capture("COLUMNS=4; ls -C -w 0 " + data), "a  b  c  d\n");
	EXPECT_EQ(capture("COLUMNS=4; ls -x -w 0 " + data), "a  b  c  d\n");
	// `-m` has the same sentinel and simply never wraps.
	EXPECT_EQ(capture("COLUMNS=4; ls -m -w 0 " + data), "a, b, c, d\n");
	// The LAST name pays no comma, so at four cells `c, d` is one line (9.12).
	EXPECT_EQ(capture("COLUMNS=4; ls -m " + data), "a,\nb,\nc, d\n");

	EXPECT_EQ(run("ls -w abc " + data + " 2>/dev/null"), 2);
	EXPECT_EQ(run("ls -w -1 " + data + " 2>/dev/null"), 2) << "a width is not a signed number";
}

TEST_F(LeshniciUtilitiesTest, LsPadsWithTabsWhereATabIsShorterThanTheSpaces) {
	for (const std::string_view name : {"aaa", "bbbb", "cc", "ddddddd", "ee", "ffff", "g", "hh"})
		write_file(name, "");
	// THE DEFAULT TAB STOP IS 8 and these columns land between the stops, so the
	// listing is all spaces - which is what makes the `-T 4` line below evidence
	// of anything at all. Every string here is GNU coreutils 9.12's own bytes,
	// measured on this fixture (#266: at 40, 9.12 fits all eight on one line).
	EXPECT_EQ(capture("ls -C -w 38 " + data),
	          "aaa   cc       ee    g\n"
	          "bbbb  ddddddd  ffff  hh\n");
	// AT FOUR, TWO OF THE GAPS CROSS A STOP and become a tab. coreutils' `indent`
	// emits a tab exactly where one lands no further than the target and a space
	// otherwise, so a gap becomes a tab THEN spaces - never spaces then a tab.
	EXPECT_EQ(capture("ls -C -w 38 -T 4 " + data),
	          "aaa   cc\t   ee\t g\n"
	          "bbbb  ddddddd  ffff  hh\n");
	// AT TWO nearly every gap crosses one, which is the same algorithm read from
	// the other end.
	EXPECT_EQ(capture("ls -C -w 38 -T 2 " + data),
	          "aaa\t\tcc\t\t\t ee\t\t g\n"
	          "bbbb\tddddddd  ffff  hh\n");
	// `-T 0` IS ALL SPACES, which is a real answer and not a refusal: a person
	// whose terminal has no tab stops asks for it. At this width the eight-column
	// default writes none either, so the two agree - which is the point.
	const std::string spaced = capture("ls -C -w 38 " + data);
	const std::string tabbed = capture("ls -C -w 38 -T 4 " + data);
	EXPECT_EQ(capture("ls -C -w 38 -T 0 " + data), spaced);
	// `$TABSIZE` is the shell's own variable, read where `$COLUMNS` is, and the
	// flag beats it. The two references above are taken FIRST because an
	// assignment in front of a command is the shell's own and outlives it.
	EXPECT_EQ(capture("TABSIZE=4; ls -C -w 38 " + data), tabbed);
	EXPECT_EQ(capture("ls -C -w 38 -T 8 " + data), spaced) << "the flag beats the variable";
	EXPECT_EQ(capture("TABSIZE=nonsense; ls -C -w 38 " + data), spaced) << "junk falls back to 8";
	EXPECT_EQ(run("ls -T abc " + data + " 2>/dev/null"), 2);
}

TEST_F(LeshniciUtilitiesTest, LsMinusZeroTerminatesEveryRecordWithNulAndImpliesMinusOne) {
	write_file("a", "");
	write_file("b", "");
	// EVERY RECORD, which is what makes the output parseable: the names, and the
	// `total` line a `-s` or a `-l` owes, all end in NUL.
	EXPECT_EQ(capture("ls --zero " + data), std::string("a\0b\0", 4));
	EXPECT_EQ(capture("ls --zero -s " + data).compare(0, 8, std::string("total 0\0", 8)), 0);

	// `--zero` IS `-1`'s RULE, VERBATIM: one per line unless the format is
	// already long, and a later format letter takes it back. That ordering is the
	// reason the row writes a companion instead of being resolved at the end.
	EXPECT_EQ(capture("COLUMNS=80; ls --zero -C " + data), std::string("a  b\0", 5));
	EXPECT_EQ(capture("COLUMNS=80; ls -C --zero " + data), std::string("a\0b\0", 4));
	EXPECT_EQ(capture("ls --zero -l " + data).find("total"), 0u);
	EXPECT_EQ(capture("ls -l --zero " + data).find("total"), 0u);

	// THE HEADER KEEPS ITS NEWLINE, because a header is not a record - coreutils
	// writes it with a literal `\n` while every record takes `eolbyte`.
	const std::string sub = data_file("sub");
	ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
	const std::string tree = capture("ls -R --zero " + data);
	EXPECT_NE(tree.find(data + ":\n"), std::string::npos) << "the header is newline-terminated";
}

TEST_F(LeshniciUtilitiesTest, LsMinusZeroTurnsTheQuestionMarksOffAndAMinusQTurnsThemBackOn) {
	write_file("wi\tde", "");
	// coreutils' ZERO_OPTION writes `hide_control_chars_opt = false` outright, so
	// the substitution is off even at a terminal - and it is an ordinary
	// last-one-wins store, so a `-q` after it puts the `?` back and a `-q` before
	// it does not.
	EXPECT_EQ(capture_on_tty("ls --zero " + data), std::string("wi\tde\0", 6));
	EXPECT_EQ(capture_on_tty("ls -q --zero " + data), std::string("wi\tde\0", 6));
	EXPECT_EQ(capture_on_tty("ls --zero -q " + data), std::string("wi?de\0", 6));
}

// --- ls: the human sizes (#220) ----------------------------------------------

namespace {

// The Nth blank-separated field of the first line, one-based. Every case in this
// section wants ONE cell - the SIZE, the blocks, the total - and none of them
// wants the owner, the group or the date, which are not this ticket's and are
// not the same on two machines.
[[nodiscard]] std::string field_of(std::string_view text, std::size_t which) {
	const std::string_view line = text.substr(0, text.find('\n'));
	std::size_t at = 0;
	for (std::size_t seen = 1;; ++seen) {
		while (at < line.size() && line[at] == ' ')
			++at;
		const std::size_t start = at;
		while (at < line.size() && line[at] != ' ')
			++at;
		if (start == at)
			return {};
		if (seen == which)
			return std::string{line.substr(start, at - start)};
	}
}

// The `-l` SIZE column is the fifth, and the `total` line's number is the
// second. Naming them here is what keeps thirty assertions below from each
// carrying a magic index.
inline constexpr std::size_t kSizeColumn = 5;
inline constexpr std::size_t kTotalNumber = 2;

} // namespace

// EVERY EXPECTATION BELOW WAS MEASURED, not derived. The literals came out of the
// GNU coreutils 9.11 on this machine under `LC_ALL=C`, through a differential
// harness that compared the size-bearing columns as `od -c` over the same
// fixtures. That is the only honest way to write them: the examples in gnulib's
// own `human.c` header comment (8500 becomes 8.3) describe ROUND-TO-NEAREST,
// while `ls` passes no rounding mode at all and therefore gets `human_ceiling` -
// the enumerator whose value is zero - so the same file is 8.4K.

TEST_F(LeshniciUtilitiesTest, LsHumanSizesRoundUpAndKeepOneDecimalUnderTen) {
	struct sized {
		std::size_t bytes;
		const char* human;  // -h, powers of 1024
		const char* si;     // --si, powers of 1000
	};
	// THE CASES THAT SEPARATE THIS FROM A DIVISION:
	//   1024  is exact and STILL prints `.0`; `human_suppress_point_zero` is
	//         another bit `ls` never sets.
	//   1025  is 1.0009 kibibytes, and the ceiling makes it 1.1K.
	//   1949  is 1.9033, and the carried tenth reaches 2.0K.
	//   10239 is 9.999, and the carry takes the value OUT of the decimal range,
	//         so the cell is `10K` and not `10.0K` - which is the SECOND
	//         `amt < 10` test in human.c and the one a rewrite forgets.
	//   below the base, nothing is scaled at all: 1023 bytes is `1023` under -h
	//         and `1.1k` under --si, because the two have different bases.
	static constexpr sized kCases[] = {
		{0, "0", "0"},         {1, "1", "1"},         {999, "999", "999"},
		{1000, "1000", "1.0k"}, {1023, "1023", "1.1k"}, {1024, "1.0K", "1.1k"},
		{1025, "1.1K", "1.1k"}, {1536, "1.5K", "1.6k"}, {1949, "2.0K", "2.0k"},
		{8500, "8.4K", "8.5k"}, {9999, "9.8K", "10k"},  {10239, "10K", "11k"},
		{10241, "11K", "11k"},  {102400, "100K", "103k"},
	};
	for (const sized& one : kCases) {
		const std::string name = "n" + std::to_string(one.bytes);
		write_file(name, std::string(one.bytes, 'x'));
		const std::string path = data_file(name);
		EXPECT_EQ(field_of(capture("ls -lh " + path), kSizeColumn), one.human)
			<< one.bytes << " bytes under -h";
		EXPECT_EQ(field_of(capture("ls -l --si " + path), kSizeColumn), one.si)
			<< one.bytes << " bytes under --si";
	}
}

TEST_F(LeshniciUtilitiesTest, LsBlockSizeTakesCoreutilsWholeSizeGrammar) {
	write_file("f", std::string(1025, 'x'));
	const std::string path = data_file("f");
	// DOUBLE-QUOTED IN THE SOURCE, because one of the SIZEs below begins with an
	// apostrophe and the shell running this would otherwise open a quoted string.
	const auto cell = [&](const std::string& size) {
		return field_of(capture("ls -l \"--block-size=" + size + "\" " + path), kSizeColumn);
	};
	// A NUMBER, in base ZERO: decimal, `0x` hexadecimal, and leading-zero OCTAL.
	// `010` is eight bytes and not ten, which is the case that makes reusing the
	// tree's decimal count grammar a wrong answer rather than a refusal.
	EXPECT_EQ(cell("1"), "1025");
	EXPECT_EQ(cell("512"), "3");
	EXPECT_EQ(cell("010"), "129");
	EXPECT_EQ(cell("0x100"), "5");
	EXPECT_EQ(cell("+1"), "1025");
	// A NUMBER WITH A SUFFIX prints a bare quotient; a BARE SUFFIX prints the
	// letter too. That is the whole difference between the two spellings and it
	// is written down nowhere but gnulib's source.
	EXPECT_EQ(cell("1K"), "2");
	EXPECT_EQ(cell("00001K"), "2");
	EXPECT_EQ(cell("1M"), "1");
	EXPECT_EQ(cell("K"), "2K");
	EXPECT_EQ(cell("M"), "1M");
	EXPECT_EQ(cell("E"), "1E");
	// `K` IS 1024, `KB` IS 1000 AND `KiB` IS 1024 - and the letter each of them
	// prints says which: a lower-case `k` is the base-1000 first power.
	EXPECT_EQ(cell("KB"), "2kB");
	EXPECT_EQ(cell("KiB"), "2KiB");
	EXPECT_EQ(cell("MB"), "1MB");
	EXPECT_EQ(cell("MiB"), "1MiB");
	// `D` is coreutils' obsolescent `B`, and it divides by 1000 while still
	// printing the 1024 family's letter. That is its inconsistency, reproduced.
	EXPECT_EQ(cell("KD"), "2K");
	// THE TWO WORDS, by argmatch's unambiguous-prefix rule: `h` and `hum` reach
	// `human-readable` and `s` reaches `si`, because there are only two of them.
	EXPECT_EQ(cell("human-readable"), "1.1K");
	EXPECT_EQ(cell("h"), "1.1K");
	EXPECT_EQ(cell("hum"), "1.1K");
	EXPECT_EQ(cell("si"), "1.1k");
	EXPECT_EQ(cell("s"), "1.1k");
	// The leading `'` asks for the locale's digit grouping. ACCEPTED AND INERT,
	// because the shell never calls `setlocale` - which is also what coreutils
	// does under `LC_ALL=C`.
	EXPECT_EQ(cell("'1000"), "2");
	// WITHOUT AUTOSCALE THE LETTER NAMES THE UNIT, not the value: a bare `K` on a
	// large file writes however many kibibytes it is, and never rolls over to `M`.
	write_file("big", std::string(1024 * 1024 + 1, 'x'));
	EXPECT_EQ(field_of(capture("ls -l --block-size=K " + data_file("big")), kSizeColumn), "1025K");
	EXPECT_EQ(field_of(capture("ls -lh " + data_file("big")), kSizeColumn), "1.1M");
}

TEST_F(LeshniciUtilitiesTest, LsBlockSizeRefusesEverySpellingCoreutilsRefuses) {
	write_file("f", "x");
	// A SIZE OF ZERO, a word that is neither, a suffix `ls` does not admit (`R`
	// and `Q` are in the printer's alphabet and NOT in `humblock`'s set; `b`, `c`
	// and `w` are counts' suffixes and not sizes'; `e p y z` are in the set and
	// have no multiplier), a `D` that is not a SECOND suffix, a value that
	// overflows, and a blank the conversion would have skipped but the
	// bare-suffix test will not.
	for (const std::string bad : {"0", "abc", "B", "iB", "1R", "1Q", "1b", "1c", "1w", "1B",
	                              "1D", "1e", "1p", "1y", "1z", "1KiD", "", " K", "1 ", "-1",
	                              "1.5", "1K1", "999999999999999999999999"}) {
		const std::string command = "ls --block-size='" + bad + "' " + data;
		EXPECT_EQ(run(command), 2) << "--block-size=" << bad << " should be a usage error";
		// AND NOTHING IS LISTED. coreutils diagnoses this inside its option
		// decoding, so no row ever appears above the complaint - which is what lets
		// `ls --block-size=$x dir > names` leave an empty file rather than a
		// listing measured in the wrong unit.
		EXPECT_EQ(capture(command), "") << "--block-size=" << bad;
	}
}

TEST_F(LeshniciUtilitiesTest, LsSizeFlagsAreOneModeGroupAndMinusKIsNotInIt) {
	write_file("f", std::string(1025, 'x'));
	const std::string path = data_file("f");
	const auto cell = [&](const std::string& flags) {
		return field_of(capture("ls -l " + flags + " " + path), kSizeColumn);
	};
	// THE THREE ARE ONE FIELD, so the last one wins for the reason `-C` and `-l`
	// do: each writes the whole size format outright.
	EXPECT_EQ(cell("-h --si"), "1.1k");
	EXPECT_EQ(cell("--si -h"), "1.1K");
	EXPECT_EQ(cell("-h --block-size=1K"), "2");
	EXPECT_EQ(cell("--block-size=1K -h"), "1.1K");
	EXPECT_EQ(cell("--si --block-size=K"), "2K");
	EXPECT_EQ(cell("--block-size=K --si"), "1.1k");
	// `-k` IS NOT IN THE GROUP, and this is the one place in `ls`'s table where
	// the ORDER of two letters does not decide: coreutils asks whether any of the
	// three was given AT ALL before it looks at `-k`, so `-k -h` and `-h -k` are
	// both `-h`. (`-k` never reached the size column in the first place, so this
	// is asserted on the blocks column below as well.)
	EXPECT_EQ(cell("-k -h"), "1.1K");
	EXPECT_EQ(cell("-h -k"), "1.1K");
	// AND `-k` NEVER REACHES THE SIZE COLUMN. coreutils writes it into the blocks
	// pair alone, so `ls -lk` is bytes.
	EXPECT_EQ(cell("-k"), "1025");
}

TEST_F(LeshniciUtilitiesTest, LsHumanSizesReachTheBlocksColumnAndTheTotalLine) {
	// BIG ENOUGH TO OCCUPY BLOCKS, so the two units cannot agree at zero.
	write_file("a", std::string(8 * 1024, 'x'));
	const std::string total = field_of(capture("ls -s " + data), kTotalNumber);
	// The DEFAULT is coreutils' 1024, so `-k` asks for what is already in force.
	EXPECT_EQ(field_of(capture("ls -sk " + data), kTotalNumber), total);
	// A 512-byte block is worth half a kibibyte, so the same directory measured
	// in the smaller unit is exactly twice the number - which is an assertion
	// about the arithmetic and not about this filesystem's allocation policy.
	const std::string half = field_of(capture("ls -s --block-size=512 " + data), kTotalNumber);
	EXPECT_EQ(half, std::to_string(2 * std::stoull(total)));
	// AND IT IS THE BLOCKS UNIT THAT REACHES THE TOTAL, never the size column's:
	// `ls -l` with a block size still totals blocks.
	EXPECT_EQ(field_of(capture("ls -l --block-size=512 " + data), kTotalNumber), half);
	// `-h` on the blocks column, and the total with it. A directory holding one
	// eight-kibibyte file occupies eight of them and a little for itself.
	EXPECT_EQ(field_of(capture("ls -sh " + data), kTotalNumber).back(), 'K');
	EXPECT_EQ(field_of(capture("ls -s --si " + data), kTotalNumber).back(), 'k');
	// The `-s` CELL is the first field of an entry's line, and under `-h` it
	// carries the same letter.
	const std::string listing = capture("ls -sh " + data);
	EXPECT_EQ(field_of(listing.substr(listing.find('\n') + 1), 1), "8.0K") << listing;
}

TEST_F(LeshniciUtilitiesTest, LsReadsTheBlockSizeChainAndBlocksizeStopsAtTheBlocksColumn) {
	write_file("a", std::string(8 * 1024, 'x'));
	const std::string plain = field_of(capture("ls -s " + data), kTotalNumber);
	const std::string mega = field_of(capture("LS_BLOCK_SIZE=1M ls -s " + data), kTotalNumber);
	EXPECT_EQ(mega, "1") << "eight kibibytes is one megabyte, rounded up";
	// FIRST ONE SET, in coreutils' order - and the two that lose are still read,
	// which is what makes the order provable rather than incidental.
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=1M ls -s " + data), kTotalNumber), mega);
	EXPECT_EQ(field_of(capture("BLOCKSIZE=1M ls -s " + data), kTotalNumber), mega);
	EXPECT_EQ(field_of(capture("BLOCKSIZE=1M BLOCK_SIZE=512 ls -s " + data), kTotalNumber),
	          field_of(capture("ls -s --block-size=512 " + data), kTotalNumber));
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=512 LS_BLOCK_SIZE=1M ls -s " + data), kTotalNumber),
	          mega);
	// FIRST ONE SET, NOT FIRST ONE VALID: an `LS_BLOCK_SIZE` nobody can read
	// falls to the DEFAULT and never tries `BLOCK_SIZE`. Silently, which is
	// coreutils ignoring `human_options`' return value and is measured.
	EXPECT_EQ(field_of(capture("LS_BLOCK_SIZE=bogus BLOCK_SIZE=1M ls -s " + data), kTotalNumber),
	          plain);
	// AN OPTION BEATS THE WHOLE CHAIN, and so does `-k`, which is the job that
	// letter has: it is what a script writes to get kibibytes out of a session
	// whose environment says otherwise.
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=1M ls -sk " + data), kTotalNumber), plain);
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=1M ls -s --block-size=512 " + data), kTotalNumber),
	          field_of(capture("ls -s --block-size=512 " + data), kTotalNumber));

	// AND `BLOCKSIZE` DOES NOT REACH THE SIZE COLUMN while the other two do.
	// coreutils copies the resolved pair into its `file_*` pair only when
	// `LS_BLOCK_SIZE` or `BLOCK_SIZE` was set, so one row of `ls -ls` can be
	// measured in two different units at once. That is not a bug here.
	const std::string file = data_file("a");
	EXPECT_EQ(field_of(capture("LS_BLOCK_SIZE=1K ls -l " + file), kSizeColumn), "8");
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=1K ls -l " + file), kSizeColumn), "8");
	EXPECT_EQ(field_of(capture("BLOCKSIZE=1K ls -l " + file), kSizeColumn), "8192");
	EXPECT_EQ(field_of(capture("BLOCKSIZE=human-readable ls -l " + file), kSizeColumn), "8192");
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=human-readable ls -l " + file), kSizeColumn), "8.0K");
}

TEST_F(LeshniciUtilitiesTest, LsPosixlyCorrectMakesTheDefaultBlockFiveTwelve) {
	write_file("a", std::string(8 * 1024, 'x'));
	const std::string plain = field_of(capture("ls -s " + data), kTotalNumber);
	// ON PRESENCE AND NOT ON VALUE - an empty assignment is still set, which is
	// what `getenv` says and what coreutils asks.
	const std::string half = std::to_string(2 * std::stoull(plain));
	EXPECT_EQ(field_of(capture("POSIXLY_CORRECT=1 ls -s " + data), kTotalNumber), half);
	EXPECT_EQ(field_of(capture("POSIXLY_CORRECT= ls -s " + data), kTotalNumber), half);
	// AND `-k` TAKES IT BACK, which is exactly what POSIX says `-k` is for and
	// what the retired 512-block divergence (see ls.cpp) left the letter no job
	// to do.
	EXPECT_EQ(field_of(capture("POSIXLY_CORRECT=1 ls -sk " + data), kTotalNumber), plain);
	// It never reaches the size column either.
	EXPECT_EQ(field_of(capture("POSIXLY_CORRECT=1 ls -l " + data_file("a")), kSizeColumn), "8192");
}

// --- the assignment prefix in a pipeline stage (#227) --------------------------
//
// `BLOCK_SIZE=1M ls -s . | cat` measured in the default unit while the same
// command without the pipe honoured the prefix - found by #220's differential
// harness. run_pipeline_stage went straight from the redirections to the
// dispatch, so the assignments its argv walk had collected reached nothing
// in-process; and an extension builtin reads its variables OFF THE SHELL
// (see ls.cpp on `lookup`), so the environment export that covers an external
// stage never covered for it. The seam's own cases - a core builtin, a
// function, the not-reaching-the-parent control - are ExecutorTest's; these two
// are the finding's shapes, on the extension builtin they were found on.

TEST_F(LeshniciUtilitiesTest, TheBlockSizePrefixReachesAStagedLsExactlyAsABareOne) {
	write_file("a", std::string(8 * 1024, 'x'));
	const std::string mega = field_of(capture("BLOCK_SIZE=1M ls -s " + data), kTotalNumber);
	EXPECT_EQ(mega, "1") << "eight kibibytes is one megabyte, rounded up";
	EXPECT_EQ(field_of(capture("BLOCK_SIZE=1M ls -s " + data + " | cat"), kTotalNumber), mega);
	// AND THE PREFIX DIES WITH THE STAGE: POSIX 2.9.1 scopes it to the one
	// command, and the stage's fork is what keeps the parent shell clean.
	std::string_view value;
	EXPECT_FALSE(state.lookup("BLOCK_SIZE", value));
}

TEST_F(LeshniciUtilitiesTest, TheColumnsPrefixReachesAStagedLsExactlyAsABareOne) {
	for (const std::string_view name : {"a", "b", "c", "d"})
		write_file(name, "");
	// #219's `$COLUMNS` read, through the same seam. `-m` wraps at the line
	// width whether or not fd 1 is a terminal, so the wrap point is the
	// observable and no pty is needed.
	EXPECT_EQ(capture("COLUMNS=8 ls -m " + data), "a, b, c,\nd\n");
	EXPECT_EQ(capture("COLUMNS=8 ls -m " + data + " | cat"), "a, b, c,\nd\n");
}

// --- the collating sequence (#218) --------------------------------------------

namespace {

// The four variables `collate::locale()` resolves from, in POSIX's order.
constexpr const char* kLocaleVariables[] = {"LC_ALL", "LC_COLLATE", "LC_CTYPE", "LANG"};
inline constexpr std::size_t kLocaleVariableCount = 4;

// THE LOCALE A BUILTIN READS IS THE TEST PROCESS'S ENVIRONMENT, and `setenv` here
// is not a shortcut around the harness - it is the same door `lesh` came through.
// A builtin runs in the shell's OWN process, and `shell_state` copies `environ`
// once at startup and never calls `setenv`, so no shell variable this fixture
// could assign would reach `collate::locale()`. Setting it on the process is
// therefore the only mechanism that tests the thing.
//
// ALL FOUR ARE CLEARED, not just the one being set: a developer whose shell
// exports `LC_COLLATE` would otherwise get a different answer here than CI does,
// and a locale test that depends on the tester's locale proves nothing.
//
// The restore in the destructor is what keeps the REST of this binary honest -
// gtest runs every case in one process, and a leaked `LC_ALL` would silently
// re-order every listing asserted after it.
class scoped_locale {
public:
	explicit scoped_locale(const char* lc_all) {
		for (std::size_t i = 0; i < kLocaleVariableCount; ++i) {
			const char* const was = ::getenv(kLocaleVariables[i]);
			_had[i] = was != nullptr;
			if (_had[i])
				_was[i].assign(was);
			::unsetenv(kLocaleVariables[i]);
		}
		::setenv("LC_ALL", lc_all, 1);
	}
	~scoped_locale() {
		for (std::size_t i = 0; i < kLocaleVariableCount; ++i) {
			if (_had[i])
				::setenv(kLocaleVariables[i], _was[i].c_str(), 1);
			else
				::unsetenv(kLocaleVariables[i]);
		}
	}
	scoped_locale(const scoped_locale&) = delete;
	scoped_locale& operator=(const scoped_locale&) = delete;

private:
	std::string _was[kLocaleVariableCount];
	bool _had[kLocaleVariableCount]{};
};

// Whether this machine HAS the locale, asked the way the shipping code asks -
// same mask, same call - so a `GTEST_SKIP` here means the code under test would
// also have fallen back, rather than meaning the probe disagreed with it.
[[nodiscard]] bool locale_exists(const char* name) {
	const ::locale_t probe =
		::newlocale(LC_COLLATE_MASK | LC_CTYPE_MASK, name, static_cast<::locale_t>(nullptr));
	if (probe == nullptr)
		return false;
	::freelocale(probe);
	return true;
}

// `/bin/ls`, the reference. Run through `popen` rather than through the shell so
// that it inherits THIS process's environment - the same one the builtin reads -
// which is what makes the two sides of the differential comparable at all.
[[nodiscard]] std::string reference_ls(const std::string& arguments) {
	const std::string command = "/bin/ls " + arguments;
	FILE* const pipe = ::popen(command.c_str(), "r");
	if (pipe == nullptr)
		return {};
	std::string out;
	char buffer[4096];
	for (;;) {
		const std::size_t got = std::fread(buffer, 1, sizeof buffer, pipe);
		if (got == 0)
			break;
		out.append(buffer, got);
	}
	::pclose(pipe);
	return out;
}

} // namespace

// The fixture the ticket was reported against: two cases, two scripts, an
// accented pair and two names that begin with a digit.
static constexpr const char* kCollationFixture[] = {
	"Banana", "apple", "Cherry", ".dotfile", "zebra", "Ähre", "éclair", "10-x", "2-y",
};

TEST_F(LeshniciUtilitiesTest, LsSortsByTheEnvironmentsCollatingSequenceAndNotByBytes) {
	for (const char* name : kCollationFixture)
		write_file(name, "");

	{
		// `LC_ALL=C` IS THE ORDER EVERY OTHER TEST IN THIS FILE PINS, and it has to
		// keep being it: the C locale's collating sequence IS the byte order, so the
		// locale-aware comparator must reproduce the byte-order one exactly rather
		// than merely resemble it.
		const scoped_locale c{"C"};
		EXPECT_EQ(capture("ls -1 " + data),
		          "10-x\n2-y\nBanana\nCherry\napple\nzebra\nÄhre\néclair\n");
	}

	if (!locale_exists("en_US.UTF-8"))
		GTEST_SKIP() << "en_US.UTF-8 is not installed; the collating sequence this "
		             << "case asserts does not exist to be asserted";
	const scoped_locale utf8{"en_US.UTF-8"};
	// AND THE SAME DIRECTORY COMES BACK IN A DIFFERENT ORDER, which is the whole
	// ticket: case-insensitive, accents folded onto their base letters, and the
	// answer changed WITHOUT the process being restarted - the cache re-resolved
	// because the environment moved under it.
	EXPECT_EQ(capture("ls -1 " + data),
	          "10-x\n2-y\nÄhre\napple\nBanana\nCherry\néclair\nzebra\n");
}

TEST_F(LeshniciUtilitiesTest, LsAgreesWithBinLsUnderEachLocale) {
	for (const char* name : kCollationFixture)
		write_file(name, "");

	// THE DIFFERENTIAL IS THE REAL ASSERTION and the case above is its readable
	// half: an expected string written by hand encodes what the author BELIEVED
	// `en_US.UTF-8` collation does, while `/bin/ls` is what the user compared us
	// against when they filed this. `-a` so that the reference and the builtin
	// disagree about nothing, `-1` so neither reaches for a column layout.
	const std::string arguments = "-a1 " + data;
	{
		const scoped_locale c{"C"};
		EXPECT_EQ(capture("ls " + arguments), reference_ls(arguments))
			<< "byte order was already right and must stay right";
	}

	if (!locale_exists("en_US.UTF-8"))
		GTEST_SKIP() << "en_US.UTF-8 is not installed; there is no second collating "
		             << "sequence on this machine to differ from C";
	const scoped_locale utf8{"en_US.UTF-8"};
	EXPECT_EQ(capture("ls " + arguments), reference_ls(arguments));
}

TEST_F(LeshniciUtilitiesTest, LsMinusFStaysUnsortedWhateverTheLocaleSays) {
	for (const char* name : kCollationFixture)
		write_file(name, "");

	// `-f` IS `-aU`: no sort at all, so `sort_entries` returns before it ever asks
	// for a locale. The proof is that the two locales produce the SAME bytes -
	// directory order is whatever the filesystem handed back, and a comparator
	// that had leaked into this path would have imposed one of two orders on it.
	std::string unsorted;
	{
		const scoped_locale c{"C"};
		unsorted = capture("ls -f " + data);
	}
	for (const char* name : kCollationFixture)
		EXPECT_NE(unsorted.find(std::string{name} + "\n"), std::string::npos)
			<< name << " is missing from: " << unsorted;

	if (!locale_exists("en_US.UTF-8"))
		GTEST_SKIP() << "en_US.UTF-8 is not installed";
	const scoped_locale utf8{"en_US.UTF-8"};
	EXPECT_EQ(capture("ls -f " + data), unsorted);
}

TEST_F(LeshniciUtilitiesTest, LsMinusRReversesTheCollatedOrderAndSoDoesTheTieBreak) {
	if (!locale_exists("en_US.UTF-8"))
		GTEST_SKIP() << "en_US.UTF-8 is not installed; reversing the C locale's "
		             << "order would only re-assert the byte order";
	for (const char* name : kCollationFixture)
		write_file(name, "");
	// ONE TIMESTAMP FOR ALL OF THEM, so that `-t` has nothing but the name to go
	// on. `-t` over files written in the same second already ties on most runs;
	// forcing it is what makes this case assert the tie-break rather than notice
	// it. `.dotfile` is left out of the listing by having no `-a`, so `.` and `..`
	// - whose times this may not touch - never enter the block.
	struct timeval when[2];
	when[0].tv_sec = 1000000000;
	when[0].tv_usec = 0;
	when[1] = when[0];
	for (const char* name : kCollationFixture)
		ASSERT_EQ(::utimes(data_file(name).c_str(), when), 0) << name;

	const scoped_locale utf8{"en_US.UTF-8"};
	const std::string forwards = "10-x\n2-y\nÄhre\napple\nBanana\nCherry\néclair\nzebra\n";
	const std::string backwards = "zebra\néclair\nCherry\nBanana\napple\nÄhre\n2-y\n10-x\n";
	EXPECT_EQ(capture("ls -1 " + data), forwards);
	// `-r` REVERSES THE WHOLE COMPARISON, so the collated order comes back exactly
	// inverted - not merely re-sorted by some other rule that happens to end up
	// close to it.
	EXPECT_EQ(capture("ls -1r " + data), backwards);
	// AND `-t` FALLS THROUGH TO IT. Every time here is equal, so `-t` can only be
	// the name comparison, and `-tr` can only be its reverse: if the tie-break had
	// stayed on bytes these two would read `Banana Cherry apple zebra Ähre éclair`.
	EXPECT_EQ(capture("ls -1t " + data), forwards);
	EXPECT_EQ(capture("ls -1tr " + data), backwards);
	// `-S` ties on size the same way: every fixture file is empty.
	EXPECT_EQ(capture("ls -1S " + data), forwards);
}

// THE ORDER IS `std::sort` OVER `strcoll_l`, EXACTLY - ties included. The name
// tie-break no longer calls `strcoll_l` on Darwin: it decodes every name once and
// calls `wcscoll_l` on the wide forms, which is what `strcoll_l` does inside after
// decoding both strings itself on every call. This case is the proof that the
// shortcut changed nothing. The expected listing is built here the old way: the
// directory's own order (`ls -f`, which is `readdir`'s) handed to `std::sort`
// with `strcoll_l` on the locale `collate::locale()` builds.
//
// THE FIXTURE CARRIES TIES ON PURPOSE. Darwin's collation tables leave whole
// scripts unweighted - under `en_US.UTF-8` every CJK and Cyrillic name compares
// EQUAL to every other - so their order in the listing is whatever `std::sort`
// made of `readdir`'s order, and only a comparator that answers every pair the
// way `strcoll_l` does reproduces it. Punctuation, digits, case pairs, NFD and
// precomposed accents cover the weighted half.
TEST_F(LeshniciUtilitiesTest, LsOrderIsStdSortOverStrcollInEveryInstalledLocale) {
	static constexpr const char* kNames[] = {
		"a-b", "ab-", "-ab", "a b", "a_b", "a.b", "a~b", "AB-x", "x1", "x-1", "x 1",
		"x10", "x2", "Zeta", "zeta-", "_under", "~tilde", "#hash", "(paren)",
		"é1", ("e\xcc\x81" "2"), "ä3", "Å4", "ø5", "ß6", "ss7", "č8", "ﬁ9", "Ω10",
		"日本", "本日", "日", "ж", "Жук", "ア", "ｱ", "😀", "Ａ", ".hidden", "..double",
	};
	for (const char* name : kNames)
		write_file(name, "");

	const char* const locales[] = {"C",           "POSIX",       "C.UTF-8",
	                               "en_US.UTF-8", "sv_SE.UTF-8", "cs_CZ.UTF-8",
	                               "ru_RU.UTF-8", "ja_JP.UTF-8", "en_US.ISO8859-1"};
	int checked = 0;
	for (const char* name : locales) {
		if (!locale_exists(name))
			continue;
		const scoped_locale held{name};
		std::vector<std::string> in_directory_order;
		std::istringstream unsorted{capture("ls -f " + data)};
		for (std::string line; std::getline(unsorted, line);)
			in_directory_order.push_back(line);
		ASSERT_EQ(in_directory_order.size(), std::size(kNames) + 2) << name;  // `.` `..`

		const ::locale_t collation =
			::newlocale(LC_COLLATE_MASK | LC_CTYPE_MASK, name, static_cast<::locale_t>(nullptr));
		ASSERT_NE(collation, nullptr) << name;
		// `-r` swaps the comparator's arguments, so it is the same claim from the
		// other side - and with ties it is NOT the forward list read backwards.
		const auto sorted = [&](bool reverse) {
			std::vector<std::string> names = in_directory_order;
			std::sort(names.begin(), names.end(), [&](const std::string& a, const std::string& b) {
				return (reverse ? ::strcoll_l(b.c_str(), a.c_str(), collation)
				                : ::strcoll_l(a.c_str(), b.c_str(), collation)) < 0;
			});
			std::string listing;
			for (const std::string& one : names)
				listing += one + "\n";
			return listing;
		};
		EXPECT_EQ(capture("ls -1a " + data), sorted(false)) << name;
		EXPECT_EQ(capture("ls -1ar " + data), sorted(true)) << name;
		::freelocale(collation);
		++checked;
	}
	EXPECT_GE(checked, 1) << "the C locale always exists";
}

TEST_F(LeshniciUtilitiesTest, ALocaleTheSystemDoesNotHaveFallsBackToByteOrder) {
	for (const char* name : kCollationFixture)
		write_file(name, "");
	// `newlocale` ANSWERS NULL rather than approximating, and `strcoll_l` with a
	// null locale is undefined - so the fallback is not a nicety. Byte order is
	// what `/bin/ls` gives under `LC_ALL=C`, which makes the degradation a locale
	// a user can name rather than a second sort nobody can predict.
	ASSERT_FALSE(locale_exists("zz_ZZ.no-such-locale"));
	const scoped_locale bogus{"zz_ZZ.no-such-locale"};
	EXPECT_EQ(capture("ls -1 " + data),
	          "10-x\n2-y\nBanana\nCherry\napple\nzebra\nÄhre\néclair\n");
}

// --- ls: the sort words (#221) -----------------------------------------------

// gnulib's own well-sorted example sequence from test-filevercmp.c, verbatim
// but for the three names no filesystem can hold ("", "." and ".." are asserted
// separately below, straight through the function). The `\1` bytes are the
// original's too - a control byte is a legal file name byte and the order has
// to hold for it.
static constexpr const char* kVersionExamples[] = {
	".0", ".9", ".A", ".Z", ".a~", ".a", ".b~", ".b", ".z", ".zz~", ".zz", ".zz.~1~", ".zz.0",
	".\1", ".\1.txt", ".\1x", ".\1x\1", ".\1.0", "0", "9", "A", "Z", "a~", "a", "a.b~", "a.b",
	"a.bc~", "a.bc", "a+", "a.", "a..a", "a.+", "b~", "b", "gcc-c++-10.fc9.tar.gz",
	"gcc-c++-10.fc9.tar.gz.~1~", "gcc-c++-10.fc9.tar.gz.~2~",
	"gcc-c++-10.8.12-0.7rc2.fc9.tar.bz2", "gcc-c++-10.8.12-0.7rc2.fc9.tar.bz2.~1~",
	"glibc-2-0.1.beta1.fc10.rpm", "glibc-common-5-0.2.beta2.fc9.ebuild",
	"glibc-common-5-0.2b.deb", "glibc-common-11b.ebuild", "glibc-common-11-0.6rc2.ebuild",
	"libstdc++-0.5.8.11-0.7rc2.fc10.tar.gz", "libstdc++-4a.fc8.tar.gz",
	"libstdc++-4.10.4.20040204svn.rpm", "libstdc++-devel-3.fc8.ebuild",
	"libstdc++-devel-3a.fc9.tar.gz", "libstdc++-devel-8.fc8.deb",
	"libstdc++-devel-8.6.2-0.4b.fc8", "nss_ldap-1-0.2b.fc9.tar.bz2",
	"nss_ldap-1-0.6rc2.fc8.tar.gz", "nss_ldap-1.0-0.1a.tar.gz", "nss_ldap-10beta1.fc8.tar.gz",
	"nss_ldap-10.11.8.6.20040204cvs.fc10.ebuild", "z", "zz~", "zz", "zz.~1~", "zz.0",
	"zz.0.txt", "\1", "\1.txt", "\1x", "\1x\1", "\1.0", "#\1.b#", "#.b#",
};

TEST(LeshniciUtilitiesFilevercmp, TheDocumentedTotalOrderHoldsPairwise) {
	using lesh::leshnici::coreutils::filevercmp;
	// The priority names first, straight through the function: nothing sorts
	// before the empty string, `.` before everything but it, `..` third.
	EXPECT_EQ(filevercmp("", ""), 0);
	EXPECT_LT(filevercmp("", "."), 0);
	EXPECT_LT(filevercmp(".", ".."), 0);
	EXPECT_LT(filevercmp("..", ".0"), 0);
	EXPECT_GT(filevercmp("a", ".."), 0);
	// The strverscmp-derived spot checks gnulib's test opens with.
	EXPECT_EQ(filevercmp("a", "a"), 0);
	EXPECT_LT(filevercmp("a", "b"), 0);
	EXPECT_GT(filevercmp("b", "a"), 0);
	EXPECT_LT(filevercmp("00", "01"), 0);
	EXPECT_LT(filevercmp("01", "010"), 0);
	EXPECT_LT(filevercmp("9", "10"), 0);
	EXPECT_GT(filevercmp("0a", "0"), 0);

	// Every pair of the example sequence, both ways - the documented order is
	// TOTAL, so the sign must agree with the indices in every direction and the
	// diagonal must be zero.
	constexpr std::size_t count = std::size(kVersionExamples);
	for (std::size_t i = 0; i < count; ++i) {
		for (std::size_t j = 0; j < count; ++j) {
			const int result = filevercmp(kVersionExamples[i], kVersionExamples[j]);
			if (i < j)
				EXPECT_LT(result, 0) << kVersionExamples[i] << " vs " << kVersionExamples[j];
			else if (j < i)
				EXPECT_GT(result, 0) << kVersionExamples[i] << " vs " << kVersionExamples[j];
			else
				EXPECT_EQ(result, 0) << kVersionExamples[i];
		}
	}
}

TEST(LeshniciUtilitiesFilevercmp, TheDocumentedEqualSetsCompareEqual) {
	using lesh::leshnici::coreutils::filevercmp;
	// gnulib's `equals` sets: numerically equal digit runs - leading zeros, and
	// the empty run that reads as zero - compare equal in either direction.
	static constexpr const char* kEqualSets[] = {
		"a", "a0", "a0000", nullptr,
		"a\1c-27.txt", "a\1c-027.txt",
		"a\1c-00000000000000000000000000000000000000000000000000000027.txt", nullptr,
		".a\1c-27.txt", ".a\1c-027.txt",
		".a\1c-00000000000000000000000000000000000000000000000000000027.txt", nullptr,
		"a\1c-", "a\1c-0", "a\1c-00", nullptr,
		".a\1c-", ".a\1c-0", ".a\1c-00", nullptr,
		"a\1c-0.txt", "a\1c-00.txt", nullptr,
		".a\1c-1\1.txt", ".a\1c-001\1.txt", nullptr,
	};
	std::size_t start = 0;
	while (start < std::size(kEqualSets)) {
		std::size_t end = start;
		while (kEqualSets[end] != nullptr)
			++end;
		for (std::size_t i = start; i < end; ++i)
			for (std::size_t j = start; j < end; ++j)
				EXPECT_EQ(filevercmp(kEqualSets[i], kEqualSets[j]), 0)
					<< kEqualSets[i] << " vs " << kEqualSets[j];
		start = end + 1;
	}
}

TEST(LeshniciUtilitiesFilevercmp, EmbeddedNulBytesSortJustBeforeOne) {
	using lesh::leshnici::coreutils::filevercmp;
	// The port takes VIEWS with lengths, which is gnulib's `filenvercmp`: a NUL
	// inside the view is an ordinary byte that sorts just before `\1`. gnulib's
	// test asserts the same property by substitution; a file name can never
	// contain one, but the arena the caller slices views from must not care.
	EXPECT_LT(filevercmp(std::string_view{"a\0c", 3}, std::string_view{"a\1c", 3}), 0);
	EXPECT_EQ(filevercmp(std::string_view{"a\0c-27", 6}, std::string_view{"a\0c-027", 7}), 0);
	EXPECT_GT(filevercmp(std::string_view{"a\0c", 3}, std::string_view{"a~c", 3}), 0);
}

TEST_F(LeshniciUtilitiesTest, LsMinusVSortsVersionsAndTiesFallToBytes) {
	write_file("a10", "");
	write_file("a2", "");
	write_file("a1", "");
	write_file("v1.0", "");
	write_file("v1.0~rc1", "");
	// Digit runs numerically - `a2` before `a10`, where every name sort says the
	// opposite - and `~` before everything, so the release candidate precedes
	// its release.
	EXPECT_EQ(capture("ls -v " + data), "a1\na2\na10\nv1.0~rc1\nv1.0\n");
	EXPECT_EQ(capture("ls --sort=version " + data), "a1\na2\na10\nv1.0~rc1\nv1.0\n");
	// `-r` reverses the whole of it, tie-break included.
	EXPECT_EQ(capture("ls -vr " + data), "v1.0\nv1.0~rc1\na10\na2\na1\n");
	// The tie-break is BYTES and not collation - coreutils' `cmp_version` pairs
	// filevercmp with strcmp, because a version order that moved with the locale
	// would not be a version order. `a` and `a0` are version-EQUAL (a trailing
	// digit run of zero reads as zero), so only the byte order can put `a` first.
	write_file("a0", "");
	write_file("a", "");
	EXPECT_EQ(capture("ls -v " + data_file("a") + " " + data_file("a0")),
	          data_file("a") + "\n" + data_file("a0") + "\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusXSortsByExtensionThenByName) {
	write_file("makefile", "");
	write_file("zz", "");
	write_file("b.c", "");
	write_file("a.c", "");
	write_file("a.tar.gz", "");
	// The extension is `strrchr`'s answer - the LAST dot and everything after
	// it, so `a.tar.gz` is a `.gz` file - and a name without one carries the
	// empty extension, which collates before every non-empty one. Ties fall to
	// the collated name, whole: the extension key alone cannot tell `a.c` from
	// `b.c`. The C locale is pinned so the expected bytes are the byte order's.
	const scoped_locale c{"C"};
	EXPECT_EQ(capture("ls -X " + data), "makefile\nzz\na.c\nb.c\na.tar.gz\n");
	EXPECT_EQ(capture("ls --sort=extension " + data), "makefile\nzz\na.c\nb.c\na.tar.gz\n");
	EXPECT_EQ(capture("ls -Xr " + data), "a.tar.gz\nb.c\na.c\nzz\nmakefile\n");
}

TEST_F(LeshniciUtilitiesTest, LsSortWidthOrdersByDisplayWidthAndTheMarkDoesNotCount) {
	write_file("eeee", "");
	write_file("dd", "");
	write_file("c", "");
	ASSERT_EQ(::mkdir(data_file("bb").c_str(), 0755), 0);
	// A UTF-8 name of THREE bytes and TWO CELLS: the key is the display width
	// (#108's tables), not the byte count, or 日 would land beyond `eeee`.
	write_file("日", "");
	// Narrowest first; the width-2 names tie and fall to the collated name.
	// PINNED TO THE C LOCALE, where collation is byte order - under en_US.UTF-8
	// the same tie collates 日 ahead of `bb`, which the differential harness
	// covers and a hand-written expectation should not depend on.
	const scoped_locale c{"C"};
	EXPECT_EQ(capture("ls --sort=width " + data), "c\nbb\ndd\n日\neeee\n");
	EXPECT_EQ(capture("ls --sort=width -r " + data), "eeee\n日\ndd\nbb\nc\n");
	// `-F` puts a `/` on the directory and the SORT does not count it: ls.c's
	// `cmp_width` reads the cached name width, measured before the frills are
	// added, so `bb/` still ranks as two columns and holds its place.
	EXPECT_EQ(capture("ls --sort=width -F " + data), "c\nbb/\ndd\n日\neeee\n");
}

TEST_F(LeshniciUtilitiesTest, LsSortWordSpellsTheLettersAndPrefixesUnambiguously) {
	write_file("a", "x");
	write_file("bb", "xxx");
	write_file("c", "xx");
	const std::time_t now = std::time(nullptr);
	set_time("a", now - 300);
	set_time("bb", now - 100);
	set_time("c", now - 200);

	// Word for letter, letter for word: coreutils' sort_args against the same
	// fixture the letter cases pin.
	EXPECT_EQ(capture("ls --sort=time " + data), capture("ls -t " + data));
	EXPECT_EQ(capture("ls --sort=size " + data), capture("ls -S " + data));
	EXPECT_EQ(capture("ls --sort=name " + data), "a\nbb\nc\n");
	// Argmatch prefixes: every word is reachable by its shortest unambiguous
	// spelling, and `--sort=n` is refused because `none` and `name` disagree.
	EXPECT_EQ(capture("ls --sort=t " + data), capture("ls -t " + data));
	EXPECT_EQ(capture("ls --sort=si " + data), capture("ls -S " + data));
	EXPECT_EQ(capture("ls --sort=w " + data), capture("ls --sort=width " + data));
	EXPECT_EQ(capture("ls --sort=v " + data), capture("ls -v " + data));
	EXPECT_EQ(capture("ls --sort=e " + data), capture("ls -X " + data));
	EXPECT_EQ(capture("ls --sort=na " + data), "a\nbb\nc\n");
	EXPECT_EQ(run("ls --sort=n " + data + " 2>/dev/null"), 2);
	EXPECT_EQ(run("ls --sort=bogus " + data + " 2>/dev/null"), 2);

	// LAST SORT WINS across the letters and the word - one mode group, and the
	// proof is that every earlier sort in the chain leaves no trace.
	EXPECT_EQ(capture("ls -t -S -v -X --sort=name " + data), "a\nbb\nc\n");
	EXPECT_EQ(capture("ls --sort=name -t " + data), capture("ls -t " + data));
	EXPECT_EQ(capture("ls -v -S " + data), capture("ls -S " + data));
	EXPECT_EQ(capture("ls -S -X " + data), capture("ls -X " + data));
}

TEST_F(LeshniciUtilitiesTest, LsMinusUIsUnsortedAndUnlikeMinusFImpliesNothing) {
	write_file(".hidden", "");
	write_file("plain", "");
	write_file("also", "");
	// `-U` is coreutils' case 'U': `sort_opt = sort_none` and NOTHING else - no
	// `-a`, unlike `-f`, whose row writes visibility as a companion. The order
	// is the directory's own, so the assertions are about the SET.
	const std::string listing = capture("ls -U " + data);
	EXPECT_NE(listing.find("plain\n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("also\n"), std::string::npos) << listing;
	EXPECT_EQ(listing.find(".hidden"), std::string::npos) << listing;
	// `--sort=none` is the word for the same thing, over the same walk.
	EXPECT_EQ(capture("ls --sort=none " + data), listing);
	// And the group is still last-one-wins: a `-U` after `-t` unsorts, a `-t`
	// after `-U` sorts.
	EXPECT_EQ(capture("ls -t -U " + data), listing);
	EXPECT_EQ(capture("ls -U -t " + data), capture("ls -t " + data));
}

TEST_F(LeshniciUtilitiesTest, LsGroupsDirectoriesFirstInsideTheActiveSortAndMinusRKeepsThemOnTop) {
	ASSERT_EQ(::mkdir(data_file("bdir").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(data_file("ydir").c_str(), 0755), 0);
	write_file("afile", "");
	write_file("zfile", "");
	// A symlink is grouped by its TARGET - coreutils' `is_linked_directory`
	// reads the target's mode, which `gobble` stats exactly when grouping is
	// live - so `dlink` sits with the directories and `flink` with the files.
	ASSERT_EQ(::symlink("bdir", data_file("dlink").c_str()), 0);
	ASSERT_EQ(::symlink("afile", data_file("flink").c_str()), 0);

	EXPECT_EQ(capture("ls --group-directories-first " + data),
	          "bdir\ndlink\nydir\nafile\nflink\nzfile\n");
	// THE PARTITION SITS OUTSIDE `-r`: ls.c wraps `dirfirst_check` around the
	// already-reversed comparator, so the directories stay on top and each half
	// reverses in place.
	EXPECT_EQ(capture("ls --group-directories-first -r " + data),
	          "ydir\ndlink\nbdir\nzfile\nflink\nafile\n");
	// And it groups under `-l` too, where the entry itself was lstat'd and only
	// the target stat can say what `dlink` points at.
	const std::string long_form = capture("ls -l --group-directories-first " + data);
	EXPECT_LT(long_form.find("dlink"), long_form.find("afile")) << long_form;
	EXPECT_LT(long_form.find("ydir"), long_form.find("afile")) << long_form;
}

TEST_F(LeshniciUtilitiesTest, LsSortNoneDisablesTheGrouping) {
	ASSERT_EQ(::mkdir(data_file("bdir").c_str(), 0755), 0);
	write_file("afile", "");
	// ls.c's `sort_files` returns before the dirfirst variants are consulted, and
	// coreutils' --help says it out loud: "any use of --sort=none (-U) disables
	// grouping". So the listing under each unsorted spelling is the raw walk,
	// byte for byte, grouped exactly as much as it is ungrouped.
	const std::string raw = capture("ls -U " + data);
	EXPECT_EQ(capture("ls -U --group-directories-first " + data), raw);
	EXPECT_EQ(capture("ls --group-directories-first -U " + data), raw);
	EXPECT_EQ(capture("ls --group-directories-first --sort=none " + data), raw);
	const std::string raw_all = capture("ls -f " + data);
	EXPECT_EQ(capture("ls -f --group-directories-first " + data), raw_all);
	// A sort given AFTER the none puts the grouping back - the group is
	// last-one-wins and the partition follows whichever sort survived.
	EXPECT_EQ(capture("ls -U --sort=name --group-directories-first " + data),
	          "bdir\nafile\n");
}

TEST_F(LeshniciUtilitiesTest, LsSortsByTheNamedTimeExactlyWhenNoSortAndNoLongFormatWasAsked) {
	write_file("p", "");
	write_file("q", "");
	write_file("r", "");
	// Distinct ACCESS times over one shared modification time, so `-u` and `-t`
	// cannot be mistaken for one another: by atime the order is p r q, by name
	// p q r, and by mtime nothing at all - every tie falls to the name.
	const std::time_t base_when = 1000000000;
	const auto set_atime = [&](const char* name, std::time_t atime) {
		struct timeval when[2];
		when[0].tv_sec = atime;
		when[0].tv_usec = 0;
		when[1].tv_sec = base_when;
		when[1].tv_usec = 0;
		ASSERT_EQ(::utimes(data_file(name).c_str(), when), 0) << name;
	};
	set_atime("p", base_when + 300);
	set_atime("q", base_when + 100);
	set_atime("r", base_when + 200);

	// THE EXPLICIT-TIME RULE, ls.c's: "if a time type is explicitly specified
	// (with -c, -u, or --time=) and we're not showing a time (-l not specified),
	// then sort by that time" - #219's open reading, decided here. A bare `ls -u`
	// SORTS by atime; `ls -lu` shows atime in NAME order.
	EXPECT_EQ(capture("ls -u " + data), "p\nr\nq\n");
	EXPECT_EQ(capture("ls --time=atime " + data), "p\nr\nq\n");
	EXPECT_EQ(capture("ls --time=use " + data), "p\nr\nq\n");
	EXPECT_EQ(capture("ls -1u " + data), "p\nr\nq\n");
	// The long format suppresses it - every long spelling, not just `-l`.
	const std::string by_l = capture("ls -lu " + data);
	EXPECT_LT(by_l.find(" p\n"), by_l.find(" q\n")) << by_l;
	EXPECT_LT(by_l.find(" q\n"), by_l.find(" r\n")) << by_l;
	const std::string by_g = capture("ls -gu " + data);
	EXPECT_LT(by_g.find(" p\n"), by_g.find(" q\n")) << by_g;
	// And any sort asked for BY NAME wins over it, in either order on the line:
	// `sort_opt` beats `explicit_time` however the two were interleaved.
	EXPECT_EQ(capture("ls -u --sort=name " + data), "p\nq\nr\n");
	EXPECT_EQ(capture("ls --sort=name -u " + data), "p\nq\nr\n");
	EXPECT_EQ(capture("ls -u -t " + data), "p\nr\nq\n") << "-t sorts by the -u clock";
	EXPECT_EQ(capture("ls -u -U " + data), capture("ls -U " + data));
}

TEST_F(LeshniciUtilitiesTest, LsTimeSortResolvesEqualSecondsByNanoseconds) {
	// Three files written in quick succession land in one SECOND almost every
	// run, and coreutils sorts by the whole timespec (`cmp_ctime` goes through
	// `timespec_cmp`) - so `ls -c` must answer creation order reversed, not the
	// collated-name order a second-resolution comparison degrades into. This is
	// also the `-c` half of the explicit-time rule, on the one clock `utimes`
	// cannot set.
	write_file("zc_first", "");
	write_file("mc_second", "");
	write_file("ac_third", "");
	EXPECT_EQ(capture("ls -c " + data), "ac_third\nmc_second\nzc_first\n");
	EXPECT_EQ(capture("ls -c -r " + data), "zc_first\nmc_second\nac_third\n");
	// And `-t` sees sub-second modification times the same way: `utimes` carries
	// microseconds, so equal seconds with distinct fractions must still order.
	struct timeval when[2];
	when[0].tv_sec = 1000000000;
	when[0].tv_usec = 0;
	when[1] = when[0];
	when[1].tv_usec = 300;
	ASSERT_EQ(::utimes(data_file("zc_first").c_str(), when), 0);
	when[1].tv_usec = 100;
	ASSERT_EQ(::utimes(data_file("mc_second").c_str(), when), 0);
	when[1].tv_usec = 200;
	ASSERT_EQ(::utimes(data_file("ac_third").c_str(), when), 0);
	EXPECT_EQ(capture("ls -t " + data), "zc_first\nac_third\nmc_second\n");
}

TEST_F(LeshniciUtilitiesTest, CatConcatenatesTwoFiles) {
	write_file("one", "first\n");
	write_file("two", "second\n");
	EXPECT_EQ(capture("cat " + data_file("one") + " " + data_file("two")),
	          "first\nsecond\n");
}

TEST_F(LeshniciUtilitiesTest, CatReadsStandardInputForNoOperandAndForAHyphen) {
	EXPECT_EQ(capture("echo piped | cat"), "piped\n");
	EXPECT_EQ(capture("echo piped | cat -"), "piped\n");
}

TEST_F(LeshniciUtilitiesTest, CatKeepsGoingPastAFileItCannotOpen) {
	write_file("real", "kept\n");
	EXPECT_EQ(capture("cat " + data_file("gone") + " " + data_file("real") +
	                  " 2>/dev/null"),
	          "kept\n");
	EXPECT_EQ(run("cat " + data_file("gone") + " 2>/dev/null"), 1);
}

TEST_F(LeshniciUtilitiesTest, CatCarriesBytesThatAreNotText) {
	// No line is ever materialised, so a NUL and a very long line are not special.
	// A `std::getline` implementation would truncate at the first of these.
	std::string payload;
	payload.push_back('a');
	payload.push_back('\0');
	payload.push_back('b');
	payload.append(200 * 1024, 'x');  // three times the 64 KiB buffer
	payload.push_back('\n');
	write_file("binary", payload);
	EXPECT_EQ(capture("cat " + data_file("binary")), payload);
}

// --- cat's formatting letters (#182) -----------------------------------------
//
// TEN LETTERS AND ONE LOOP. Every case below asserts BYTES rather than a shape,
// because the whole of what these options are is which bytes come out: a `$` one
// column early, a five-space field instead of six, or an `M-` that swallowed the
// tab it should have left alone are all silent until something downstream cuts on
// a column. The expectations were read off coreutils' `cat.c` and are what GNU
// `cat` writes for the same input.

TEST_F(LeshniciUtilitiesTest, CatMinusNNumbersEveryLineInASixWideField) {
	write_file("three", "a\n\nb\n");
	EXPECT_EQ(capture("cat -n " + data_file("three")),
	          "     1\ta\n     2\t\n     3\tb\n")
		<< "an empty line is a line and -n numbers it";
	// The last line without a newline is still numbered - it is a line to every
	// cat that exists - and gets no newline invented for it.
	write_file("unterminated", "a\nb");
	EXPECT_EQ(capture("cat -n " + data_file("unterminated")), "     1\ta\n     2\tb");
}

TEST_F(LeshniciUtilitiesTest, CatMinusBNumbersOnlyTheNonEmptyLinesAndOverridesMinusN) {
	write_file("three", "a\n\nb\n");
	const std::string expected = "     1\ta\n\n     2\tb\n";
	EXPECT_EQ(capture("cat -b " + data_file("three")), expected);
	// coreutils lets -b win whichever order the two arrive in, and the counter
	// never advances over the line it did not number.
	EXPECT_EQ(capture("cat -nb " + data_file("three")), expected);
	EXPECT_EQ(capture("cat -bn " + data_file("three")), expected);
}

TEST_F(LeshniciUtilitiesTest, CatMinusEMarksEveryLineEndButInventsNoNewline) {
	write_file("three", "a\n\nb\n");
	EXPECT_EQ(capture("cat -E " + data_file("three")), "a$\n$\nb$\n");
	write_file("unterminated", "a\nb");
	EXPECT_EQ(capture("cat -E " + data_file("unterminated")), "a$\nb")
		<< "the $ belongs to a newline, and there is no last newline here";
}

TEST_F(LeshniciUtilitiesTest, CatMinusTWritesTabsAsCaretI) {
	write_file("tabbed", "a\tb\n");
	EXPECT_EQ(capture("cat -T " + data_file("tabbed")), "a^Ib\n");
	EXPECT_EQ(capture("cat " + data_file("tabbed")), "a\tb\n");
	// -v ALONE LEAVES THE TAB ALONE. Two letters and only one of them is about
	// tabs, which is the pair most often got wrong by a reimplementation.
	EXPECT_EQ(capture("cat -v " + data_file("tabbed")), "a\tb\n");
}

TEST_F(LeshniciUtilitiesTest, CatMinusVWritesTheNonPrintingBytesIncludingTheHighHalf) {
	std::string payload;
	payload.push_back('\x01');  // a control: ^A
	payload.push_back('\x7f');  // DEL: ^?
	payload.push_back('\x80');  // the low end of the high half: M-^@
	payload.push_back('\xe9');  // a printable one, meta: M-i
	payload.push_back('\xff');  // the top: M-^?
	payload.push_back('\n');
	write_file("odd", payload);
	EXPECT_EQ(capture("cat -v " + data_file("odd")), "^A^?M-^@M-iM-^?\n");
	// Without the letter the bytes are carried whole, which is what the fast path
	// has always done and what a pipe of a tarball depends on.
	EXPECT_EQ(capture("cat " + data_file("odd")), payload);
}

TEST_F(LeshniciUtilitiesTest, CatTheThreeAliasesAreExactlyTheirExpansions) {
	std::string payload = "a\tb";
	payload.push_back('\xe9');
	payload.push_back('\n');
	write_file("mixed", payload);
	const std::string via_A = capture("cat -A " + data_file("mixed"));
	EXPECT_EQ(via_A, "a^IbM-i$\n");
	EXPECT_EQ(capture("cat -vET " + data_file("mixed")), via_A);
	const std::string via_e = capture("cat -e " + data_file("mixed"));
	EXPECT_EQ(via_e, "a\tbM-i$\n");
	EXPECT_EQ(capture("cat -vE " + data_file("mixed")), via_e);
	const std::string via_t = capture("cat -t " + data_file("mixed"));
	EXPECT_EQ(via_t, "a^IbM-i\n");
	EXPECT_EQ(capture("cat -vT " + data_file("mixed")), via_t);
}

TEST_F(LeshniciUtilitiesTest, CatMinusSKeepsOneOfEachRunOfEmptyLines) {
	write_file("gappy", "\n\n\na\n\n\n\n\nb\n");
	EXPECT_EQ(capture("cat -s " + data_file("gappy")), "\na\n\nb\n")
		<< "a leading run squeezes like any other";
	// A SQUEEZED LINE IS GONE WHOLE: it takes its number and its $ with it, so
	// the counter never advances over one.
	EXPECT_EQ(capture("cat -ns " + data_file("gappy")),
	          "     1\t\n     2\ta\n     3\t\n     4\tb\n");
	EXPECT_EQ(capture("cat -sE " + data_file("gappy")), "$\na$\n$\nb$\n");
}

TEST_F(LeshniciUtilitiesTest, CatMinusSSqueezesARunThatStraddlesTheReadBuffer) {
	// THE 64 KiB BOUNDARY IS THE ONE PLACE THE SQUEEZE STATE CAN BE LOST. The run
	// of empty lines below begins five bytes before the first read ends and
	// finishes fifteen bytes into the second, so an implementation that resets its
	// counter per block writes two empty lines here and one everywhere else.
	constexpr std::size_t block = 64 * 1024;
	std::string content(block - 6, 'x');
	content.push_back('\n');           // the block ends five bytes into the run
	content.append(20, '\n');
	content.append("end\n");
	ASSERT_GT(content.size(), block);
	write_file("straddle", content);

	std::string expected(block - 6, 'x');
	expected.append("\n\nend\n");
	EXPECT_EQ(capture("cat -s " + data_file("straddle")), expected);
}

TEST_F(LeshniciUtilitiesTest, CatMinusUIsAcceptedAndChangesNothing) {
	write_file("one", "first\n");
	// POSIX's only letter, and the one with no observable effect: the output is
	// stdio's either way, because the executor's flush around a builtin is what
	// keeps it in order with echo's.
	EXPECT_EQ(capture("cat -u " + data_file("one")), "first\n");
	EXPECT_EQ(capture("cat -un " + data_file("one")), "     1\tfirst\n");
}

TEST_F(LeshniciUtilitiesTest, CatFormatsAcrossOperandsAsOneStream) {
	write_file("one", "a\n\n");
	write_file("two", "\nb\n");
	// The counter runs straight through, exactly as `cat -n a b` does everywhere.
	EXPECT_EQ(capture("cat -n " + data_file("one") + " " + data_file("two")),
	          "     1\ta\n     2\t\n     3\t\n     4\tb\n");
	// And so does the squeeze: the empty line ending `one` and the one starting
	// `two` are a run of two, because cat concatenates streams.
	EXPECT_EQ(capture("cat -s " + data_file("one") + " " + data_file("two")), "a\n\nb\n");
	// A line one operand left unterminated is finished by the next one's bytes.
	write_file("half", "a");
	EXPECT_EQ(capture("cat -E " + data_file("half") + " " + data_file("two")), "a$\nb$\n");
}

TEST_F(LeshniciUtilitiesTest, CatStillRefusesALetterItDoesNotHave) {
	// Ten letters is not every letter, and the honest answer to the eleventh is
	// still a usage error rather than a file called `-Z`.
	EXPECT_EQ(run("cat -Z 2>/dev/null"), 2);
	EXPECT_EQ(capture("cat -Z 2>/dev/null; echo reached"), "reached\n");
	write_file("dash", "kept\n");
	EXPECT_EQ(capture("cat -- " + data_file("dash")), "kept\n")
		<< "-- still ends the options";
}

TEST_F(LeshniciUtilitiesTest, HeadTakesTenLinesByDefaultAndCountWithMinusN) {
	std::string twelve;
	for (int i = 1; i <= 12; ++i)
		twelve += std::to_string(i) + "\n";
	write_file("twelve", twelve);
	EXPECT_EQ(capture("head " + data_file("twelve")),
	          "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n");
	EXPECT_EQ(capture("head -n 2 " + data_file("twelve")), "1\n2\n");
	EXPECT_EQ(capture("head -n2 " + data_file("twelve")), "1\n2\n")
		<< "POSIX guideline 7: attached and separate are both the argument";
	EXPECT_EQ(capture("head -n 0 " + data_file("twelve")), "");
	EXPECT_EQ(capture("head -n 99 " + data_file("twelve")), twelve);
}

TEST_F(LeshniciUtilitiesTest, HeadReadsAPipeAndAFileTheSameWay) {
	EXPECT_EQ(capture("echo one | head -n 1"), "one\n");
	// A last line with no newline is still a line.
	write_file("unterminated", "a\nb");
	EXPECT_EQ(capture("head -n 5 " + data_file("unterminated")), "a\nb");
}

TEST_F(LeshniciUtilitiesTest, HeadHeadsEachFileOnlyWhenMoreThanOneWasAsked) {
	write_file("one", "1\n");
	write_file("two", "2\n");
	EXPECT_EQ(capture("head -n 1 " + data_file("one")), "1\n");
	const std::string both = capture("head -n 1 " + data_file("one") + " " +
	                                 data_file("two"));
	EXPECT_EQ(both, "==> " + data_file("one") + " <==\n1\n" +
	                "\n==> " + data_file("two") + " <==\n2\n");
}

TEST_F(LeshniciUtilitiesTest, HeadRefusesACountItCannotRead) {
	// TWO STATUSES, AND THEY ARE NOT THE SAME ONE (#178) - see the tail case for
	// why. A number is 1 and an option is 2.
	EXPECT_EQ(run("head -n abc 2>/dev/null"), 1);
	EXPECT_EQ(run("head -c 99999999999999999999 2>/dev/null"), 1);
	EXPECT_EQ(run("head -n 1Q 2>/dev/null"), 1)
		<< "a suffix that overflows is a number this machine cannot hold";
	EXPECT_EQ(run("head -Z 2>/dev/null"), 2);
	EXPECT_EQ(run("head -n 2>/dev/null"), 2);
	EXPECT_EQ(run("head -c 2>/dev/null"), 2);
}

TEST_F(LeshniciUtilitiesTest, HeadElidesTheLastLinesWithAMinusCount) {
	// `head -n -N` is EVERY line but the last N, which is a second algorithm at the
	// other end of the file - the offset `tail -n N` starts from is the offset this
	// stops at. The file and the pipe answers are asserted together because they
	// take entirely different code: a backward scan against a released ring, and a
	// disagreement between them is the bug this pairing exists to catch.
	std::string five;
	for (int i = 1; i <= 5; ++i)
		five += std::to_string(i) + "\n";
	write_file("five", five);
	const std::string path = data_file("five");
	for (const auto& c : {std::pair{2, "1\n2\n3\n"}, std::pair{1, "1\n2\n3\n4\n"},
	                      std::pair{4, "1\n"}, std::pair{5, ""}, std::pair{99, ""}}) {
		const std::string n = std::to_string(c.first);
		EXPECT_EQ(capture("head -n -" + n + " " + path), c.second) << "file, -n -" << n;
		EXPECT_EQ(capture("cat " + path + " | head -n -" + n), c.second) << "pipe, -n -" << n;
	}
	// `-0` elides nothing, so it is the whole file rather than the `head -n 0`
	// that a count with no sign would be.
	EXPECT_EQ(capture("head -n -0 " + path), five);
	EXPECT_EQ(capture("cat " + path + " | head -n -0"), five);
}

TEST_F(LeshniciUtilitiesTest, HeadElidingKeepsALastLineWithNoNewline) {
	// A last line with no newline is still a line, and it is the NEWEST one - so it
	// enters the ring like any other and displaces whatever was oldest. The
	// backward scan says the same thing by starting its search AT the end rather
	// than one byte before it when the last byte is not a delimiter.
	write_file("unterminated", "a\nb\nc");
	const std::string path = data_file("unterminated");
	EXPECT_EQ(capture("head -n -1 " + path), "a\nb\n");
	EXPECT_EQ(capture("cat " + path + " | head -n -1"), "a\nb\n");
	EXPECT_EQ(capture("head -n -2 " + path), "a\n");
	EXPECT_EQ(capture("cat " + path + " | head -n -2"), "a\n");
}

TEST_F(LeshniciUtilitiesTest, HeadElidingCrossesTheReadBlockBoundary) {
	// The ring and the backward scan both step in 64 KiB blocks, and a count whose
	// answer straddles one is where an off-by-one lives. 40,000 short lines is a
	// few hundred KiB, so both walk several blocks.
	std::string big;
	const int lines = 40000;
	for (int i = 0; i < lines; ++i)
		big += std::to_string(i) + "\n";
	write_file("big", big);
	const std::string path = data_file("big");
	const std::string expected = big.substr(0, big.size() - std::string("39998\n39999\n").size());
	EXPECT_EQ(capture("head -n -2 " + path), expected);
	EXPECT_EQ(capture("cat " + path + " | head -n -2"), expected);
}

TEST_F(LeshniciUtilitiesTest, HeadElidesTheLastBytesWithAMinusCount) {
	// The byte side of the same question, and its seekable path is one subtraction
	// rather than a scan: there is nothing to count.
	write_file("five", "1\n2\n3\n4\n5\n");
	const std::string path = data_file("five");
	EXPECT_EQ(capture("head -c -3 " + path), "1\n2\n3\n4");
	EXPECT_EQ(capture("cat " + path + " | head -c -3"), "1\n2\n3\n4");
	EXPECT_EQ(capture("head -c -10 " + path), "");
	EXPECT_EQ(capture("cat " + path + " | head -c -10"), "");
	EXPECT_EQ(capture("head -c -99 " + path), "")
		<< "eliding more bytes than there are is nothing, not an error";
	EXPECT_EQ(capture("cat " + path + " | head -c -99"), "");
	EXPECT_EQ(capture("head -c -0 " + path), "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("cat " + path + " | head -c -0"), "1\n2\n3\n4\n5\n");
}

TEST_F(LeshniciUtilitiesTest, HeadsByteElidingRingWrapsWhenTheCountExceedsOneRead) {
	// The wrap arithmetic in `elide_bytes_pipe`, which only runs when a block is
	// SHORTER than the ring - so the ring has to be bigger than one 64 KiB read for
	// the wrapping branch to be reached at all.
	std::string big;
	for (int i = 0; i < 200000; ++i)
		big += static_cast<char>('0' + i % 10);
	write_file("big", big);
	const std::string path = data_file("big");
	ASSERT_GT(big.size(), 65537u);
	// 3 is the ordinary case, 65,537 is the one whose ring outlives a single read
	// and therefore wraps, and 250,000 is past the whole file.
	EXPECT_EQ(capture("cat " + path + " | head -c -3"), big.substr(0, big.size() - 3));
	EXPECT_EQ(capture("cat " + path + " | head -c -65537"), big.substr(0, big.size() - 65537));
	EXPECT_EQ(capture("cat " + path + " | head -c -250000"), "");
}

TEST_F(LeshniciUtilitiesTest, HeadRingIsReusedAcrossOperands) {
	// The eliding ring is built once for the whole run and rewound between
	// operands, which is only observable as the ANSWER being per-operand: a ring
	// carried over would splice one file's tail onto the next file's head.
	write_file("a", "a1\na2\na3\n");
	write_file("b", "b1\nb2\nb3\n");
	const std::string both = capture("cat " + data_file("a") + " | head -n -1 -q; cat " +
	                                 data_file("b") + " | head -n -1 -q");
	EXPECT_EQ(both, "a1\na2\nb1\nb2\n");
	EXPECT_EQ(capture("head -q -n -1 " + data_file("a") + " " + data_file("b")),
	          "a1\na2\nb1\nb2\n");
}

TEST_F(LeshniciUtilitiesTest, HeadTakesBytesWithMinusC) {
	// Bytes, not lines: the count stops mid-line and takes the newline with it when
	// it happens to land on one. A NUL and a line longer than the buffer are not
	// special, because nothing here builds a line.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("head -c 3 " + data_file("five")), "1\n2");
	EXPECT_EQ(capture("head -c 0 " + data_file("five")), "");
	EXPECT_EQ(capture("head -c 99 " + data_file("five")), "1\n2\n3\n4\n5\n")
		<< "a count past the end is the whole file, not an error";
	EXPECT_EQ(capture("cat " + data_file("five") + " | head -c 3"), "1\n2")
		<< "a pipe and a file take the same path: there is nothing to seek";
	EXPECT_EQ(capture("head -c +3 " + data_file("five")), "1\n2")
		<< "the + sigil names a position from the START, and head already starts "
		<< "there, so +3 and 3 are one request";
}

TEST_F(LeshniciUtilitiesTest, HeadMinusCLeavesTheRestOfASharedDescriptorAlone) {
	// The reason `head_bytes` asks `read` for `remaining` rather than for the whole
	// 64 KiB buffer. `{ head -c 3; cat; }` is a shell idiom, and a builtin that
	// over-read would swallow the other seven bytes into a buffer `cat` cannot see -
	// which is the same answer this assertion gets from /bin/sh.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("{ head -c 3; cat; } < " + data_file("five")), "1\n2\n3\n4\n5\n");
}

TEST_F(LeshniciUtilitiesTest, HeadMinusNLeavesASeekableDescriptorJustPastTheLastLine) {
	// The line count cannot ask `read` for only what it wants - it does not know
	// where line N ends until it has read past it - so on a descriptor that can
	// seek it gives the over-read back. POSIX asks this of every utility that stops
	// before end of file, and BSD's and GNU's `head` both do it.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("{ head -n 2; cat; } < " + data_file("five")), "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("{ head -n 2 >/dev/null; head -n 1; } < " + data_file("five")), "3\n");
	write_file("nul", std::string{"a\0b\0c\0", 6});
	EXPECT_EQ(capture("{ head -z -n 1 >/dev/null; cat; } < " + data_file("nul")),
	          std::string("b\0c\0", 4));
}

TEST_F(LeshniciUtilitiesTest, TheLastOfMinusCAndMinusNSaysWhichUnitTheCountIsIn) {
	// One field, two letters, and the second store wins - `cd`'s -L/-P property
	// carried up to a count. GNU's head answers these two the same way; BSD's
	// refuses the combination, which would need an error kind meaning neither
	// "unknown option" nor "invalid argument".
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("head -c 5 -n 2 " + data_file("five")), "1\n2\n");
	EXPECT_EQ(capture("head -n 2 -c 5 " + data_file("five")), "1\n2\n3");
	EXPECT_EQ(capture("tail -c 5 -n 2 " + data_file("five")), "4\n5\n");
	EXPECT_EQ(capture("tail -n 2 -c 5 " + data_file("five")), "\n4\n5\n")
		<< "five BYTES of a ten-byte file starts inside the newline that ends line "
		<< "three, which is exactly how a byte count differs from a line count";
}

TEST_F(LeshniciUtilitiesTest, HeadAndTailTakeTheMultiplierSuffixes) {
	// `-c 1k` is a kibibyte and `-c 1kB` is a thousand bytes, which is the one
	// place coreutils' suffix grammar is genuinely surprising and therefore the one
	// worth asserting end to end rather than only at the parse.
	std::string big(4096, 'x');
	write_file("big", big);
	const std::string path = data_file("big");
	EXPECT_EQ(capture("head -c 1k " + path).size(), 1024u);
	EXPECT_EQ(capture("head -c 1kB " + path).size(), 1000u);
	EXPECT_EQ(capture("head -c 1KiB " + path).size(), 1024u);
	EXPECT_EQ(capture("head -c 2b " + path).size(), 1024u) << "b is a 512-byte block";
	EXPECT_EQ(capture("tail -c 1k " + path).size(), 1024u);
	EXPECT_EQ(capture("tail -c 1kB " + path).size(), 1000u);
}

TEST_F(LeshniciUtilitiesTest, HeadAndTailTakeTheHeaderOverrides) {
	// `-q` and `-v` are one field with three states, so the last of them wins for
	// the same reason `-L` and `-P` do. The default is POSIX's own rule - a header
	// exactly when there is more than one operand - and neither letter changes it
	// for the OTHER operand count.
	write_file("one", "1\n");
	write_file("two", "2\n");
	const std::string a = data_file("one");
	const std::string b = data_file("two");
	EXPECT_EQ(capture("head -q " + a + " " + b), "1\n2\n") << "-q takes the headers away";
	EXPECT_EQ(capture("head --quiet " + a + " " + b), "1\n2\n");
	EXPECT_EQ(capture("head --silent " + a + " " + b), "1\n2\n") << "--silent is --quiet";
	EXPECT_EQ(capture("head -v " + a), "==> " + a + " <==\n1\n") << "-v adds one to a lone file";
	EXPECT_EQ(capture("head --verbose " + a), "==> " + a + " <==\n1\n");
	EXPECT_EQ(capture("head -v -q " + a), "1\n") << "last one wins";
	EXPECT_EQ(capture("head -q -v " + a), "==> " + a + " <==\n1\n");
	EXPECT_EQ(capture("tail -q -n 1 " + a + " " + b), "1\n2\n");
	EXPECT_EQ(capture("tail -v -n 1 " + a), "==> " + a + " <==\n1\n");
	// Standard input is named rather than spelled `-`, which is coreutils' wording
	// and is only ever visible because `-v` asked for it.
	EXPECT_EQ(capture("echo x | head -v"), "==> standard input <==\nx\n");
	EXPECT_EQ(capture("echo x | tail -v -"), "==> standard input <==\nx\n");
}

TEST_F(LeshniciUtilitiesTest, HeadAndTailTakeNulAsTheLineDelimiterWithMinusZ) {
	// `-z` is not a mode: it is the byte the `memchr` walks look for, so every line
	// path takes it as a parameter. Which is why the seekable backward scan, the
	// pipe ring and the forward `+N` skip are all asserted here - they are three
	// different loops that must agree about what a line ends with.
	write_file("nul", std::string("a\0b\0c\0", 6));
	const std::string path = data_file("nul");
	EXPECT_EQ(capture("head -z -n 2 " + path), std::string("a\0b\0", 4));
	EXPECT_EQ(capture("head --zero-terminated -n 1 " + path), std::string("a\0", 2));
	EXPECT_EQ(capture("tail -z -n 2 " + path), std::string("b\0c\0", 4));
	EXPECT_EQ(capture("cat " + path + " | tail -z -n 2"), std::string("b\0c\0", 4));
	EXPECT_EQ(capture("tail -z -n +2 " + path), std::string("b\0c\0", 4));
	EXPECT_EQ(capture("head -z -n -1 " + path), std::string("a\0b\0", 4));
	EXPECT_EQ(capture("cat " + path + " | head -z -n -1"), std::string("a\0b\0", 4));
	// Without -z the same bytes are one line, which is what says the delimiter
	// really did change rather than the file being unusual.
	EXPECT_EQ(capture("head -n 1 " + path), std::string("a\0b\0c\0", 6));
}

TEST_F(LeshniciUtilitiesTest, HeadAndTailTakeTheObsoleteLeadingNumericForms) {
	// `tail -5`, `tail +5`, `head -5c` - the spellings fingers learned before POSIX
	// wrote `-n`, and the reason a spec may declare a hook consulted before the
	// grammar. `+` is tail's alone: `head +5` is a file named `+5`.
	std::string five;
	for (int i = 1; i <= 5; ++i)
		five += std::to_string(i) + "\n";
	write_file("five", five);
	const std::string path = data_file("five");
	EXPECT_EQ(capture("head -2 " + path), "1\n2\n");
	EXPECT_EQ(capture("head -2l " + path), "1\n2\n");
	EXPECT_EQ(capture("head -3c " + path), "1\n2");
	EXPECT_EQ(capture("tail -2 " + path), "4\n5\n");
	EXPECT_EQ(capture("tail -2l " + path), "4\n5\n");
	EXPECT_EQ(capture("tail -3c " + path), "\n5\n");
	EXPECT_EQ(capture("tail +2 " + path), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail +2l " + path), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail +3c " + path), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("cat " + path + " | tail -2"), "4\n5\n");
	// A `b` is a 512-byte block, so `-1b` is the whole of this file.
	EXPECT_EQ(capture("tail -1b " + path), five);
	// `head +5` is a file, and there is no such file.
	EXPECT_EQ(run("head +5 2>/dev/null"), 1);
	// The gate: at most one operand may follow, and it may not be an option word.
	write_file("one", "1\n");
	EXPECT_EQ(run("tail -2 " + path + " " + data_file("one") + " 2>/dev/null"), 2)
		<< "coreutils reads this as an illegal option rather than a two-file tail";
	// `tail -2f` is the obsolete form WITH a follow now (#179); its cases are
	// LeshniciUtilitiesFollowTest's, where a scripted host can end the follow.
}

TEST_F(LeshniciUtilitiesTest, TailTakesTheLastTenLinesOfASeekableFile) {
	std::string twelve;
	for (int i = 1; i <= 12; ++i)
		twelve += std::to_string(i) + "\n";
	write_file("twelve", twelve);
	EXPECT_EQ(capture("tail " + data_file("twelve")),
	          "3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n");
	EXPECT_EQ(capture("tail -n 2 " + data_file("twelve")), "11\n12\n");
	EXPECT_EQ(capture("tail -n 1 " + data_file("twelve")), "12\n")
		<< "the trailing newline TERMINATES the last line rather than starting one; "
		<< "getting it wrong prints an empty line here";
	EXPECT_EQ(capture("tail -n 0 " + data_file("twelve")), "");
	EXPECT_EQ(capture("tail -n 99 " + data_file("twelve")), twelve);
}

TEST_F(LeshniciUtilitiesTest, TailCrossesTheBackwardScansBlockBoundary) {
	// The backward scan reads 64 KiB at a time. A file bigger than one block, whose
	// answer is in the last of them, is what makes the multi-block loop run at all;
	// a file bigger than one block whose answer is NOT in the last block is what
	// makes the offset arithmetic matter.
	std::string big;
	const int lines = 40000;  // roughly 270 KiB of digits and newlines
	for (int i = 0; i < lines; ++i)
		big += std::to_string(i) + "\n";
	write_file("big", big);
	EXPECT_EQ(capture("tail -n 2 " + data_file("big")), "39998\n39999\n");
	EXPECT_EQ(capture("tail -n 1 " + data_file("big")), "39999\n");
	// The whole file back, which only happens if the scan stops at offset zero
	// rather than running off the front of it.
	EXPECT_EQ(capture("tail -n " + std::to_string(lines + 10) + " " +
	                  data_file("big")),
	          big);
}

TEST_F(LeshniciUtilitiesTest, TailOverAPipeUsesTheRingAndAgreesWithTheFile) {
	std::string six;
	for (int i = 1; i <= 6; ++i)
		six += std::to_string(i) + "\n";
	write_file("six", six);
	// The SAME answer by two different algorithms: a pipe cannot seek, so this
	// goes through the ring, and a disagreement between the two is the bug this
	// pair exists to catch.
	EXPECT_EQ(capture("tail -n 2 " + data_file("six")), "5\n6\n");
	EXPECT_EQ(capture("cat " + data_file("six") + " | tail -n 2"), "5\n6\n");
	EXPECT_EQ(capture("cat " + data_file("six") + " | tail -n 99"), six);
	EXPECT_EQ(capture("cat " + data_file("six") + " | tail -n 0"), "");
}

TEST_F(LeshniciUtilitiesTest, TheLineRingsGrowIntoAHugeCountRatherThanReservingIt) {
	// `tail -n N` and `head -n -N` over a pipe hold up to N lines, and N is the
	// user's: a count past what the stream holds must cost what the stream holds,
	// not N empty strings up front - the byte rings' rule, carried to the lines.
	// Reserving it asked the allocator for terabytes and died.
	write_file("three", "1\n2\n3\n");
	const std::string path = data_file("three");
	EXPECT_EQ(capture("cat " + path + " | tail -n 99999999999"), "1\n2\n3\n");
	EXPECT_EQ(capture("cat " + path + " | head -n -99999999999"), "");
	// And a ring that does fill still wraps, from a count smaller than the stream.
	EXPECT_EQ(capture("cat " + path + " | tail -n 2"), "2\n3\n");
	EXPECT_EQ(capture("cat " + path + " | head -n -2"), "1\n");
}

TEST_F(LeshniciUtilitiesTest, TailKeepsALastLineWithNoNewline) {
	write_file("unterminated", "a\nb\nc");
	EXPECT_EQ(capture("tail -n 2 " + data_file("unterminated")), "b\nc");
	EXPECT_EQ(capture("cat " + data_file("unterminated") + " | tail -n 2"), "b\nc");
	EXPECT_EQ(capture("tail -n 1 " + data_file("unterminated")), "c");
}

TEST_F(LeshniciUtilitiesTest, TailHeadsEachFileOnlyWhenMoreThanOneWasAsked) {
	write_file("one", "1\n");
	write_file("two", "2\n");
	EXPECT_EQ(capture("tail -n 1 " + data_file("one")), "1\n");
	const std::string both = capture("tail -n 1 " + data_file("one") + " " +
	                                 data_file("two"));
	EXPECT_EQ(both, "==> " + data_file("one") + " <==\n1\n" +
	                "\n==> " + data_file("two") + " <==\n2\n");
}

TEST_F(LeshniciUtilitiesTest, TailReportsAFileItCannotOpen) {
	EXPECT_EQ(run("tail " + data_file("gone") + " 2>/dev/null"), 1);
	// TWO STATUSES, AND THEY ARE NOT THE SAME ONE (#178). coreutils exits 1 for a
	// number it cannot read - `xdectoumax`'s EXIT_FAILURE - and reserves the usage
	// path for a bad OPTION, which is 2 in this tree. A script that tells the two
	// apart gets the same two answers here as it gets from /usr/bin/tail.
	EXPECT_EQ(run("tail -c abc 2>/dev/null"), 1);
	EXPECT_EQ(run("tail -n 99999999999999999999 2>/dev/null"), 1);
	EXPECT_EQ(run("tail -Z 2>/dev/null"), 2) << "an illegal option is still a usage error";
	EXPECT_EQ(run("tail -n 2>/dev/null"), 2) << "and so is an option with nothing after it";
}

TEST_F(LeshniciUtilitiesTest, TailReadsAMinusCountAsThePlainCount) {
	// coreutils reads `tail -n -5` as `tail -n 5`: a tail has one end that a bare
	// count can mean, so the sign carries no information and is accepted rather
	// than refused. `head`'s identical spelling is a whole second algorithm, which
	// is exactly why the sigil is data rather than a decision the parse makes.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -n -2 " + data_file("five")), "4\n5\n");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -n -2"), "4\n5\n");
	EXPECT_EQ(capture("tail -c -3 " + data_file("five")), "\n5\n");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c -3"), "\n5\n");
}

TEST_F(LeshniciUtilitiesTest, TailFromLineNWithAPlusCount) {
	// `-n +N` reads the OTHER END of the file, and it reads it FORWARD - so a file
	// and a pipe take the same path and there is no backward scan to get wrong. The
	// pair below is the same disagreement-catcher the ring cases are.
	std::string five;
	for (int i = 1; i <= 5; ++i)
		five += std::to_string(i) + "\n";
	write_file("five", five);
	EXPECT_EQ(capture("tail -n +2 " + data_file("five")), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -n +2"), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -n +1 " + data_file("five")), five);
	EXPECT_EQ(capture("tail -n +0 " + data_file("five")), five)
		<< "line one has nothing before it, so +0 is +1 rather than an error";
	EXPECT_EQ(capture("tail -n +5 " + data_file("five")), "5\n");

	// A LINE WITH NO NEWLINE IS STILL A LINE, at this end as well as the other.
	write_file("unterminated", "a\nb\nc");
	EXPECT_EQ(capture("tail -n +2 " + data_file("unterminated")), "b\nc");
	EXPECT_EQ(capture("cat " + data_file("unterminated") + " | tail -n +2"), "b\nc");
	EXPECT_EQ(capture("tail -n +3 " + data_file("unterminated")), "c");
}

TEST_F(LeshniciUtilitiesTest, TailFromAPositionPastTheEndWritesNothingAndSucceeds) {
	// Not an error: asking for line 99 of a five-line file is a well-formed request
	// whose answer is empty, which is what every tail there is says and what the
	// skip loop running out of input already does.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -n +99 " + data_file("five")), "");
	EXPECT_EQ(run("tail -n +99 " + data_file("five")), 0);
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -n +99"), "");
	EXPECT_EQ(capture("tail -c +99 " + data_file("five")), "");
	EXPECT_EQ(run("tail -c +99 " + data_file("five")), 0);
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c +99"), "");
}

TEST_F(LeshniciUtilitiesTest, TailTakesTheLastBytesWithMinusC) {
	// The seekable answer is one subtraction, the pipe's is a ring, and the pair has
	// to agree - the same argument the line cases make, one level down.
	write_file("five", "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -c 3 " + data_file("five")), "\n5\n");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c 3"), "\n5\n");
	EXPECT_EQ(capture("tail -c 0 " + data_file("five")), "");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c 0"), "");
	EXPECT_EQ(capture("tail -c 99 " + data_file("five")), "1\n2\n3\n4\n5\n")
		<< "a count longer than the file is the whole file, from offset zero";
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c 99"), "1\n2\n3\n4\n5\n");

	write_file("unterminated", "a\nb\nc");
	EXPECT_EQ(capture("tail -c 2 " + data_file("unterminated")), "\nc");
	EXPECT_EQ(capture("cat " + data_file("unterminated") + " | tail -c 2"), "\nc")
		<< "bytes have no terminator, so the last-newline rule the line scan needs "
		<< "has nothing to do here";
}

TEST_F(LeshniciUtilitiesTest, TailFromByteNWithAPlusCount) {
	write_file("five", "1\n2\n3\n4\n5\n");
	// `+N` IS ONE-BASED: byte 3 of `1\n2\n3\n4\n5\n` is the `2`.
	EXPECT_EQ(capture("tail -c +3 " + data_file("five")), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("cat " + data_file("five") + " | tail -c +3"), "2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -c +1 " + data_file("five")), "1\n2\n3\n4\n5\n");
	EXPECT_EQ(capture("tail -c +0 " + data_file("five")), "1\n2\n3\n4\n5\n")
		<< "byte one has nothing before it, so +0 is +1";
	EXPECT_EQ(capture("tail -c +10 " + data_file("five")), "\n");
}

TEST_F(LeshniciUtilitiesTest, TailsByteRingWrapsWhenTheCountIsBiggerThanOneRead) {
	// THE CASE THE RING ARITHMETIC IS FOR. Reads are 64 KiB, so a count below that
	// is answered by one block and never wraps at all - the modulo, the two-memcpy
	// split and the `oldest` index only run when the count spans several reads, and
	// a ring that is wrong there is right everywhere the smaller cases look.
	std::string big;
	while (big.size() < 300 * 1024)
		big += std::to_string(big.size()) + "\n";
	write_file("big", big);
	const std::size_t want = 100 * 1024;  // more than one read, less than the file
	const std::string expected = big.substr(big.size() - want);
	EXPECT_EQ(capture("tail -c " + std::to_string(want) + " " + data_file("big")), expected);
	EXPECT_EQ(capture("cat " + data_file("big") + " | tail -c " + std::to_string(want)),
	          expected)
		<< "the ring disagreed with the seek";
}

TEST_F(LeshniciUtilitiesTest, AnExtensionBuiltinInAPipelineStageStillRuns) {
	// A stage runs in its own process and reaches try_run_builtin through a
	// DIFFERENT branch of the executor than a simple command does. The branch
	// asserts that a classified name always has a handler, which is only true if
	// its classify and its dispatch read the same gate.
	write_file("three", "1\n2\n3\n");
	EXPECT_EQ(capture("cat " + data_file("three") + " | head -n 1"), "1\n");
	EXPECT_EQ(capture("head -n 2 " + data_file("three") + " | tail -n 1"), "2\n");
}

TEST_F(LeshniciUtilitiesTest, RedirectionsApplyToAnExtensionBuiltinAndAreUndone) {
	write_file("src", "x\n");
	const std::string out = data_file("out");
	EXPECT_EQ(run("cat " + data_file("src") + " > " + out), 0);
	std::ifstream in{out};
	std::ostringstream text;
	text << in.rdbuf();
	EXPECT_EQ(text.str(), "x\n");
	// The shell's own stdout is back: a builtin runs in THIS process, so a
	// redirection that leaked would take the rest of the session with it.
	EXPECT_EQ(capture("echo after"), "after\n");
}

// --- ls: the quoting styles (#222) ---------------------------------------------

// EVERY EXPECTED STRING IN THIS SECTION WAS MEASURED against the GNU coreutils
// 9.11 on this machine, through an `od -c` differential over these very names.
// The locale is pinned per case: ASCII behaviour was matched under `LC_ALL=C`,
// and the multibyte cases under `LC_ALL=en_US.UTF-8`, because this shell treats
// every name as UTF-8 and that is the locale in which gls answers the same
// bytes - under `LC_ALL=C` gls escapes `é` as `\303\251` where this shell keeps
// it a letter, the one standing divergence and the tree's own (#108, and `-q`'s
// comment in ls.cpp).

namespace {
using lesh::leshnici::coreutils::default_quote_style;
using lesh::leshnici::coreutils::g_flavor;
using lesh::leshnici::coreutils::kGFlavor;
using lesh::leshnici::coreutils::quote_name;
using lesh::leshnici::coreutils::quote_style;
} // namespace

TEST(LeshniciUtilitiesQuoting, BothFlavoursDefaultsAreCompiledIntoThisBinary) {
	// THE FLAVOUR RULE, exercised: both sides are template instantiations here,
	// whatever kGFlavor the build chose, so the un-shipped flavour cannot rot.
	static_assert(default_quote_style<g_flavor::gnu>(true) == quote_style::shell_escape,
	              "gnu at a terminal is coreutils >= 8.25's shell-escape");
	static_assert(default_quote_style<g_flavor::gnu>(false) == quote_style::literal,
	              "into a pipe every flavour writes the bytes");
	static_assert(default_quote_style<g_flavor::bsd>(true) == quote_style::literal,
	              "bsd at a terminal is #180's raw bytes; -q does the protecting");
	static_assert(default_quote_style<g_flavor::bsd>(false) == quote_style::literal);
	// And the pair really differs in exactly one cell of the four.
	EXPECT_NE(default_quote_style<g_flavor::gnu>(true),
	          default_quote_style<g_flavor::bsd>(true));
	EXPECT_EQ(default_quote_style<g_flavor::gnu>(false),
	          default_quote_style<g_flavor::bsd>(false));
}

TEST(LeshniciUtilitiesQuoting, EveryStyleRendersTheBytesCoreutilsRenders) {
	lesh::tl::small_string out;
	const auto quoted = [&out](std::string_view name, quote_style style,
	                           std::string_view force = {}) {
		return quote_name(name, style, force, out) ? std::string{out.view()} : std::string{name};
	};

	// literal never rewrites, which is what keeps a plain `ls` allocation-free.
	EXPECT_FALSE(quote_name("a b", quote_style::literal, {}, out));

	// shell: quote only where a shell would need it. `@`, a control byte other
	// than \t\n\r, a mid-name `#`/`~`/`{` and a multibyte letter are all
	// measured as RAW - the elide pass really is quotearg's, not a guess.
	EXPECT_EQ(quoted("plain", quote_style::shell), "plain");
	EXPECT_EQ(quoted("a b", quote_style::shell), "'a b'");
	EXPECT_EQ(quoted("a@b", quote_style::shell), "a@b");
	EXPECT_EQ(quoted("a\tb", quote_style::shell), "'a\tb'");
	EXPECT_EQ(quoted("a\001b", quote_style::shell), "a\001b");
	EXPECT_EQ(quoted("a\ab", quote_style::shell), "a\ab");
	EXPECT_EQ(quoted("#a", quote_style::shell), "'#a'");
	EXPECT_EQ(quoted("a#b", quote_style::shell), "a#b");
	EXPECT_EQ(quoted("~", quote_style::shell), "'~'");
	EXPECT_EQ(quoted("a~b", quote_style::shell), "a~b");
	EXPECT_EQ(quoted("{", quote_style::shell), "'{'");
	EXPECT_EQ(quoted("a{b", quote_style::shell), "a{b");
	EXPECT_EQ(quoted("aéb", quote_style::shell), "aéb");
	EXPECT_EQ(quoted("", quote_style::shell), "''");

	// THE QUOTE'S TWO FORMS, gnulib's restart-as-C: a name whose only trouble is
	// the quote (or the quote plus double-quote-safe company) is `"..."`, and
	// one unsafe co-character sends it to `'...'\''...'` - each pair measured.
	EXPECT_EQ(quoted("a'b", quote_style::shell), "\"a'b\"");
	EXPECT_EQ(quoted("a' b", quote_style::shell), "\"a' b\"");
	EXPECT_EQ(quoted("q'@w", quote_style::shell), "\"q'@w\"");
	EXPECT_EQ(quoted("#q'w", quote_style::shell), "\"#q'w\"");
	EXPECT_EQ(quoted("'", quote_style::shell), "\"'\"");
	EXPECT_EQ(quoted("a'$b", quote_style::shell), "'a'\\''$b'");
	EXPECT_EQ(quoted("a'*b", quote_style::shell), "'a'\\''*b'");
	EXPECT_EQ(quoted("q'#w", quote_style::shell), "'q'\\''#w'");
	EXPECT_EQ(quoted("q'~w", quote_style::shell), "'q'\\''~w'");

	// shell-escape: the same elide rule, plus $'...' groups for what a terminal
	// would eat - mnemonics where C has them, three-digit octal otherwise, and
	// CONSECUTIVE escapes share one group.
	EXPECT_EQ(quoted("plain", quote_style::shell_escape), "plain");
	EXPECT_EQ(quoted("a\tb", quote_style::shell_escape), "'a'$'\\t''b'");
	EXPECT_EQ(quoted("a\nb", quote_style::shell_escape), "'a'$'\\n''b'");
	EXPECT_EQ(quoted("a\001b", quote_style::shell_escape), "'a'$'\\001''b'");
	EXPECT_EQ(quoted("a\177b", quote_style::shell_escape), "'a'$'\\177''b'");
	EXPECT_EQ(quoted("a\200\201b", quote_style::shell_escape), "'a'$'\\200\\201''b'");
	EXPECT_EQ(quoted("a\tb\tc", quote_style::shell_escape), "'a'$'\\t''b'$'\\t''c'");
	EXPECT_EQ(quoted("a\t", quote_style::shell_escape), "'a'$'\\t'");
	EXPECT_EQ(quoted("a'\tb", quote_style::shell_escape), "'a'\\'''$'\\t''b'");
	EXPECT_EQ(quoted("aéb", quote_style::shell_escape), "aéb");
	// U+0085 is VALID UTF-8 and a C1 control: printability is a codepoint fact,
	// not a decodability fact.
	EXPECT_EQ(quoted("a\302\205b", quote_style::shell_escape), "'a'$'\\302\\205''b'");

	// The always styles quote the boring names too.
	EXPECT_EQ(quoted("plain", quote_style::shell_always), "'plain'");
	EXPECT_EQ(quoted("a\tb", quote_style::shell_always), "'a\tb'");
	EXPECT_EQ(quoted("a'b", quote_style::shell_always), "\"a'b\"");
	EXPECT_EQ(quoted("plain", quote_style::shell_escape_always), "'plain'");
	EXPECT_EQ(quoted("a\tb", quote_style::shell_escape_always), "'a'$'\\t''b'");

	// c: "..." with C escapes; the quote and the backslash escape, the single
	// quote and the question mark do not (ls passes no trigraph flag).
	EXPECT_EQ(quoted("a b", quote_style::c), "\"a b\"");
	EXPECT_EQ(quoted("a\tb", quote_style::c), "\"a\\tb\"");
	EXPECT_EQ(quoted("a\"b", quote_style::c), "\"a\\\"b\"");
	EXPECT_EQ(quoted("a\\b", quote_style::c), "\"a\\\\b\"");
	EXPECT_EQ(quoted("a'b", quote_style::c), "\"a'b\"");
	EXPECT_EQ(quoted("a?b", quote_style::c), "\"a?b\"");
	EXPECT_EQ(quoted("a\001b", quote_style::c), "\"a\\001b\"");
	EXPECT_EQ(quoted("a\200b", quote_style::c), "\"a\\200b\"");
	EXPECT_EQ(quoted("aéb", quote_style::c), "\"aéb\"");

	// escape: c without the outer quotes, so the double quote is nobody's
	// delimiter and stays raw; the SPACE arrives through the force set, because
	// escaping it is ls.c's set_char_quoting and not quotearg's own style.
	EXPECT_EQ(quoted("a\tb", quote_style::escape), "a\\tb");
	EXPECT_EQ(quoted("a\"b", quote_style::escape), "a\"b");
	EXPECT_EQ(quoted("a b", quote_style::escape), "a b");
	EXPECT_EQ(quoted("a b", quote_style::escape, " "), "a\\ b");
	EXPECT_EQ(quoted("a\\b", quote_style::escape), "a\\\\b");

	// locale and clocale, in the C-locale clothes this shell wears (quoting.h's
	// argument): '...' with \' for the quote, and c verbatim.
	EXPECT_EQ(quoted("a'b", quote_style::locale), "'a\\'b'");
	EXPECT_EQ(quoted("a\"b", quote_style::locale), "'a\"b'");
	EXPECT_EQ(quoted("a b", quote_style::clocale), "\"a b\"");
	EXPECT_EQ(quoted("a\"b", quote_style::clocale), "\"a\\\"b\"");

	// The force set: presence quotes under the elide styles, a backslash lands
	// under the C family, and classify's slice really does skip the `*`.
	EXPECT_EQ(quoted("x@y", quote_style::shell, "=>@|"), "'x@y'");
	EXPECT_EQ(quoted("x=y", quote_style::c, "=>@|"), "\"x\\=y\"");
	EXPECT_EQ(quoted("a*b", quote_style::escape, "*=>@|"), "a\\*b");
	EXPECT_EQ(quoted("a*b", quote_style::escape, "=>@|"), "a*b");
}

TEST_F(LeshniciUtilitiesTest, LsQuotingStyleWordsReachTheListing) {
	// `LC_ALL=C` pins the ORDER only - the quote pass never reads the locale.
	const scoped_locale c{"C"};
	write_file("a b", "");
	write_file("a'b", "");
	write_file("wi\tde", "");
	EXPECT_EQ(capture("ls --quoting-style=literal " + data), "a b\na'b\nwi\tde\n");
	EXPECT_EQ(capture("ls --quoting-style=shell " + data), "'a b'\n\"a'b\"\n'wi\tde'\n");
	EXPECT_EQ(capture("ls --quoting-style=shell-always " + data),
	          "'a b'\n\"a'b\"\n'wi\tde'\n");
	EXPECT_EQ(capture("ls --quoting-style=shell-escape " + data),
	          "'a b'\n\"a'b\"\n'wi'$'\\t''de'\n");
	EXPECT_EQ(capture("ls --quoting-style=shell-escape-always " + data),
	          "'a b'\n\"a'b\"\n'wi'$'\\t''de'\n");
	EXPECT_EQ(capture("ls --quoting-style=c " + data), "\"a b\"\n\"a'b\"\n\"wi\\tde\"\n");
	EXPECT_EQ(capture("ls --quoting-style=escape " + data), "a\\ b\na'b\nwi\\tde\n");
	EXPECT_EQ(capture("ls --quoting-style=locale " + data), "'a b'\n'a\\'b'\n'wi\\tde'\n");
	EXPECT_EQ(capture("ls --quoting-style=clocale " + data),
	          "\"a b\"\n\"a'b\"\n\"wi\\tde\"\n");
	// `c-maybe` is coreutils' tenth word and deliberately not here - refused
	// loudly, exit 2, the empty-capture shape every refused word in this file has.
	EXPECT_EQ(capture("ls --quoting-style=c-maybe " + data), "");
}

TEST_F(LeshniciUtilitiesTest, TheQuotingLettersAreTheirWordsExactly) {
	const scoped_locale c{"C"};
	write_file("a b", "");
	write_file("wi\tde", "");
	const auto same = [this](const std::string& letters, const std::string& word) {
		EXPECT_EQ(capture("ls " + letters + " " + data),
		          capture("ls --quoting-style=" + word + " " + data))
			<< letters << " should be --quoting-style=" << word;
	};
	same("-N", "literal");
	same("--literal", "literal");
	same("-Q", "c");
	same("--quote-name", "c");
	same("-b", "escape");
	same("--escape", "escape");
}

TEST_F(LeshniciUtilitiesTest, QuotingStyleTheVariableIsTheFallbackAndStaysQuiet) {
	const scoped_locale c{"C"};
	write_file("a b", "");
	// The variable is read off the SHELL, like COLUMNS - no export needed.
	EXPECT_EQ(capture("QUOTING_STYLE=shell-always; ls " + data), "'a b'\n");
	// An explicit flag beats it, wherever it stands.
	EXPECT_EQ(capture("QUOTING_STYLE=shell-always; ls -N " + data), "a b\n");
	// A unique prefix names its word, argmatch's rule.
	EXPECT_EQ(capture("QUOTING_STYLE=cl; ls " + data), "\"a b\"\n");
	// Junk and ambiguity fall to the default QUIETLY - coreutils warns here, and
	// the divergence is argued at `match_quoting_word`: the three environment
	// readers in ls.cpp answer junk the same way or the set reads as an accident.
	EXPECT_EQ(capture("QUOTING_STYLE=bogus; ls " + data), "a b\n");
	EXPECT_EQ(capture("QUOTING_STYLE=shell-e; ls " + data), "a b\n");
}

TEST_F(LeshniciUtilitiesTest, LsMinusZeroWritesTheLiteralStylePositionally) {
	const scoped_locale c{"C"};
	write_file("a b", "");
	// coreutils' ZERO_OPTION stores literal outright, an ordinary
	// last-one-wins member of the style group - both directions measured.
	EXPECT_EQ(capture("ls --zero " + data), std::string("a b\0", 4));
	EXPECT_EQ(capture("ls --quoting-style=shell --zero " + data), std::string("a b\0", 4));
	EXPECT_EQ(capture("ls --zero --quoting-style=shell " + data), std::string("'a b'\0", 6));
	// And as an explicit style it stops the variable from being consulted.
	EXPECT_EQ(capture("QUOTING_STYLE=shell-always; ls --zero " + data),
	          std::string("a b\0", 4));
}

TEST_F(LeshniciUtilitiesTest, ShowControlCharsIsMinusQsOwnGroupAndNotTheStyles) {
	write_file("wi\tde", "");
	// One mode group, last one wins.
	EXPECT_EQ(capture("ls -q --show-control-chars " + data), "wi\tde\n");
	EXPECT_EQ(capture("ls --show-control-chars -q " + data), "wi?de\n");
	// And it is NOT the quoting style: `-N` at a terminal still writes the `?`,
	// because the substitution's terminal default is its own (measured against
	// gls on a pty) - while `-N --show-control-chars` turns both off.
	EXPECT_EQ(capture_on_tty("ls -1 -N " + data), "wi?de\n");
	EXPECT_EQ(capture_on_tty("ls -1 -N --show-control-chars " + data), "wi\tde\n");
}

TEST_F(LeshniciUtilitiesTest, TheQuestionMarksRunOverTheQuotedBytes) {
	write_file("wi\tde", "");
	// ls.c's order: quote first, substitute second. Plain `shell` leaves the tab
	// raw inside its quotes for the `?` to find; the escaping styles removed it.
	EXPECT_EQ(capture("ls -q --quoting-style=shell " + data), "'wi?de'\n");
	EXPECT_EQ(capture("ls -q --quoting-style=c " + data), "\"wi\\tde\"\n");
	EXPECT_EQ(capture("ls -q --quoting-style=shell-escape " + data), "'wi'$'\\t''de'\n");
}

TEST_F(LeshniciUtilitiesTest, TheIndicatorCharactersJoinTheQuoting) {
	const scoped_locale c{"C"};
	write_file("a*b", "");
	write_file("x=y", "");
	write_file("x@y", "");
	// Under a plain listing `@` is nobody's special; under `-F` a trailing `@`
	// would claim the file is a symlink, so its presence in a name becomes a
	// reason to quote - ls.c's set_char_quoting, measured.
	EXPECT_EQ(capture("ls --quoting-style=shell " + data), "'a*b'\n'x=y'\nx@y\n");
	EXPECT_EQ(capture("ls -F --quoting-style=shell " + data), "'a*b'\n'x=y'\n'x@y'\n");
	// classify SKIPS the star (ls.c indexes one past it); file-type keeps it.
	EXPECT_EQ(capture("ls -F --quoting-style=escape " + data), "a*b\nx\\=y\nx\\@y\n");
	EXPECT_EQ(capture("ls --file-type --quoting-style=escape " + data),
	          "a\\*b\nx\\=y\nx\\@y\n");
}

TEST_F(LeshniciUtilitiesTest, TheAlignmentPadLinesUpAMixedBlock) {
	const scoped_locale c{"C"};
	write_file("a b", "");
	write_file("zz", "");
	set_time("a b", 1'700'000'000);
	set_time("zz", 1'700'000'000);
	// coreutils' align_variable_outer_quotes: in a block where SOME name took
	// quotes, an unquoted name is printed one space later, in the long format
	// and the column layouts - and the space is part of the measured width, so
	// the gutter shrinks by one. `-1` and `-m` never pad. All measured.
	EXPECT_EQ(capture("COLUMNS=40; ls -C --quoting-style=shell " + data), "'a b'   zz\n");
	EXPECT_EQ(capture("COLUMNS=40; ls -x --quoting-style=shell " + data), "'a b'   zz\n");
	EXPECT_EQ(capture("ls -1 --quoting-style=shell " + data), "'a b'\nzz\n");
	EXPECT_EQ(capture("COLUMNS=40; ls -m --quoting-style=shell " + data), "'a b', zz\n");
	// The long format: the quote and the pad land in the same column.
	const std::string longform = capture("ls -l --quoting-style=shell " + data);
	const std::size_t first = longform.find('\n') + 1;   // past the total line
	const std::size_t second = longform.find('\n', first) + 1;
	const std::size_t quote_at = longform.find("'a b'", first);
	const std::size_t name_at = longform.find("zz", second);
	ASSERT_NE(quote_at, std::string::npos);
	ASSERT_NE(name_at, std::string::npos);
	EXPECT_EQ(quote_at - first + 1, name_at - second)
		<< "the unquoted name sits one column past where the quote opens:\n"
		<< longform;
	// A block with nothing quoted owes nobody a pad.
	EXPECT_EQ(capture("ls -1 --quoting-style=shell " + data_file("zz")),
	          data_file("zz") + "\n");
}

TEST_F(LeshniciUtilitiesTest, TheTtyQuotingDefaultFollowsTheCompiledFlavour) {
	write_file("a b", "");
	// The end-to-end half of the flavour rule: the pty sees whichever default
	// this binary was built with (the pure-function case above holds the other
	// side), and a pipe is literal under both.
	EXPECT_EQ(capture_on_tty("ls -1 " + data),
	          kGFlavor == g_flavor::bsd ? "a b\n" : "'a b'\n");
	EXPECT_EQ(capture("ls " + data), "a b\n");
	// An explicit style overrides the flavour default at the terminal too.
	EXPECT_EQ(capture_on_tty("ls -1 --quoting-style=shell-always " + data), "'a b'\n");
}

TEST_F(LeshniciUtilitiesTest, TheHeaderAndTheLinkTargetQuoteToo) {
	const scoped_locale c{"C"};
	write_file("a b", "");
	ASSERT_EQ(::mkdir(data_file("s p").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("a b", data_file("lnk").c_str()), 0);
	// The `-R` header takes the dirname options - the style plus a flagged
	// colon, and NOT the space `-b` flags or the indicator characters - so
	// `.../s p` is quoted here for its space while a `-b` header stays raw.
	const std::string tree = capture("ls -R --quoting-style=shell " + data);
	EXPECT_NE(tree.find("'" + data_file("s p") + "':\n"), std::string::npos) << tree;
	const std::string escaped = capture("ls -Rb " + data);
	EXPECT_NE(escaped.find(data_file("s p") + ":\n"), std::string::npos) << escaped;
	// A symlink's target is quoted with the same style as the name; the target
	// never takes the alignment pad.
	const std::string longform = capture("ls -l --quoting-style=shell-always " + data);
	EXPECT_NE(longform.find("'lnk' -> 'a b'"), std::string::npos) << longform;
}

// --- ls: the time styles (#223) --------------------------------------------------

namespace {

// THE ZONE A DATE RENDERS IN IS THE TEST PROCESS'S ENVIRONMENT, for
// `scoped_locale`'s reason two sections up: the builtin runs in this process
// and `localtime_r` reads `TZ`, so a case that asserts bytes pins the zone -
// UTC0, which has no DST edge for an epoch to fall over - and puts back
// whatever the machine had.
class scoped_timezone {
public:
	explicit scoped_timezone(const char* zone) {
		if (const char* was = ::getenv("TZ")) {
			_had = true;
			_was = was;
		}
		::setenv("TZ", zone, 1);
		::tzset();
	}
	~scoped_timezone() {
		if (_had)
			::setenv("TZ", _was.c_str(), 1);
		else
			::unsetenv("TZ");
		::tzset();
	}

private:
	bool _had = false;
	std::string _was;
};

// The expected bytes, through the same libc the builtin renders with - the
// recent rows depend on when the test runs, so their needles are computed, and
// only the FORMAT is asserted as a constant.
[[nodiscard]] std::string stamp(std::time_t when, const char* format) {
	std::tm tm{};
	if (::localtime_r(&when, &tm) == nullptr)
		return {};
	char out[128];
	return std::strftime(out, sizeof out, format, &tm) == 0 ? std::string{} : std::string{out};
}

// 2020-01-02 03:04:05 UTC: the fixed epoch the old rows wear. Chosen over a
// `now - constant` so the expected bytes are literals a reader can check
// against `gls` by hand.
inline constexpr std::time_t kOldEpoch = 1577934245;

} // namespace

TEST_F(LeshniciUtilitiesTest, LsNamedTimeStylesRenderTheFixedEpochsByteForByte) {
	const scoped_timezone utc{"UTC0"};
	write_file("old", "");
	write_file("recent", "");
	set_time("old", kOldEpoch);
	const std::time_t recent = std::time(nullptr) - 3600;
	set_time("recent", recent);

	// full-iso: one format for both rows, and the one with NANOSECONDS - zeros
	// here, because `set_time` writes whole seconds; the microsecond case has
	// its own file below.
	const std::string full = capture("ls -l --time-style=full-iso " + data);
	EXPECT_NE(full.find(" 2020-01-02 03:04:05.000000000 +0000 old\n"), std::string::npos) << full;
	EXPECT_NE(full.find(" " + stamp(recent, "%Y-%m-%d %H:%M:%S") + ".000000000 +0000 recent\n"),
	          std::string::npos)
		<< full;

	// The microseconds `utimes` can carry come out as nanoseconds' first six
	// digits - the same field the `-t` sort compares (#221), now printed.
	write_file("micro", "");
	struct timeval fine[2];
	fine[0].tv_sec = kOldEpoch;
	fine[0].tv_usec = 123456;
	fine[1] = fine[0];
	ASSERT_EQ(::utimes(data_file("micro").c_str(), fine), 0);
	const std::string nano = capture("ls -l --time-style=full-iso " + data_file("micro"));
	EXPECT_NE(nano.find(" 2020-01-02 03:04:05.123456000 +0000 "), std::string::npos) << nano;

	// long-iso: one format, no seconds.
	const std::string longiso = capture("ls -l --time-style=long-iso " + data);
	EXPECT_NE(longiso.find(" 2020-01-02 03:04 old\n"), std::string::npos) << longiso;
	EXPECT_NE(longiso.find(" " + stamp(recent, "%Y-%m-%d %H:%M") + " recent\n"),
	          std::string::npos)
		<< longiso;

	// iso: the pair that DIFFERS - the old row is the date and a trailing space
	// (so both rows are eleven columns), the recent row drops the year for the
	// clock. The two spaces before `old` are the cell's trailing space plus the
	// column separator, gls's own bytes.
	const std::string iso = capture("ls -l --time-style=iso " + data);
	EXPECT_NE(iso.find(" 2020-01-02  old\n"), std::string::npos) << iso;
	EXPECT_NE(iso.find(" " + stamp(recent, "%m-%d %H:%M") + " recent\n"), std::string::npos)
		<< iso;

	// locale: the traditional pair, because this shell sets no LC_TIME - which
	// is also gls's answer under LC_ALL=C, so `locale` and the default are one
	// listing.
	const std::string traditional = capture("ls -l --time-style=locale " + data);
	EXPECT_NE(traditional.find(" Jan  2  2020 old\n"), std::string::npos) << traditional;
	EXPECT_NE(traditional.find(" " + stamp(recent, "%b %e %H:%M") + " recent\n"),
	          std::string::npos)
		<< traditional;
	EXPECT_EQ(traditional, capture("ls -l " + data))
		<< "locale IS the default pair, not merely shaped like it";
}

TEST_F(LeshniciUtilitiesTest, LsPlusFormatSharesOneLineAndSplitsOnTheNewline) {
	const scoped_timezone utc{"UTC0"};
	write_file("old", "");
	write_file("recent", "");
	set_time("old", kOldEpoch);
	const std::time_t recent = std::time(nullptr) - 3600;
	set_time("recent", recent);

	// No newline: both rows wear the one format.
	const std::string shared = capture("ls -l --time-style=+%Y_%H " + data);
	EXPECT_NE(shared.find(" 2020_03 old\n"), std::string::npos) << shared;
	EXPECT_NE(shared.find(" " + stamp(recent, "%Y_%H") + " recent\n"), std::string::npos)
		<< shared;

	// One newline SPLITS: old rows above it, recent below - and the two widths
	// need not agree, in which case the names misalign exactly as gls's do (the
	// date column is the one long-format column that is never padded; ls.c
	// writes the stamp and one space).
	const std::string split = capture("ls -l --time-style='+O%Y\nR%H' " + data);
	EXPECT_NE(split.find(" O2020 old\n"), std::string::npos) << split;
	EXPECT_NE(split.find(" R" + stamp(recent, "%H") + " recent\n"), std::string::npos) << split;

	// A second newline is refused before anything lists - coreutils' "invalid
	// time style format", the tree's status 2.
	EXPECT_EQ(run("ls -l --time-style='+a\nb\nc' " + data + " 2>/dev/null"), 2);

	// A bare `+` is the empty format on both sides: an empty date cell, its two
	// framing spaces still there, and no fallback number - gls's own bytes.
	const std::string empty = capture("ls -l --time-style=+ " + data_file("old"));
	EXPECT_NE(empty.find(" 0  " + data_file("old") + "\n"), std::string::npos) << empty;
}

TEST_F(LeshniciUtilitiesTest, LsPlusFormatTakesNstrftimesFlagsOnN) {
	// gnulib's `%N` takes the `_`, `-` and `0` padding flags (and `^`, `#`, which
	// change nothing for digits) before its width, and a width of none or zero is
	// nine. The digits are trimmed of trailing zeros and padded back to the width
	// with the flag's pad - so `-` is the trimmed digits alone. Every expected
	// value here is gls 9.12's, for a time whose nanoseconds are 500000000.
	write_file("half", "");
	struct timeval half[2];
	half[0].tv_sec = kOldEpoch;
	half[0].tv_usec = 500000;
	half[1] = half[0];
	ASSERT_EQ(::utimes(data_file("half").c_str(), half), 0);
	const auto cell = [&](const std::string& format) {
		const std::string line =
			capture("ls -g --time-style='+[" + format + "]' " + data_file("half"));
		const std::size_t open = line.find('[');
		const std::size_t close = line.find(']', open);
		return open == std::string::npos || close == std::string::npos
			? line
			: line.substr(open + 1, close - open - 1);
	};
	EXPECT_EQ(cell("%N"), "500000000");
	EXPECT_EQ(cell("%0N"), "500000000");
	EXPECT_EQ(cell("%00N"), "500000000");
	EXPECT_EQ(cell("%-N"), "5");
	EXPECT_EQ(cell("%_N"), "5        ");
	EXPECT_EQ(cell("%_3N"), "5  ");
	EXPECT_EQ(cell("%-3N"), "5");
	EXPECT_EQ(cell("%03N"), "500");
	EXPECT_EQ(cell("%3N"), "500");
	EXPECT_EQ(cell("%12N"), "500000000000");
	EXPECT_EQ(cell("%_12N"), "5           ");
	EXPECT_EQ(cell("%^N"), "500000000");
	EXPECT_EQ(cell("%#N"), "500000000");
	// A CONVERSION WITH NO LETTER IS TEXT (#266), nstrftime's `bad_format`: the
	// flags, width and modifiers before another `%` or the end are written as
	// typed. macOS strftime swallowed `%_` and the digits after it.
	EXPECT_EQ(cell("%_%N"), "%_500000000");
	EXPECT_EQ(cell("%_5%N"), "%_5500000000");
	EXPECT_EQ(cell("%E%N"), "%E500000000");
	EXPECT_EQ(cell("%::%N"), "%::500000000");
	EXPECT_EQ(cell("x%_"), "x%_");
	EXPECT_EQ(cell("%%_"), "%_");
	EXPECT_EQ(cell("%%"), "%");
	EXPECT_EQ(cell("%:q"), "%:q");
}

TEST_F(LeshniciUtilitiesTest, LsTimeStyleTheVariableSpeaksOnlyWhenNoFlagDid) {
	const scoped_timezone utc{"UTC0"};
	write_file("old", "");
	set_time("old", kOldEpoch);

	const std::string iso = capture("ls -l --time-style=iso " + data);
	const std::string longiso = capture("ls -l --time-style=long-iso " + data);
	const std::string fulliso = capture("ls -l --time-style=full-iso " + data);

	// TIME_STYLE is the default's source - read off the SHELL, like COLUMNS and
	// QUOTING_STYLE, because this runs inside the shell that owns it.
	ASSERT_TRUE(state.set("TIME_STYLE", "long-iso"));
	EXPECT_EQ(capture("ls -l " + data), longiso);
	// ... and only the default's: either flag beats it, in either position.
	EXPECT_EQ(capture("ls -l --time-style=iso " + data), iso);
	EXPECT_EQ(capture("ls --full-time " + data), fulliso);

	// The variable takes the `+FORMAT` grammar whole, newline included.
	ASSERT_TRUE(state.set("TIME_STYLE", "+O%Y\nR%H"));
	EXPECT_NE(capture("ls -l " + data).find(" O2020 old\n"), std::string::npos);

	// A word nobody can read is refused under the long format - coreutils
	// refuses TIME_STYLE too, unlike the QUOTING_STYLE it merely warns about,
	// so the quiet-junk-environment rule deliberately does NOT apply - and is
	// never consulted outside it.
	ASSERT_TRUE(state.set("TIME_STYLE", "bogus"));
	EXPECT_EQ(run("ls -l " + data + " 2>/dev/null"), 2);
	EXPECT_EQ(run("ls -1 " + data + " 2>/dev/null"), 0);
	EXPECT_EQ(capture("ls -1 " + data), "old\n");
}

TEST_F(LeshniciUtilitiesTest, LsPosixPrefixedStylesDeferToPosixlyCorrect) {
	const scoped_timezone utc{"UTC0"};
	write_file("old", "");
	set_time("old", kOldEpoch);

	const std::string longiso = capture("ls -l --time-style=long-iso " + data);
	const std::string traditional = capture("ls -l " + data);
	ASSERT_NE(longiso, traditional);

	// coreutils' rule is "a posix- style takes effect only outside the POSIX
	// locale"; this shell HAS no LC_TIME (it never calls setlocale), so the
	// prefix defers to POSIXLY_CORRECT instead - the knob the block-size chain
	// already honours. Unset: the prefix strips, repeatedly, as ls.c's `while`
	// strips it.
	EXPECT_EQ(capture("ls -l --time-style=posix-long-iso " + data), longiso);
	EXPECT_EQ(capture("ls -l --time-style=posix-posix-long-iso " + data), longiso);
	// Set - on PRESENCE, like every other reader of the variable - the style is
	// ignored whole and the traditional pair stands...
	EXPECT_EQ(capture("POSIXLY_CORRECT=1; ls -l --time-style=posix-long-iso " + data),
	          traditional);
	// ... while an unprefixed style is untouched by it.
	EXPECT_EQ(capture("ls -l --time-style=long-iso " + data), longiso);
}

TEST_F(LeshniciUtilitiesTest, LsFullTimeIsTheLongFormatWithFullIsoDates) {
	const scoped_timezone utc{"UTC0"};
	write_file("old", "");
	set_time("old", kOldEpoch);

	// The documented equivalence, byte for byte.
	EXPECT_EQ(capture("ls --full-time " + data),
	          capture("ls -l --time-style=full-iso " + data));
	// It is one STORE with --time-style (coreutils' time_style_option), so the
	// last of the two wins in either order - measured against gls.
	EXPECT_EQ(capture("ls --full-time --time-style=iso " + data),
	          capture("ls -l --time-style=iso " + data));
	EXPECT_EQ(capture("ls --time-style=iso --full-time " + data),
	          capture("ls -l --time-style=full-iso " + data));
}

TEST_F(LeshniciUtilitiesTest, LsTimeBirthListsAndSortsByTheBirthClock) {
#if !defined(__APPLE__)
	GTEST_SKIP() << "the assertions read st_birthtimespec; Linux's statx path is "
	             << "correct-by-inspection per the portability rule (#181)";
#else
	const scoped_timezone utc{"UTC0"};
	// Two files whose BIRTH order is their creation order; the filesystem stamps
	// nanoseconds, so consecutive creats differ, and the sleep is only against
	// a filesystem that rounds.
	write_file("first", "");
	::usleep(20000);
	write_file("second", "");

	struct stat st {};
	ASSERT_EQ(::stat(data_file("first").c_str(), &st), 0);
	if (st.st_birthtimespec.tv_sec == 0 ||
	    (st.st_birthtimespec.tv_sec == -1 && st.st_birthtimespec.tv_nsec == -1))
		GTEST_SKIP() << "this filesystem reports no birth time";

	// The MTIMES are set to the REVERSE of the birth order, so the two clocks
	// give opposite listings and a `-t` that quietly read mtime would fail. The
	// reversal goes FORWARD in time because APFS lowers a birth time to any
	// mtime set beneath it - `utimes` into the past would quietly rewrite the
	// very clock under test, and the first run of this case proved it.
	const std::time_t now = std::time(nullptr);
	set_time("first", now + 2000);
	set_time("second", now + 1000);

	EXPECT_EQ(capture("ls -t " + data), "first\nsecond\n");
	EXPECT_EQ(capture("ls -t --time=birth " + data), "second\nfirst\n");
	// The explicit-time rule (#221) covers the new word: `--time=birth` with no
	// sort and no long format asked SORTS by birth.
	EXPECT_EQ(capture("ls --time=birth " + data), "second\nfirst\n");
	// `creation` is the same clock, and an unambiguous prefix of it works.
	EXPECT_EQ(capture("ls --time=creation " + data), "second\nfirst\n");
	EXPECT_EQ(capture("ls --time=cr " + data), "second\nfirst\n");

	// The long format prints the birth time as a DATE - never the padded `?`
	// that stands where a filesystem cannot say (ls.c's `%*s` fallback, which
	// this machine cannot reach and the differential cannot cross).
	const std::string listing = capture("ls -l --time=birth " + data);
	EXPECT_EQ(listing.find(" ? "), std::string::npos) << listing;
	EXPECT_NE(listing.find(stamp(st.st_birthtimespec.tv_sec, "%b %e %H:%M") + " first\n"),
	          std::string::npos)
		<< listing;
#endif
}

// --- ls: the colours (#224) ------------------------------------------------------

// EVERY EXPECTED STRING IN THIS SECTION WAS MEASURED against the GNU coreutils
// 9.11 on this machine, through an `od -c` differential over these very names
// and LS_COLORS values (`--color=always` into a pipe is deterministic; the tty
// cases went over a pty). The BSD side - CLICOLOR, CLICOLOR_FORCE, `-G` - was
// measured against `/bin/ls` and read from apple-oss-distributions/file_cmds.
//
// EVERY SCRIPT PINS ITS ENVIRONMENT: colour reads five variables off the
// shell, and a developer's session exports several of them, so each case
// starts by unsetting the lot and then sets only what it is about.

namespace {

// COLUMNS is pinned WIDE because the scratch directory's absolute paths run
// past 80 bytes, and a coloured name longer than the line earns ls.c's
// clear-to-eol - gls appends `\033[K` to these very operands at the default
// width, measured. The case about that sequence passes its own `-w`.
const std::string kPlainEnv =
	"unset LS_COLORS LSCOLORS CLICOLOR CLICOLOR_FORCE COLORTERM TERM; COLUMNS=500; ";

// The test's own copy of the URI escape (RFC 3986 unreserved plus the path's
// `/`), so the hyperlink expectations are computed rather than pasted.
[[nodiscard]] std::string uri_escaped(std::string_view text) {
	std::string out;
	for (const char c : text) {
		const unsigned char u = static_cast<unsigned char>(c);
		const bool safe = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
		                  (u >= '0' && u <= '9') || u == '~' || u == '-' || u == '.' ||
		                  u == '_' || u == '/';
		if (safe) {
			out.push_back(c);
		} else {
			char escaped[8];
			std::snprintf(escaped, sizeof escaped, "%%%02x", u);
			out.append(escaped);
		}
	}
	return out;
}

[[nodiscard]] std::string uri_open(const std::string& canonical_path) {
	char host[256] = {};
	if (::gethostname(host, sizeof host - 1) != 0)
		host[0] = '\0';
	return "\033]8;;file://" + uri_escaped(host) + uri_escaped(canonical_path) + "\033\\";
}

inline constexpr std::string_view kUriClose = "\033]8;;\033\\";

[[nodiscard]] std::string canonical(const std::string& path) {
	char resolved[4096];
	return ::realpath(path.c_str(), resolved) != nullptr ? std::string{resolved} : path;
}

} // namespace

TEST_F(LeshniciUtilitiesTest, LsColorIsOffUntilAskedAndAutoNeedsATerminal) {
	write_file("plain", "");
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	// Nothing asked: plain bytes into a pipe AND at a terminal.
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls " + data), "plain\nsub\n");
	EXPECT_EQ(capture_on_tty(kPlainEnv + "COLORTERM=1; ls -1 " + data), "plain\nsub\n");
	// `auto` is the terminal's: off into a pipe, on at the pty.
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color=auto " + data), "plain\nsub\n");
	const std::string tty = capture_on_tty(kPlainEnv + "COLORTERM=1; ls --color=auto -1 " + data);
	EXPECT_NE(tty.find("\033[01;34msub\033[0m"), std::string::npos) << tty;
	// A bare `--color` is `--color=always`, and it NEVER eats the next word -
	// `arg::optional`, the grammar #224 added for exactly this row.
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color -d " + data_file("sub")),
	          "\033[0m\033[01;34m" + data_file("sub") + "\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color " + data_file("plain")),
	          data_file("plain") + "\n");
	// The WHEN words are argmatch's: `n` is unambiguous BY VALUE (never, no,
	// none agree), `f` is force. A word nobody spells is the tree's usual 2.
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color=n -d " + data_file("sub")),
	          data_file("sub") + "\n");
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color=f -d " + data_file("sub")),
	          "\033[0m\033[01;34m" + data_file("sub") + "\033[0m\n");
	EXPECT_EQ(run("ls --color=bogus 2>/dev/null"), 2);
}

TEST_F(LeshniciUtilitiesTest, LsColorAlwaysWearsTheDefaultPaletteVerbatim) {
	// One of each colourable kind, in collation order. The palette is ls.c's
	// `color_indicator[]` - INDICES into the user's own terminal palette, the
	// owner instruction on #181 - and carries NO extension entries: file.tar
	// stays plain, which is gls's own answer with LS_COLORS unset.
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);
	write_file("exe.sh", "");
	ASSERT_EQ(::chmod(data_file("exe.sh").c_str(), 0755), 0);
	ASSERT_EQ(::mkfifo(data_file("fifo").c_str(), 0644), 0);
	write_file("file.tar", "");
	write_file("plain", "");
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);

	// A dangling symlink wears `ln`: the default palette leaves `or` unset, so
	// there is no orphan colour to fall to - measured, and surprising enough
	// that the LS_COLORS case below asserts the opposite under `or=`.
	EXPECT_EQ(capture(kPlainEnv + "COLORTERM=1; ls --color=always " + data),
	          "\033[0m\033[01;36mdangling\033[0m\n"
	          "\033[01;32mexe.sh\033[0m\n"
	          "\033[33mfifo\033[0m\n"
	          "file.tar\n"
	          "plain\n"
	          "\033[01;34msub\033[0m\n");
}

TEST_F(LeshniciUtilitiesTest, LsColorTheDefaultPaletteBelievesOnlyAKnownTerminal) {
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	// ls.c's known_term_type gate, on the DEFAULT palette only: no COLORTERM
	// and no believable TERM means no colour, `--color=always` or not.
	EXPECT_EQ(capture(kPlainEnv + "ls --color=always " + data), "sub\n");
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; ls --color=always " + data), "sub\n");
	// A TERM dircolors believes, or ANY non-empty COLORTERM, opens it.
	EXPECT_EQ(capture(kPlainEnv + "TERM=xterm-256color; ls --color=always " + data),
	          "\033[0m\033[01;34msub\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; COLORTERM=1; ls --color=always " + data),
	          "\033[0m\033[01;34msub\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; COLORTERM=; ls --color=always " + data), "sub\n");
	// LS_COLORS set bypasses the gate entirely: the user SAID what they want.
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; LS_COLORS='di=34'; ls --color=always " + data),
	          "\033[0m\033[34msub\033[0m\n");
}

TEST_F(LeshniciUtilitiesTest, LsReadsLsColorsVerbatim) {
	// Byte-order sort (#218's collation would seat UPPER.TAR by the session's
	// locale), so the expected LINES hold still whatever machine runs this.
	const scoped_locale c{"C"};
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	write_file("file.tar", "");
	write_file("UPPER.TAR", "");
	write_file("mixed.TaR", "");
	write_file("runme.tar", "");
	ASSERT_EQ(::chmod(data_file("runme.tar").c_str(), 0755), 0);

	// Two-letter keys and `*.ext` entries, case-insensitive by default...
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=35:*.tar=01;31:ex=01;32'; "
	                              "ls --color=always " + data),
	          "\033[0m\033[01;31mUPPER.TAR\033[0m\n"
	          "\033[01;31mfile.tar\033[0m\n"
	          "\033[01;31mmixed.TaR\033[0m\n"
	          "\033[01;32mrunme.tar\033[0m\n"
	          "\033[35msub\033[0m\n");
	// ... unless two CASES of one extension name different sequences: then each
	// matches its own case exactly and `mixed.TaR` matches neither - ls.c's
	// postprocess, measured.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='*.tar=01;31:*.TAR=01;33'; "
	                              "ls --color=always " + data_file("file.tar") + " " +
	                              data_file("UPPER.TAR") + " " + data_file("mixed.TaR")),
	          "\033[0m\033[01;33m" + data_file("UPPER.TAR") + "\033[0m\n" +
	              "\033[01;31m" + data_file("file.tar") + "\033[0m\n" +
	              data_file("mixed.TaR") + "\n");
	// The later of two definitions wins (ls.c prepends to its list)...
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='*.tar=01;31:*.tar=35'; ls --color=always " +
	                  data_file("file.tar")),
	          "\033[0m\033[35m" + data_file("file.tar") + "\033[0m\n");
	// ... `ex` beats the extension while coloured, and `ex=00` - is_colored's
	// "0"/"00" rule - hands the executable back to its extension entry.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='*.tar=01;31:ex=00'; ls --color=always " +
	                  data_file("runme.tar")),
	          "\033[0m\033[01;31m" + data_file("runme.tar") + "\033[0m\n");
	// The escape grammar reaches the extension text: `\x3d` is an `=` that does
	// not end it.
	write_file("x.c=x", "");
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='*.c\\x3dx=35'; ls --color=always " +
	                  data_file("x.c=x")),
	          "\033[0m\033[35m" + data_file("x.c=x") + "\033[0m\n");
	// An unrecognized prefix poisons the WHOLE variable - colour off, exit 0,
	// and quietly (the tree's junk-environment rule; gls warns on stderr).
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='zz=35:di=34'; ls --color=always -d " +
	                  data_file("sub")),
	          data_file("sub") + "\n");
	EXPECT_EQ(run(kPlainEnv + "LS_COLORS='zz=35:di=34'; ls --color=always " + data), 0);
}

TEST_F(LeshniciUtilitiesTest, LsColorLnTargetJudgesALinkByWhatItPointsAt) {
	write_file("exe.sh", "");
	ASSERT_EQ(::chmod(data_file("exe.sh").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("exe.sh", data_file("xlink").c_str()), 0);
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);

	// `ln=target`: the healthy link wears its target's `ex`, the dangling one
	// falls to `or` - and with `or` UNSET it wears NOTHING, gls's own answer.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ln=target:ex=01;32:or=40;31;01'; "
	                              "ls --color=always " + data),
	          "\033[0m\033[40;31;01mdangling\033[0m\n"
	          "\033[01;32mexe.sh\033[0m\n"
	          "\033[01;32mxlink\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ln=target:ex=01;32'; ls --color=always -d " +
	                  data_file("dangling")),
	          data_file("dangling") + "\n");
	// An ordinary `ln` with `or` set: the letter for the healthy, `or` for the
	// dangling.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ln=01;36:or=40;31;01:ex=01;32'; "
	                              "ls --color=always " + data_file("xlink") + " " +
	                              data_file("dangling")),
	          "\033[0m\033[40;31;01m" + data_file("dangling") + "\033[0m\n" +
	              "\033[01;36m" + data_file("xlink") + "\033[0m\n");
}

TEST_F(LeshniciUtilitiesTest, LsLongFormatColoursTheNameAndTheTargetSeparately) {
	write_file("plain", "");
	ASSERT_EQ(::symlink("plain", data_file("link").c_str()), 0);
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);

	// The name and the target wear their own sequences, the ` -> ` between them
	// wears none, and a dangling TARGET is what `mi` paints while the healthy
	// target of a plain file wears nothing (`fi` unset).
	const std::string listing = capture(
		kPlainEnv + "LS_COLORS='ln=01;36:mi=05;37;41:di=34'; ls --color=always -l " + data);
	EXPECT_NE(listing.find("\033[0m\033[01;36mdangling\033[0m -> "
	                       "\033[05;37;41mnosuch\033[0m\n"),
	          std::string::npos)
		<< listing;
	EXPECT_NE(listing.find("\033[01;36mlink\033[0m -> plain\n"), std::string::npos) << listing;
	// `ln=target` in the long format: both halves wear the target's colour.
	write_file("exe.sh", "");
	ASSERT_EQ(::chmod(data_file("exe.sh").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("exe.sh", data_file("xlink").c_str()), 0);
	const std::string exe_link = capture(
		kPlainEnv + "LS_COLORS='ln=target:ex=01;32'; ls --color=always -l " + data_file("xlink"));
	EXPECT_NE(exe_link.find("\033[0m\033[01;32m" + data_file("xlink") + "\033[0m -> "
	                        "\033[01;32mexe.sh\033[0m\n"),
	          std::string::npos)
		<< exe_link;
}

TEST_F(LeshniciUtilitiesTest, LsColourEmissionHonoursTheSequenceOverrides) {
	write_file("plain", "");
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	const std::string operands = " -d " + data_file("plain") + " " + data_file("sub");

	// `rs` replaces the reset everywhere it is written - the first-use prep and
	// the per-name end alike.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34:rs=00;38'; ls --color=always" + operands),
	          data_file("plain") + "\n\033[00;38m\033[34m" + data_file("sub") +
	              "\033[00;38m\n");
	// `ec` replaces the whole lc+rs+rc assembly.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34:ec=\\e[999m'; ls --color=always" + operands),
	          data_file("plain") + "\n\033[999m\033[34m" + data_file("sub") + "\033[999m\n");
	// A custom `lc` reaches every sequence AND earns the exit restore - the one
	// place ls.c writes lc+rc at the end, skipped when the pair is the default.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34:lc=\\e[XX'; ls --color=always" + operands),
	          data_file("plain") + "\n\033[XX0m\033[XX34m" + data_file("sub") +
	              "\033[XX0m\n\033[XXm");
	// `no` paints the non-name text: the whole entry rides in it, and a name's
	// own sequence resets it first (`\033[m`, lc+rc bare).
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='no=36:di=34'; ls --color=always" + operands),
	          "\033[0m\033[36m" + data_file("plain") + "\033[0m\n\033[36m\033[m\033[34m" +
	              data_file("sub") + "\033[0m\n");
}

TEST_F(LeshniciUtilitiesTest, LsColourWrapsAfterQuotingAndClearsALineItMayOverflow) {
	write_file("exe.sh", "");
	ASSERT_EQ(::chmod(data_file("exe.sh").c_str(), 0755), 0);
	// Colour wraps the QUOTED name - quotes inside the sequence - and after
	// measurement, so the solver's widths never see an escape by construction.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ex=01;32'; "
	                              "ls --color=always --quoting-style=shell-always " + data),
	          "\033[0m\033[01;32m'exe.sh'\033[0m\n");
	// The clear-to-eol rides on a coloured name that MIGHT wrap - ls.c's byte
	// arithmetic, kept - and an uncoloured one never earns it.
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ln=01;36'; ls --color=always -w 4 " +
	                  data_file("dangling")),
	          "\033[0m\033[01;36m" + data_file("dangling") + "\033[0m\033[K\n");
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='ln=01;36:ex=01;32'; ls --color=always -w 4 " +
	                  data),
	          "\033[0m\033[01;36mdangling\033[0m\033[K\n\033[01;32m"
	          "exe.sh\033[0m\033[K\n");
}

TEST_F(LeshniciUtilitiesTest, LsZeroTurnsColourOffAndALaterColorTakesItBack) {
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	// ZERO_OPTION writes `print_with_color = false` - a fifth companion, and an
	// ordinary store: the later word wins in either order, measured.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34'; ls --color=always --zero -d " +
	                  data_file("sub")),
	          data_file("sub") + std::string(1, '\0'));
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34'; ls --zero --color=always -d " +
	                  data_file("sub")),
	          "\033[0m\033[34m" + data_file("sub") + "\033[0m" + std::string(1, '\0'));
}

TEST_F(LeshniciUtilitiesTest, LsCliColorSpeaksOnlyWhereNoOptionDid) {
	write_file("plain", "");
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	const std::string colored = "\033[0m\033[34m" + data_file("sub") + "\033[0m\n";
	const std::string plain = data_file("sub") + "\n";
	const std::string list = "LS_COLORS='di=34'; ls -d " + data_file("sub");

	// CLICOLOR alone: a terminal fact - on at the pty, off into a pipe. Both
	// flavours honour it (owner decision on #181); the semantics are
	// /bin/ls's, measured: `CLICOLOR && (isatty || CLICOLOR_FORCE)`.
	EXPECT_EQ(capture(kPlainEnv + "CLICOLOR=1; " + list), plain);
	const std::string tty =
		capture_on_tty(kPlainEnv + "CLICOLOR=1; LS_COLORS='di=34'; ls -1 " + data);
	EXPECT_NE(tty.find("\033[34msub\033[0m"), std::string::npos) << tty;
	// CLICOLOR_FORCE lifts the terminal requirement - with CLICOLOR there to
	// lift; alone it does nothing, exactly as /bin/ls answers.
	EXPECT_EQ(capture(kPlainEnv + "CLICOLOR=1; CLICOLOR_FORCE=1; " + list), colored);
	EXPECT_EQ(capture(kPlainEnv + "CLICOLOR_FORCE=1; " + list), plain);
	// An explicit WHEN - either direction - shuts the environment out.
	EXPECT_EQ(capture(kPlainEnv + "CLICOLOR=1; CLICOLOR_FORCE=1; LS_COLORS='di=34'; "
	                              "ls --color=never -d " + data_file("sub")),
	          plain);
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=34'; ls --color=always -d " +
	                  data_file("sub")),
	          colored);
}

TEST(LeshniciUtilitiesColor, BothDashGFlavoursAreCompiledIntoThisBinary) {
	using lesh::leshnici::coreutils::probe_ls_g;
	// The flavour rule, exercised on the SPEC itself: both tables are
	// instantiated by ls.cpp whatever kGFlavor the build chose, and each parses
	// `-G` as its own system does.
	char name[] = "ls", dash_g[] = "-G";
	char* argv[] = {name, dash_g, nullptr};
	const auto gnu = probe_ls_g<g_flavor::gnu>(argv);
	EXPECT_TRUE(gnu.ok);
	EXPECT_TRUE(gnu.no_group) << "GNU's -G drops the group column";
	EXPECT_FALSE(gnu.color_auto);
	EXPECT_NE(gnu.usage.find("GNU flavour"), std::string::npos) << gnu.usage;

	const auto bsd = probe_ls_g<g_flavor::bsd>(argv);
	EXPECT_TRUE(bsd.ok);
	EXPECT_FALSE(bsd.no_group) << "BSD's -G leaves the group column alone";
	EXPECT_TRUE(bsd.color_auto) << "BSD's -G is --color=auto";
	EXPECT_NE(bsd.usage.find("BSD flavour"), std::string::npos) << bsd.usage;

	// `--no-group` stays reachable in BOTH flavours - the bsd build still needs
	// the column droppable by some spelling.
	char no_group[] = "--no-group";
	char* long_argv[] = {name, no_group, nullptr};
	EXPECT_TRUE(probe_ls_g<g_flavor::bsd>(long_argv).no_group);
	EXPECT_TRUE(probe_ls_g<g_flavor::gnu>(long_argv).no_group);
}

TEST_F(LeshniciUtilitiesTest, LsDashGActsAsTheBuiltFlavour) {
	write_file("plain", "");
	// The end-to-end half of the flavour rule, like the quoting default's: the
	// binary behaves as the flavour it was built with, and the probe above
	// holds the other side.
	if (kGFlavor == g_flavor::bsd) {
		// Colour at the terminal, nothing into a pipe, group column untouched.
		const std::string tty =
			capture_on_tty(kPlainEnv + "LS_COLORS='fi=32'; ls -G -1 " + data);
		EXPECT_NE(tty.find("\033[32mplain\033[0m"), std::string::npos) << tty;
		EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='fi=32'; ls -G " + data), "plain\n");
		EXPECT_EQ(capture("ls -lG " + data), capture("ls -l " + data));
		EXPECT_NE(capture("ls -l --no-group " + data), capture("ls -l " + data));
	} else {
		EXPECT_EQ(capture("ls -lG " + data), capture("ls -l --no-group " + data));
		const std::string tty =
			capture_on_tty(kPlainEnv + "LS_COLORS='fi=32'; ls -G -1 " + data);
		EXPECT_EQ(tty.find("\033[32m"), std::string::npos) << tty;
	}
}

TEST_F(LeshniciUtilitiesTest, LsHyperlinkWrapsEachNameInAFileUri) {
	// The `cd` below is a chdir of this process into a directory TearDown removes
	// (#257).
	const lesh::testing::working_directory_guard restore;
	write_file("plain", "");
	write_file("sp ace%", "");
	ASSERT_EQ(::symlink("plain", data_file("link").c_str()), 0);
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);

	// OSC 8, `file://`, the host's name, minimal %-escaping - and the URI names
	// the file's CANONICAL path while the printed text stays the operand.
	EXPECT_EQ(capture(kPlainEnv + "ls --hyperlink=always " + data_file("plain")),
	          uri_open(canonical(data_file("plain"))) + data_file("plain") +
	              std::string{kUriClose} + "\n");
	// A symlink's URI resolves THROUGH it - CAN_MISSING: the healthy link to
	// its target, the dangling one to the name its target would have. Measured.
	EXPECT_EQ(capture(kPlainEnv + "ls --hyperlink=always " + data_file("link")),
	          uri_open(canonical(data_file("plain"))) + data_file("link") +
	              std::string{kUriClose} + "\n");
	EXPECT_EQ(capture(kPlainEnv + "ls --hyperlink=always " + data_file("dangling")),
	          uri_open(canonical(data) + "/nosuch") + data_file("dangling") +
	              std::string{kUriClose} + "\n");
	// The escape set is RFC 3986's unreserved and nothing else: the space and
	// the `%` escape, `~ - . _` and the alphanumerics stay.
	EXPECT_EQ(capture(kPlainEnv + "cd " + data + "; ls --hyperlink=always 'sp ace%'"),
	          uri_open(canonical(data) + "/sp ace%") + "sp ace%" + std::string{kUriClose} +
	              "\n");
	// The same WHEN grammar as --color: `auto` is the terminal's, bare is
	// always, and it needs no colour to be on.
	EXPECT_EQ(capture(kPlainEnv + "ls --hyperlink=auto " + data_file("plain")),
	          data_file("plain") + "\n");
	EXPECT_EQ(capture(kPlainEnv + "ls --hyperlink " + data_file("plain")),
	          uri_open(canonical(data_file("plain"))) + data_file("plain") +
	              std::string{kUriClose} + "\n");
}

// --- ls: the BSD/macOS layer (#225) ------------------------------------------
//
// The reference here is the OTHER ls: apple file_cmds' ls.c/print.c read at
// main, and `/bin/ls` on this machine measured through `od -c` differentials
// over these very fixtures - per COLUMN and per sub-line shape, never whole
// rows, because /bin/ls's long row differs from this lister's in the widths
// and the date format. What was compared byte for byte: the `-@` lines (TAB,
// name, TAB, size, SPACE, newline - identical), the 11th mode column's
// characters and precedence (`@` beats `+`, the sandbox's provenance-stamped
// files demonstrating it on every row), and the ` %d: ` frame `-e` shares with
// printacl. gls has no LSCOLORS, no `-@`, no `-e` - there is no GNU
// differential to run for any of this.
//
// THE SANDBOX THIS SUITE DEVELOPS IN STAMPS `com.apple.provenance` ON EVERY
// FILE IT CREATES and refuses `removexattr` quietly, so no test here may
// assert that a file it wrote has NO xattrs - the cases that need an unmarked
// entry probe the fixture first and skip, exactly as the ACL cases skip where
// the filesystem refuses `chmod +a`.

namespace {

[[nodiscard]] bool test_set_xattr(const std::string& path, const char* name,
                                  std::string_view value) {
#if defined(__APPLE__)
	return ::setxattr(path.c_str(), name, value.data(), value.size(), 0, 0) == 0;
#else
	return ::setxattr(path.c_str(), name, value.data(), value.size(), 0) == 0;
#endif
}

[[nodiscard]] bool test_has_xattrs(const std::string& path) {
#if defined(__APPLE__)
	return ::listxattr(path.c_str(), nullptr, 0, XATTR_NOFOLLOW) > 0;
#else
	return ::llistxattr(path.c_str(), nullptr, 0) > 0;
#endif
}

// The row a listing gave one name, so a case can read a single column of it
// without asserting the widths of its neighbours.
[[nodiscard]] std::string row_of(const std::string& listing, const std::string& name) {
	const std::size_t at = listing.find(name);
	if (at == std::string::npos)
		return {};
	const std::size_t start = listing.rfind('\n', at);
	const std::size_t line = start == std::string::npos ? 0 : start + 1;
	return listing.substr(line, listing.find('\n', at) - line);
}

} // namespace

TEST_F(LeshniciUtilitiesTest, LsLongFormatMarksXattrsInTheEleventhModeColumn) {
	write_file("marked", "x");
	if (!test_set_xattr(data_file("marked"), "com.example.mark", "v"))
		GTEST_SKIP() << "the filesystem refuses setxattr";

	// The 11th column is `@`, file_cmds' marker, attached to the mode cell.
	const std::string row = row_of(capture("ls -l " + data_file("marked")), "marked");
	ASSERT_GE(row.size(), 11u) << row;
	EXPECT_EQ(row[10], '@') << row;

	// FLAVOUR-INDEPENDENT: the fact is the filesystem's, whatever `-G` means in
	// this build - both spec tables carry `-@` and `-e`, asserted by the probe
	// case below - and the marker needs no flag at all: `-l` alone shows it.

	// The PLAIN path never pays for the answer and never shows it: no marker,
	// no sub-lines, one name.
	EXPECT_EQ(capture("ls " + data_file("marked")), data_file("marked") + "\n");

	// The block rule is GNU's any_has_acl shape (argued in print_long): an
	// unmarked row in a marked block wears the pad space so the link counts
	// still line up. Only assertable where this environment actually produced
	// an unmarked entry - see the section comment.
	write_file("plain", "x");
	if (!test_has_xattrs(data_file("plain"))) {
		const std::string both = capture("ls -l " + data);
		const std::string plain_row = row_of(both, "plain");
		ASSERT_GE(plain_row.size(), 12u) << plain_row;
		EXPECT_EQ(plain_row[10], ' ') << plain_row;
		EXPECT_NE(plain_row[11], ' ') << plain_row;
	}
}

TEST_F(LeshniciUtilitiesTest, LsMinusAtListsEachAttributeUnderItsRow) {
	write_file("attr", "12345");
	if (!test_set_xattr(data_file("attr"), "com.example.one", "abc") ||
	    !test_set_xattr(data_file("attr"), "com.example.two", "abcdef"))
		GTEST_SKIP() << "the filesystem refuses setxattr";

	// printxattr's shape, measured byte for byte against `/bin/ls -l@`: TAB,
	// the name, TAB, the size right-aligned to the block's SIZE column (one
	// digit here - the file is five bytes), printsize's trailing space, the
	// newline. The environment may add lines of its own (provenance); the two
	// asserted lines carry the whole shape.
	const std::string listing = capture("ls -l@ " + data_file("attr"));
	EXPECT_NE(listing.find("\tcom.example.one\t3 \n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("\tcom.example.two\t6 \n"), std::string::npos) << listing;

	// `-@` without `-l` changes nothing - f_xattr lives inside printlong.
	EXPECT_EQ(capture("ls -@ " + data_file("attr")), data_file("attr") + "\n");
}

#if defined(__APPLE__)
TEST_F(LeshniciUtilitiesTest, LsMinusEListsTheAclUnderItsRowAndTheModeMarksIt) {
	write_file("guarded", "x");
	// The ACL the way a person makes one; the fixture skips where the
	// filesystem refuses (a CI tmpfs, an NFS mount). Not `delete`, which kept
	// the fixture from removing its folder.
	if (std::system(("/bin/chmod +a 'everyone deny chown' " + data_file("guarded")).c_str()) !=
	    0)
		GTEST_SKIP() << "the filesystem refuses chmod +a";

	// The marker: `+` where the ACL is the only fact, `@` where xattrs beat it
	// - file_cmds' precedence, from display()'s `if (xattr_size > 0)` before
	// `else if (np->acl)`. This sandbox stamps provenance on every file, so
	// which branch runs is the environment's choice; both are the ticket's.
	const std::string row = row_of(capture("ls -l " + data_file("guarded")), "guarded");
	ASSERT_GE(row.size(), 11u) << row;
	EXPECT_EQ(row[10], test_has_xattrs(data_file("guarded")) ? '@' : '+') << row;

	// `-e`: the ACL under the row in printacl's ` index: ` frame, the entry
	// text acl_to_text's colon form. `everyone` is gid 12 on every macOS.
	const std::string listing = capture("ls -le " + data_file("guarded"));
	EXPECT_NE(listing.find("\n 0: group:"), std::string::npos) << listing;
	EXPECT_NE(listing.find(":everyone:12:deny:chown\n"), std::string::npos) << listing;

	// And without `-l`, nothing - f_acl lives inside printlong too.
	EXPECT_EQ(capture("ls -e " + data_file("guarded")), data_file("guarded") + "\n");
}
#endif

TEST(LeshniciUtilitiesColor, BothFlavoursCarryTheBsdFactLetters) {
	using lesh::leshnici::coreutils::probe_ls_g;
	// Flavour-independence at the spec level: `-@` and `-e` parse in BOTH
	// tables - the facts are the filesystem's, only DEFAULTS follow kGFlavor.
	char name[] = "ls", at[] = "-@", e[] = "-e";
	char* argv[] = {name, at, e, nullptr};
	const auto gnu = probe_ls_g<g_flavor::gnu>(argv);
	EXPECT_TRUE(gnu.ok);
	EXPECT_NE(gnu.usage.find("extended attribute"), std::string::npos) << gnu.usage;
	const auto bsd = probe_ls_g<g_flavor::bsd>(argv);
	EXPECT_TRUE(bsd.ok);
	EXPECT_NE(bsd.usage.find("extended attribute"), std::string::npos) << bsd.usage;
}

TEST_F(LeshniciUtilitiesTest, LsColorsReadsLscolorsPairsIntoTheSamePalette) {
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	write_file("exe.sh", "");
	ASSERT_EQ(::chmod(data_file("exe.sh").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("nosuch", data_file("dangling").c_str()), 0);
	const std::string dir = " -d " + data_file("sub");

	// `E` is bold `e`: position 1 is the directory, and the SGR stays
	// index-relative - `1;34`, never a hex value (parsecolors' a-h are the
	// terminal's own palette slots, like #224's defaults).
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=Ex; ls --color=always" + dir),
	          "\033[0m\033[1;34m" + data_file("sub") + "\033[0m\n");
	// A short string falls back PER POSITION to print.c's defcolors: `Ex` says
	// nothing about position 2, so a symlink wears `fx` - magenta - and a
	// DANGLING one too: BSD has no orphan slot, colortype paints every
	// S_IFLNK the same, and `or` unset keeps color_of there.
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=Ex; ls --color=always " + data_file("dangling")),
	          "\033[0m\033[35m" + data_file("dangling") + "\033[0m\n");
	// Position 5 is the executable; `C` is bold `c`.
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=xxxxxxxxCx; ls --color=always " +
	                  data_file("exe.sh")),
	          "\033[0m\033[1;32m" + data_file("exe.sh") + "\033[0m\n");
	// The legacy digits 0-7 still name their index - parsecolors honours them
	// (with a warnx this shell drops, like every environment diagnostic here).
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=4x; ls --color=always" + dir),
	          "\033[0m\033[34m" + data_file("sub") + "\033[0m\n");
	// `x` is the terminal's default and JUNK reads as `x`, per position - the
	// forgiving recovery, nothing like LS_COLORS' poisoned-variable rule.
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=xx; ls --color=always" + dir),
	          data_file("sub") + "\n");
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=zx; ls --color=always" + dir),
	          data_file("sub") + "\n");
	// A file has NO position in the BSD model, and the GNU defaults do not
	// leak through: plain stays plain under any LSCOLORS.
	write_file("plain", "");
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=Ex; ls --color=always " + data_file("plain")),
	          data_file("plain") + "\n");
	// LSCOLORS set bypasses the COLORTERM/TERM gate exactly as LS_COLORS does:
	// the user SAID what they want, on a dumb TERM as anywhere. Set-EMPTY
	// falls through to the gate, the same set-vs-unset line LS_COLORS draws.
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; LSCOLORS=Ex; ls --color=always" + dir),
	          "\033[0m\033[1;34m" + data_file("sub") + "\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "TERM=dumb; LSCOLORS=; ls --color=always" + dir),
	          data_file("sub") + "\n");
}

TEST_F(LeshniciUtilitiesTest, LsColorsPrecedenceLsColorsWinsOverLscolors) {
	ASSERT_EQ(::mkdir(data_file("sub").c_str(), 0755), 0);
	const std::string dir = " -d " + data_file("sub");

	// The owner decision on #181, into a pipe: LS_COLORS set wins, even where
	// LSCOLORS is set beside it; alone, LSCOLORS answers.
	EXPECT_EQ(capture(kPlainEnv + "LS_COLORS='di=35'; LSCOLORS=Ex; ls --color=always" + dir),
	          "\033[0m\033[35m" + data_file("sub") + "\033[0m\n");
	EXPECT_EQ(capture(kPlainEnv + "LSCOLORS=Ex; ls --color=always" + dir),
	          "\033[0m\033[1;34m" + data_file("sub") + "\033[0m\n");

	// And ON A PTY, through CLICOLOR - the road a Mac user's environment
	// actually travels: LSCOLORS colours the terminal, and LS_COLORS set
	// beside it still wins.
	const std::string lscolors_tty =
		capture_on_tty(kPlainEnv + "CLICOLOR=1; LSCOLORS=Ex; ls -1 " + data);
	EXPECT_NE(lscolors_tty.find("\033[1;34msub\033[0m"), std::string::npos) << lscolors_tty;
	const std::string both_tty = capture_on_tty(
		kPlainEnv + "CLICOLOR=1; LSCOLORS=Ex; LS_COLORS='di=35'; ls -1 " + data);
	EXPECT_NE(both_tty.find("\033[35msub\033[0m"), std::string::npos) << both_tty;
}

// ===========================================================================
// `tail -f` (#179)
// ===========================================================================
//
// THE WAIT IS THE TEST'S HANDLE. Every interval the follow loop sleeps goes
// through `cooperation::await_deadline`, so a scripted host that runs the NEXT
// STEP of the test instead of sleeping turns a timing-dependent utility into a
// deterministic one: look, step, look, step - and when the steps run out the
// host raises SIGINT exactly as a caught Ctrl-C would, and the loop answers 130.
// The real sleep is asserted separately, once, with the no-op host (script mode).

namespace {

class scripted_cooperation final : public cooperation {
public:
	shell_state* state = nullptr;
	std::vector<std::function<void()>> steps;
	std::size_t taken = 0;
	std::vector<int> intervals;
	// The descriptors each wait could have been ended by (#217).
	std::vector<std::vector<int>> woken_by;

	void on_command_boundary() noexcept override {}
	pid_t wait_child(pid_t pid, int flags, int* status) noexcept override {
		return ::waitpid(pid, status, flags);
	}
	void await_readable(int) noexcept override {}
	void await_deadline(int ms, std::span<const int> wake_on) noexcept override {
		intervals.push_back(ms);
		woken_by.emplace_back(wake_on.begin(), wake_on.end());
		if (taken < steps.size()) {
			steps[taken++]();
			return;
		}
		// THE SCRIPTED Ctrl-C: the flags the handler writes.
		state->signals().note_pending(SIGINT);
		lesh::runtime::g_utility_ended = SIGINT;
	}
};

struct followed_run {
	std::string out;
	std::string err;
	int status = -1;
};

class LeshniciUtilitiesFollowTest : public LeshniciUtilitiesTest {
protected:
	scripted_cooperation host;
	// THE POLLING LOOP, forced (#217): every `tail -` in a followed source gets
	// coreutils' hidden `---disable-inotify`. See LeshniciUtilitiesFollowBothTest.
	bool polling = false;

	// Nothing is caught when a case starts. An earlier suite's guard puts a
	// disposition back behind the shell's back, and its bit stays in g_caught -
	// for which a polling follow has a descriptor to wait on (#472).
	uint64_t caught_before = 0;

	void SetUp() override {
		LeshniciUtilitiesTest::SetUp();
		caught_before = std::exchange(g_caught, 0);
		host.state = &state;
		state.set_cooperation(host);
	}

	void TearDown() override {
		g_caught = caught_before;
		state.set_cooperation(noop_cooperation());
		int signo = 0;
		while (state.signals().take_pending(signo)) {
		}
	}

	[[nodiscard]] static std::string slurp(const std::string& path) {
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}

	// The executor prefixes a builtin's diagnostic with where in the input it
	// ran (`lesh:1:3: `); what is asserted here is the utility's own words.
	[[nodiscard]] static std::string without_locations(const std::string& text) {
		std::string kept;
		std::size_t at = 0;
		while (at < text.size()) {
			std::size_t end = text.find('\n', at);
			end = end == std::string::npos ? text.size() : end + 1;
			std::string_view line{text.data() + at, end - at};
			if (line.starts_with("lesh:")) {
				const std::size_t words = line.find(": ");
				if (words != std::string_view::npos)
					line.remove_prefix(words + 2);
			}
			kept.append(line);
			at = end;
		}
		return kept;
	}

	followed_run follow(std::string src) {
		const std::string out = scratch.file("follow_out.txt");
		const std::string err = scratch.file("follow_err.txt");
		if (polling)
			for (std::size_t at = 0; (at = src.find("tail -", at)) != std::string::npos;
			     at += 5)
				src.insert(at + 5, "---disable-inotify ");
		followed_run result;
		result.status = run("{ " + src + "; } >" + out + " 2>" + err);
		result.out = slurp(out);
		result.err = without_locations(slurp(err));
		std::remove(out.c_str());
		std::remove(err.c_str());
		return result;
	}

	void append(std::string_view name, std::string_view text) {
		std::ofstream out{data_file(name), std::ios::binary | std::ios::app};
		out << text;
	}
};

// THE SAME BEHAVIOUR ON BOTH BACKENDS (#217). The watch decides when a look
// happens and never what a look is, so every case here runs twice - on the
// kqueue/inotify watch and on the polling loop `---disable-inotify` forces - and
// must say the same thing both times. The scripted host stands in for the wait
// either way: a step that appends is the event the watch would have woken for.
class LeshniciUtilitiesFollowBothTest : public LeshniciUtilitiesFollowTest,
                                        public ::testing::WithParamInterface<bool> {
protected:
	void SetUp() override {
		LeshniciUtilitiesFollowTest::SetUp();
		polling = GetParam();
	}
};

} // namespace

INSTANTIATE_TEST_SUITE_P(, LeshniciUtilitiesFollowBothTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
	                         return std::string{info.param ? "polling" : "watch"};
                         });

TEST_P(LeshniciUtilitiesFollowBothTest, FollowWritesWhatIsAppendedAndCtrlCEndsItWith130) {
	write_file("f", "a\nb\n");
	host.steps = {[&] { append("f", "c\n"); }, [&] { append("f", "d\n"); }};
	const followed_run r = follow("tail -f -s 0.25 " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\nc\nd\n");
	EXPECT_EQ(r.status, 130) << "the interrupt ends a follow with 128+SIGINT";
	EXPECT_EQ(r.err, "");
	ASSERT_FALSE(host.intervals.empty());
	if (polling) {
		// The interval reached the seam in milliseconds, and nothing else did.
		EXPECT_EQ(host.intervals.front(), 250);
		EXPECT_TRUE(host.woken_by.front().empty());
	} else {
		// WATCHED: no deadline at all, and the wait is on the watch alone - `-s`
		// has nothing left to time when there is no `--pid`.
		EXPECT_EQ(host.intervals.front(), -1);
		ASSERT_EQ(host.woken_by.front().size(), 1u);
		EXPECT_GE(host.woken_by.front().front(), 0);
	}
}

TEST_F(LeshniciUtilitiesFollowTest, TheDefaultIntervalIsOneSecond) {
	write_file("f", "a\n");
	(void)follow("tail ---disable-inotify -f " + data_file("f"));
	ASSERT_EQ(host.intervals.size(), 1u);
	EXPECT_EQ(host.intervals.front(), 1000);
}

TEST_P(LeshniciUtilitiesFollowBothTest, ATrapOnIntRunsAfterTheFollowReturns130) {
	const lesh::testing::interactive_disposition_guard signals;
	write_file("f", "a\n");
	const followed_run r =
		follow("trap 'echo trapped' INT; tail -f " + data_file("f") + "; echo st=$?");
	EXPECT_EQ(r.out, "a\ntrapped\nst=130\n");
}

TEST_P(LeshniciUtilitiesFollowBothTest, ATruncatedFileIsReportedAndWrittenFromItsStart) {
	write_file("f", "a\nb\n");
	host.steps = {[&] { write_file("f", "x\n"); }};
	const followed_run r = follow("tail -f " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\nx\n");
	EXPECT_EQ(r.err, "tail: " + data_file("f") + ": file truncated\n");
}

TEST_P(LeshniciUtilitiesFollowBothTest, MinusNZeroFollowsFromTheEndAndPlusCFromItsByte) {
	write_file("f", "a\nb\n");
	host.steps = {[&] { append("f", "c\n"); }};
	EXPECT_EQ(follow("tail -n 0 -f " + data_file("f")).out, "c\n")
		<< "nothing that was already there, only what is appended";
	write_file("f", "a\nb\n");
	host.taken = 0;
	EXPECT_EQ(follow("tail -c +2 -f " + data_file("f")).out, "\nb\nc\n");
}

TEST_F(LeshniciUtilitiesFollowTest, TheObsoleteFormTakesAnFSuffix) {
	std::string five;
	for (int i = 1; i <= 5; ++i)
		five += std::to_string(i) + "\n";
	write_file("five", five);
	host.steps = {[&] { append("five", "6\n"); }};
	const followed_run r = follow("tail -2f " + data_file("five"));
	EXPECT_EQ(r.out, "4\n5\n6\n");
	EXPECT_EQ(r.status, 130);
	// `head` has no follow, so the same word is still the illegal option `-f`.
	EXPECT_EQ(run("head -2f " + data_file("five") + " 2>/dev/null"), 2);
}

TEST_P(LeshniciUtilitiesFollowBothTest, AHeaderIsWrittenWhenTheGrowingFileChanges) {
	write_file("f", "1\n");
	write_file("g", "2\n");
	host.steps = {[&] { append("f", "f2\n"); }, [&] { append("g", "g2\n"); },
	              [&] { append("g", "g3\n"); }};
	const std::string f = data_file("f");
	const std::string g = data_file("g");
	EXPECT_EQ(follow("tail -f " + f + " " + g).out,
	          "==> " + f + " <==\n1\n\n==> " + g + " <==\n2\n\n==> " + f + " <==\nf2\n\n==> " + g +
	              " <==\ng2\ng3\n")
		<< "coreutils writes a header only when the file being written changes";
}

TEST_P(LeshniciUtilitiesFollowBothTest, ByDescriptorTheRenamedFileIsStillFollowed) {
	write_file("f", "a\n");
	host.steps = {[&] {
		ASSERT_EQ(::rename(data_file("f").c_str(), data_file("g").c_str()), 0);
		append("g", "b\n");
	}};
	const followed_run r = follow("tail -f " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\n");
	EXPECT_EQ(r.err, "");
}

TEST_P(LeshniciUtilitiesFollowBothTest, ByNameWithoutRetryARenameEndsTheFollow) {
	write_file("f", "a\n");
	host.steps = {[&] { ASSERT_EQ(::rename(data_file("f").c_str(), data_file("g").c_str()), 0); }};
	const followed_run r = follow("tail --follow=name --max-unchanged-stats=0 " + data_file("f"));
	EXPECT_EQ(r.out, "a\n");
	EXPECT_EQ(r.status, 1) << "coreutils' \"no files remaining\" is a failure";
	EXPECT_EQ(r.err, "tail: '" + data_file("f") +
	                     "' has become inaccessible: No such file or directory\n"
	                     "tail: no files remaining\n");
}

TEST_P(LeshniciUtilitiesFollowBothTest, CapitalFRetriesARenamedNameAndFollowsTheFileThatReappears) {
	write_file("f", "a\nb\n");
	host.steps = {
		[&] { ASSERT_EQ(::rename(data_file("f").c_str(), data_file("g").c_str()), 0); },
		[&] { write_file("f", "new\n"); },
		[] {},
	};
	const std::string f = data_file("f");
	const followed_run r = follow("tail -F --max-unchanged-stats=0 " + f);
	EXPECT_EQ(r.out, "a\nb\nnew\n");
	EXPECT_EQ(r.status, 130);
	EXPECT_EQ(r.err, "tail: '" + f + "' has become inaccessible: No such file or directory\n"
	                 "tail: '" + f + "' has appeared;  following new file\n");
}

TEST_P(LeshniciUtilitiesFollowBothTest, CapitalFFollowsANameReplacedByAnotherFile) {
	write_file("f", "a\n");
	host.steps = {[&] {
		write_file("g", "z\n");
		ASSERT_EQ(::rename(data_file("g").c_str(), data_file("f").c_str()), 0);
	}, [] {}};
	const std::string f = data_file("f");
	const followed_run r = follow("tail -F --max-unchanged-stats=0 " + f);
	EXPECT_EQ(r.out, "a\nz\n");
	EXPECT_EQ(r.err, "tail: '" + f + "' has been replaced;  following new file\n");
}

TEST_P(LeshniciUtilitiesFollowBothTest, CapitalFWaitsForAFileThatDoesNotExistYet) {
	const std::string f = data_file("later");
	host.steps = {[&] { write_file("later", "hi\n"); }, [] {}};
	const followed_run r = follow("tail -F " + f);
	EXPECT_EQ(r.out, "hi\n");
	EXPECT_EQ(r.status, 130);
	EXPECT_EQ(r.err, "tail: " + f + ": No such file or directory\n"
	                 "tail: '" + f + "' has appeared;  following new file\n");
}

TEST_F(LeshniciUtilitiesFollowTest, MaxUnchangedStatsIsHowManyQuietLooksBeforeTheNameIsReopened) {
	// The rename happens at the first wait and is noticed only by a reopen, so
	// the number of waits before "no files remaining" IS the setting - and one
	// at least, since the rename needs a wait to happen in.
	for (const int n : {0, 1, 4}) {
		write_file("f", "a\n");
		host.taken = 0;
		host.intervals.clear();
		host.steps = {[&] { ASSERT_EQ(::rename(data_file("f").c_str(), data_file("g").c_str()), 0); }};
		for (int quiet = 0; quiet < 8; ++quiet)
			host.steps.emplace_back([] {});  // looks that find nothing, not a Ctrl-C
		// POLLING: counting quiet looks is the polling loop's (see
		// TheWatchReopensANameAtItsEventAndRechecksAfterIntervalTimesN).
		const followed_run r = follow("tail ---disable-inotify --follow=name --max-unchanged-stats=" +
		                              std::to_string(n) + " " + data_file("f"));
		EXPECT_EQ(r.status, 1) << n;
		EXPECT_EQ(host.intervals.size(), static_cast<std::size_t>(n < 1 ? 1 : n)) << n;
	}
}

TEST_P(LeshniciUtilitiesFollowBothTest, PidEndsTheFollowOnceTheWriterIsGoneEvenAsAZombie) {
	// THE SHELL'S OWN CHILD, LEFT UNREAPED, because that is what `cmd & tail -f
	// --pid=$!` names in lesh: a finished background job is a zombie until
	// `wait`, and `kill(pid, 0)` says a zombie exists. The follow must end
	// anyway - and must not have reaped it.
	write_file("f", "a\n");
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		::pause();
		::_exit(7);
	}
	host.steps = {[&] { append("f", "b\n"); },
	              [&] {
		              (void)::kill(child, SIGKILL);
		              // Until it IS a zombie - SIGKILL is asynchronous - and without
		              // reaping it, which is the state under test.
		              siginfo_t info{};
		              (void)::waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOWAIT);
	              }};
	const followed_run r = follow("tail -f --pid=" + std::to_string(child) + " " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\n");
	EXPECT_EQ(r.status, 0) << "the writer going away is the ordinary end";
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child) << "the follow reaped a child it had no claim on";
	EXPECT_TRUE(WIFSIGNALED(status));
}

TEST_P(LeshniciUtilitiesFollowBothTest, InAScriptTheFollowSleepsForRealAndEndsViaPid) {
	// SCRIPT MODE: the no-op host, whose wait is `poll(nullptr, 0, ms)`. A writer
	// that lives ~150 ms and an interval of 20 ms: the follow sleeps, notices, and
	// returns 0 - without a test step anywhere.
	state.set_cooperation(noop_cooperation());
	write_file("f", "a\n");
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		::usleep(150 * 1000);
		::_exit(0);
	}
	const auto began = std::chrono::steady_clock::now();
	const followed_run r =
		follow("tail -f -s 0.02 --pid=" + std::to_string(child) + " " + data_file("f"));
	const double took =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
	EXPECT_EQ(r.out, "a\n");
	EXPECT_EQ(r.status, 0);
	EXPECT_GE(took, 100.0) << "the follow did not wait for its writer";
	EXPECT_LT(took, 60000.0);
	int status = 0;
	EXPECT_EQ(::waitpid(child, &status, 0), child);
}

TEST_P(LeshniciUtilitiesFollowBothTest, AFileThatCannotBeOpenedIsGivenUpWithoutRetry) {
	const std::string f = data_file("missing");
	const followed_run r = follow("tail -f " + f);
	EXPECT_EQ(r.status, 1);
	EXPECT_EQ(r.err, "tail: " + f + ": No such file or directory\ntail: no files remaining\n");
	EXPECT_TRUE(host.intervals.empty()) << "there was nothing to wait for";

	ASSERT_EQ(::mkdir(data_file("dir").c_str(), 0755), 0);
	const followed_run d = follow("tail -f " + data_file("dir"));
	EXPECT_EQ(d.status, 1);
	EXPECT_NE(d.err.find("cannot follow end of this type of file; giving up on this name"),
	          std::string::npos)
		<< d.err;
}

TEST_P(LeshniciUtilitiesFollowBothTest, APipeOnStandardInputIsNotFollowed) {
	// POSIX: with no operand and standard input a pipe, `-f` is ignored.
	const followed_run r = follow("printf 'p\\n' | tail -f");
	EXPECT_EQ(r.out, "p\n");
	EXPECT_EQ(r.status, 0);
	EXPECT_TRUE(host.intervals.empty());
}

// ---------------------------------------------------------------------------
// The watch (#217)
// ---------------------------------------------------------------------------

TEST_F(LeshniciUtilitiesFollowTest, InAScriptTheWatchWakesTheFollowAtTheAppendNotTheInterval) {
	// SCRIPT MODE, the no-op host, whose wait is now `poll` on the watch with no
	// deadline. The interval is thirty seconds, so a line written before the
	// test's Ctrl-C can only have been seen through the watch; the Ctrl-C is a
	// real SIGINT into a real `trap`, which is what ends a real `poll`.
	state.set_cooperation(noop_cooperation());
	write_file("f", "a\n");
	const pid_t parent = ::getpid();
	const std::string f = data_file("f");
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		::usleep(150 * 1000);
		const int fd = ::open(f.c_str(), O_WRONLY | O_APPEND);
		[[maybe_unused]] const ssize_t wrote = ::write(fd, "b\n", 2);
		::usleep(300 * 1000);
		(void)::kill(parent, SIGINT);
		::_exit(0);
	}
	const auto began = std::chrono::steady_clock::now();
	const followed_run r =
		follow("trap 'echo trapped' INT; tail -f -s 30 " + f + "; echo st=$?; trap - INT");
	const double took =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
	int status = 0;
	(void)::waitpid(child, &status, 0);
	EXPECT_EQ(r.out, "a\nb\ntrapped\nst=130\n");
	EXPECT_LT(took, 29000.0) << "the interval ended the wait, not the watch";
}

#ifndef NDEBUG
// ONE THAT LANDS JUST BEFORE THE WAIT (#472), after the last look at the
// flags and before the system call: raised exactly there.
TEST_F(LeshniciUtilitiesFollowTest, ASignalJustBeforeAWaitEndsIt) {
	const lesh::testing::interactive_disposition_guard guard;  // TERM's among them
	const lesh::testing::saved_disposition saved_usr1{SIGUSR1};
	saved_usr1.default_action();
	shell_state fresh;  // it reads the process's dispositions
	ASSERT_TRUE(fresh.set_extension_builtins(state.extension_builtins()));
	fresh.mutable_opts().leshnici = true;
	ASSERT_EQ(::mkfifo(data_file("fifo").c_str(), 0600), 0);
	write_file("log", "");
	const std::string fifo = data_file("fifo");
	int input[2];
	ASSERT_EQ(::pipe(input), 0);
	const std::string in = " <&" + std::to_string(input[0]);
	const std::string out = scratch.file("out");
	const auto run_in = [&](const std::string& src) {
		tree_walking_executor ex{pool, fresh};
		(void)ex.run_input("{ " + src + "; } >" + out + " 2>&1; trap - TERM USR1");
		return slurp(out);
	};
	for (const std::string& command :
	     {"cat" + in, "head -n1" + in, "tail -n1" + in, "grep x" + in, "cat " + fifo + " " + fifo,
	      "grep x " + fifo, "tail -f -s 60 " + data_file("log"), std::string{"tail -f -s 60 /dev/null"},
	      "x=$(cat" + in + ")"}) {
		const lesh::testing::signal_before_the_wait sent{SIGTERM};
		EXPECT_EQ(run_in("trap 't=1' TERM; t=; " + command + "; echo st=$? $t"), "st=143 1\n") << command;
		EXPECT_TRUE(sent.raised()) << command;
	}
	// A signal that ends nothing takes nothing away: the read begins again, on the
	// input it had.
	ASSERT_EQ(::write(input[1], "one\n", 4), 4);
	{
		const lesh::testing::signal_before_the_wait sent{SIGUSR1};
		EXPECT_EQ(run_in("trap 't=2' USR1; head -n1" + in + "; echo st=$? $t"), "one\nst=0 2\n");
		EXPECT_TRUE(sent.raised());
	}
	::close(input[0]);
	::close(input[1]);
}
#endif

// A CAUGHT SIGNAL ENDS A UTILITY THAT WAITS (#470), as it ends the external: 128
// and the signal, the trap run, the script going on. The signal is sent again
// and again, so one that lands before the utility waits only runs the trap.
// SIGTERM is UiPtyExecution's: a suite that ran an interactive shell in this
// process may have left it ignored, and then it cannot be trapped.
TEST_F(LeshniciUtilitiesFollowTest, ACaughtSignalEndsAWaitForInputOrForRoomInAPipe) {
	state.set_cooperation(noop_cooperation());
	ASSERT_EQ(::mkfifo(data_file("fifo").c_str(), 0600), 0);
	write_file("big", std::string(std::size_t{1} << 20, 'x') + "\n");
	const std::string fifo = data_file("fifo");
	const std::string big = data_file("big");
	int empty[2];
	int full[2];
	ASSERT_EQ(::pipe(empty), 0);
	ASSERT_EQ(::pipe(full), 0);
	const std::string in = " <&" + std::to_string(empty[0]);
	const std::string into = " >&" + std::to_string(full[1]);
	const struct {
		int signo;
		std::string command;
	} cases[] = {
		{SIGINT, "cat" + in},   {SIGHUP, "head -n1" + in}, {SIGHUP, "tail -n1" + in},
		{SIGHUP, "cat " + fifo + " " + fifo},              // the open, and not the next one either
		{SIGINT, "x=$(cat" + in + ")"},
		{SIGHUP, "cat " + big + into}, {SIGINT, "cat " + big + into},
	};
	for (const auto& one : cases) {
		const pid_t parent = ::getpid();
		const pid_t sender = ::fork();
		ASSERT_GE(sender, 0);
		if (sender == 0) {
			// Until it is killed, but never for good.
			for (int i = 0; i < 600; ++i) {
				::usleep(50 * 1000);
				(void)::kill(parent, one.signo);
			}
			// Nothing ended it: a failure, not a hang.
			(void)::kill(parent, SIGKILL);
			::_exit(0);
		}
		const std::string name = one.signo == SIGINT ? "INT" : "HUP";
		const followed_run r = follow("trap 't=1' " + name + "; " + one.command + "; echo st=$? $t");
		(void)::kill(sender, SIGKILL);
		int status = 0;
		(void)::waitpid(sender, &status, 0);
		(void)run("trap - " + name);
		EXPECT_EQ(r.out, "st=" + std::to_string(128 + one.signo) + " 1\n") << one.command;
		EXPECT_EQ(r.err, "") << one.command;
	}
	for (const int fd : {empty[0], empty[1], full[0], full[1]})
		::close(fd);
}

TEST_F(LeshniciUtilitiesFollowTest, TheWatchReopensANameAtItsEventAndRechecksAfterIntervalTimesN) {
	// A ROTATION IS SEEN AT ITS EVENT, not after N quiet looks: the rename and
	// the new file land in one step, and the very next look follows the new
	// file - where the polling loop would have counted five quiet looks first.
	write_file("f", "a\n");
	host.steps = {[&] {
		ASSERT_EQ(::rename(data_file("f").c_str(), data_file("f.1").c_str()), 0);
		write_file("f", "z\n");
	}, [] {}};
	const std::string f = data_file("f");
	const followed_run r = follow("tail -F -s 0.5 --max-unchanged-stats=4 " + f);
	EXPECT_EQ(r.out, "a\nz\n");
	EXPECT_EQ(r.err, "tail: '" + f + "' has been replaced;  following new file\n");
	EXPECT_EQ(r.status, 130);
	EXPECT_LE(host.intervals.size(), 3u) << "the rotation waited for quiet looks";
	// AND THE PERIODIC RE-CHECK IS STILL THERE: `--max-unchanged-stats` forces
	// one every `-s` x N, the time the polling loop would have taken.
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), 2000);
}

TEST_F(LeshniciUtilitiesFollowTest, WithPidTheWaitIsStillTheIntervalAndAlsoTheWatch) {
	// `--pid` stays interval-based in both modes (coreutils' own rule): the
	// writer is asked about every `-s`, and the watch ends the wait sooner.
	write_file("f", "a\n");
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		::pause();
		::_exit(0);
	}
	host.steps = {[&] { append("f", "b\n"); }};
	const followed_run r =
		follow("tail -f -s 0.3 --pid=" + std::to_string(child) + " " + data_file("f"));
	(void)::kill(child, SIGKILL);
	int status = 0;
	(void)::waitpid(child, &status, 0);
	EXPECT_EQ(r.out, "a\nb\n");
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), 300);
	ASSERT_EQ(host.woken_by.front().size(), 1u);
	EXPECT_GE(host.woken_by.front().front(), 0) << "the watch is in the wait";
}

TEST_F(LeshniciUtilitiesFollowTest, ANonRegularFileFallsBackToPollingAndSoDoesTheWholeFollow) {
	// A CHARACTER DEVICE is tailable and never watched: only regular files are
	// (see `follow_watch` in tail.cpp). One such file puts
	// the whole follow on the polling loop, regular files with it, because a
	// wait the device's growth could not end would delay it by the deadline.
	write_file("f", "a\n");
	host.steps = {[&] { append("f", "b\n"); }};
	const followed_run r = follow("tail -q -f /dev/null " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\n");
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), 1000);
	EXPECT_TRUE(host.woken_by.front().empty()) << "a watch was used beside a device";
}

TEST_F(LeshniciUtilitiesFollowTest, StandardInputIsWatchedWhereTheKernelNeedsNoName) {
	// A REGULAR FILE ON STANDARD INPUT has a descriptor and no name. kqueue
	// registers against the descriptor, so macOS watches it; inotify watches
	// what a name resolves to, so Linux cannot - coreutils' `tailable_stdin`
	// rule - and polls. Same output either way.
	write_file("f", "a\n");
	host.steps = {[&] { append("f", "b\n"); }};
	const followed_run r = follow("tail -f < " + data_file("f"));
	EXPECT_EQ(r.out, "a\nb\n");
	ASSERT_FALSE(host.intervals.empty());
#if defined(__linux__)
	EXPECT_EQ(host.intervals.front(), 1000);
	EXPECT_TRUE(host.woken_by.front().empty());
#else
	EXPECT_EQ(host.intervals.front(), -1);
	EXPECT_EQ(host.woken_by.front().size(), 1u);
#endif
}

TEST_F(LeshniciUtilitiesFollowTest, ASymlinkFollowedByNameIsPolled) {
	// coreutils' `any_symlinks`: a watch sees the target, and a link re-pointed
	// elsewhere would go unheard. By descriptor the link is irrelevant - what is
	// open is the target - and the watch is used.
	write_file("target", "a\n");
	ASSERT_EQ(::symlink(data_file("target").c_str(), data_file("link").c_str()), 0);
	(void)follow("tail -F " + data_file("link"));
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), 1000);
	EXPECT_TRUE(host.woken_by.front().empty());

	host.taken = 0;
	host.intervals.clear();
	host.woken_by.clear();
	(void)follow("tail -f " + data_file("link"));
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), -1);
}

TEST_F(LeshniciUtilitiesFollowTest, ACapitalFRetryForAMissingFileWaitsOnItsDirectory) {
	// The name does not exist yet: nothing to watch but where it will appear.
	// The wait is on the directory's watch, with the re-check period as its
	// deadline, and the file appearing is what ends it.
	const std::string f = data_file("later");
	host.steps = {[&] { write_file("later", "hi\n"); }, [] {}};
	const followed_run r = follow("tail -F " + f);
	EXPECT_EQ(r.out, "hi\n");
	ASSERT_FALSE(host.intervals.empty());
	EXPECT_EQ(host.intervals.front(), 5000) << "-s 1 x the default five unchanged stats";
	ASSERT_EQ(host.woken_by.front().size(), 1u);
}

TEST_F(LeshniciUtilitiesFollowTest, TheFollowOptionsAreReadTheWayTailCReadsThem) {
	write_file("f", "a\n");
	const std::string f = data_file("f");
	followed_run r = follow("tail -s x " + f);
	EXPECT_EQ(r.status, 1);
	EXPECT_EQ(r.err, "tail: invalid number of seconds: 'x'\n");
	EXPECT_EQ(follow("tail -s -1 " + f).status, 1);
	r = follow("tail --pid=abc " + f);
	EXPECT_EQ(r.status, 1);
	EXPECT_EQ(r.err, "tail: invalid PID: 'abc'\n");
	r = follow("tail --max-unchanged-stats=x " + f);
	EXPECT_EQ(r.status, 1);
	EXPECT_EQ(r.err, "tail: invalid maximum number of unchanged stats between opens: 'x'\n");

	// Without a follow these are warnings, and the tail still happens.
	r = follow("tail --retry " + f);
	EXPECT_EQ(r.status, 0);
	EXPECT_EQ(r.out, "a\n");
	EXPECT_EQ(r.err, "tail: warning: --retry ignored; --retry is useful only when following\n");
	r = follow("tail --pid=1 " + f);
	EXPECT_EQ(r.err, "tail: warning: PID ignored; --pid=PID is useful only when following\n");
	r = follow("tail --retry -f " + f);
	EXPECT_EQ(r.err, "tail: warning: --retry only effective for the initial open\n");

	// A name is what is reopened, so standard input cannot be followed by one.
	r = follow("tail -F - < " + f);
	EXPECT_EQ(r.status, 1);
	EXPECT_EQ(r.out, "");
	EXPECT_EQ(r.err, "tail: cannot follow '-' by name\n");
	EXPECT_EQ(follow("tail --follow=name < " + f).status, 1);

	// `--follow=descriptor` and a bare `--follow` are `-f`.
	EXPECT_EQ(follow("tail --follow=descriptor " + f).status, 130);
	EXPECT_EQ(follow("tail --follow " + f).status, 130);
	EXPECT_EQ(follow("tail --follow=bogus " + f).status, 2);
}

// A GONE READER ENDS THE FOLLOW. coreutils' `check_output_alive`: when standard
// output is a pipe, every look asks it - without writing - whether anyone still
// reads, so `tail -f quiet.log | head -1` ends once `head` has, rather than at
// the next line the file grows by. Each case puts a pipe of its own on fd 1 for
// the length of one command; `-n 0` keeps the initial pass from writing, so
// what ends the follow is the question and never a failed write.
TEST_F(LeshniciUtilitiesFollowTest, AGoneReaderEndsTheFollowBeforeItsFirstWaitWithStatusOne) {
	write_file("f", "a\n");
	int ends[2] = {-1, -1};
	ASSERT_EQ(::pipe(ends), 0);
	::close(ends[0]);  // the reader has gone before the follow begins

	// SIGPIPE IGNORED BY THE USER, which is what an exec'd tail would inherit:
	// coreutils' `die_pipe` raises the signal and, when that returns, exits 1
	// without a word. A `trap` and not a bare `sigaction`, because a kernel
	// ignore the shell did not ask for is the interactive host's and is NOT
	// inherited (see TheHostsOwnIgnoreIsStill141OnBothPaths). The saved
	// disposition is put back whatever the trap did to this process.
	struct sigaction saved {};
	::sigaction(SIGPIPE, nullptr, &saved);
	(void)run("trap '' PIPE");
	const std::string err = scratch.file("gone_err.txt");
	std::fflush(stdout);
	const int out = ::dup(STDOUT_FILENO);
	(void)::dup2(ends[1], STDOUT_FILENO);
	::close(ends[1]);
	const int status = run("tail -n 0 -f " + data_file("f") + " 2>" + err);
	std::fflush(stdout);
	(void)::dup2(out, STDOUT_FILENO);
	::close(out);
	(void)run("trap - PIPE");
	::sigaction(SIGPIPE, &saved, nullptr);

	EXPECT_EQ(status, 1);
	EXPECT_EQ(without_locations(slurp(err)), "");
	EXPECT_TRUE(host.intervals.empty()) << "the follow waited before it asked about its reader";
}

// A GONE READER IS STATUS 141 AND THE SHELL LIVES. An external tail dies of
// SIGPIPE and its parent reads 141; the builtin runs inside the shell, so it
// answers the status instead of taking the shell down with it. Each case runs
// in a child, because with the default disposition a regression kills the
// process - and here the process is the test. The child reports what `tail`
// answered over a pipe of its own, and then writes to its dead stdout once
// more: that write must still kill it, or tail left SIGPIPE blocked or taken.
namespace {

// `before_a_big_initial_pass` is the reader gone before a `tail -c +1 -f` of a
// mebibyte - far past stdio's buffer - so what meets it is the INITIAL pass's
// write, before the loop ever runs.
enum class reader_leaves { before_the_follow, between_looks, before_a_big_initial_pass };

struct gone_reader_report {
	int status = -1;       // what `tail -f` answered; -1 if the child never said
	bool pending = false;  // SIGPIPE pending once it had returned
	bool blocked = false;  // SIGPIPE blocked once it had returned
	int looks = -1;        // waits the follow made
	std::string err;
	int death = 0;         // the signal that then ended the child, 0 if none
};

class LeshniciUtilitiesGoneReaderTest : public LeshniciUtilitiesFollowTest {
protected:
	// `ignored_on_entry` is SIGPIPE's disposition as this shell STARTED: the
	// child sets it and then captures the shell's signal state afresh, so what
	// the runner that started lesh_tests did with SIGPIPE cannot leak in as the
	// fixture's entry disposition. `before` runs after that, as the session would.
	gone_reader_report follow_into_gone_reader(reader_leaves when,
	                                           const std::function<void()>& before = {},
	                                           bool ignored_on_entry = false) {
		const bool big = when == reader_leaves::before_a_big_initial_pass;
		write_file("f", big ? std::string(std::size_t{1} << 20, 'x') : std::string{"a\n"});
		const std::string err = scratch.file("gone_reader_err.txt");
		int report[2] = {-1, -1};
		EXPECT_EQ(::pipe(report), 0);
		std::fflush(nullptr);
		const pid_t child = ::fork();
		EXPECT_GE(child, 0);
		if (child == 0) {
			::close(report[0]);
			(void)::signal(SIGPIPE, ignored_on_entry ? SIG_IGN : SIG_DFL);
			state.signals() = lesh::runtime::signal_state{};
			if (before)
				before();
			int ends[2] = {-1, -1};
			if (::pipe(ends) != 0)
				::_exit(90);
			if (when != reader_leaves::between_looks)
				::close(ends[0]);
			else
				// After the first look has flushed and asked, before the second
				// writes: what ends the follow is the failed write.
				host.steps = {[&] {
					::close(ends[0]);
					append("f", "b\n");
				}};
			(void)::dup2(ends[1], STDOUT_FILENO);
			::close(ends[1]);
			// The `: ;` is a command boundary inside the redirection, where a
			// trap the follow left pending would run and be seen.
			(void)run(std::string{"{ tail "} + (big ? "-c +1" : "-n 0") + " -f " + data_file("f") +
			          "; s=$?; : ; } 2>" + err);
			const int status = run("(exit $s)");
			sigset_t pending;
			sigemptyset(&pending);
			(void)::sigpending(&pending);
			sigset_t mask;
			sigemptyset(&mask);
			(void)::pthread_sigmask(SIG_BLOCK, nullptr, &mask);
			const unsigned char said[4] = {
				static_cast<unsigned char>(status),
				static_cast<unsigned char>(sigismember(&pending, SIGPIPE) == 1),
				static_cast<unsigned char>(sigismember(&mask, SIGPIPE) == 1),
				static_cast<unsigned char>(host.intervals.size())};
			(void)!::write(report[1], said, sizeof said);
			::close(report[1]);
			// THE NEXT WRITER: it must die the ordinary way.
			(void)!::write(STDOUT_FILENO, "x", 1);
			sigset_t pipe_only;
			sigemptyset(&pipe_only);
			sigaddset(&pipe_only, SIGPIPE);
			(void)::pthread_sigmask(SIG_UNBLOCK, &pipe_only, nullptr);
			::_exit(0);
		}
		::close(report[1]);
		gone_reader_report r;
		unsigned char said[4] = {};
		if (::read(report[0], said, sizeof said) == static_cast<ssize_t>(sizeof said)) {
			r.status = said[0];
			r.pending = said[1] != 0;
			r.blocked = said[2] != 0;
			r.looks = said[3];
		}
		::close(report[0]);
		int wait_status = 0;
		EXPECT_EQ(::waitpid(child, &wait_status, 0), child);
		if (WIFSIGNALED(wait_status))
			r.death = WTERMSIG(wait_status);
		r.err = without_locations(slurp(err));
		return r;
	}

	// ANY LESHNICI UTILITY INTO A PIPE WHOSE READER IS ALREADY GONE (#233), the
	// same forked child and the same report as the follow above. `reader_stays`
	// keeps the reader open instead, for a SIGPIPE that no write caused. The
	// fourth byte is the seam's two flags once the command has returned - both
	// must be back to zero.
	gone_reader_report utility_into_gone_reader(const std::string& command,
	                                            const std::function<void()>& before = {},
	                                            bool ignored_on_entry = false,
	                                            bool reader_stays = false) {
		const std::string err = scratch.file("utility_err.txt");
		int report[2] = {-1, -1};
		EXPECT_EQ(::pipe(report), 0);
		std::fflush(nullptr);
		const pid_t child = ::fork();
		EXPECT_GE(child, 0);
		if (child == 0) {
			::close(report[0]);
			(void)::signal(SIGPIPE, ignored_on_entry ? SIG_IGN : SIG_DFL);
			state.signals() = lesh::runtime::signal_state{};
			if (before)
				before();
			int ends[2] = {-1, -1};
			if (::pipe(ends) != 0)
				::_exit(90);
			if (!reader_stays)
				::close(ends[0]);
			(void)::dup2(ends[1], STDOUT_FILENO);
			::close(ends[1]);
			(void)run("{ " + command + "; s=$?; : ; } 2>" + err);
			const int status = run("(exit $s)");
			sigset_t pending;
			sigemptyset(&pending);
			(void)::sigpending(&pending);
			sigset_t mask;
			sigemptyset(&mask);
			(void)::pthread_sigmask(SIG_BLOCK, nullptr, &mask);
			const unsigned char said[4] = {
				static_cast<unsigned char>(status),
				static_cast<unsigned char>(sigismember(&pending, SIGPIPE) == 1),
				static_cast<unsigned char>(sigismember(&mask, SIGPIPE) == 1),
				static_cast<unsigned char>(lesh::runtime::g_pipe_caught != 0 ||
				                           lesh::runtime::g_pipe_owned != 0)};
			(void)!::write(report[1], said, sizeof said);
			::close(report[1]);
			// THE NEXT WRITER: it must die the ordinary way.
			(void)!::write(STDOUT_FILENO, "x", 1);
			sigset_t pipe_only;
			sigemptyset(&pipe_only);
			sigaddset(&pipe_only, SIGPIPE);
			(void)::pthread_sigmask(SIG_UNBLOCK, &pipe_only, nullptr);
			::_exit(0);
		}
		::close(report[1]);
		gone_reader_report r;
		unsigned char said[4] = {};
		if (::read(report[0], said, sizeof said) == static_cast<ssize_t>(sizeof said)) {
			r.status = said[0];
			r.pending = said[1] != 0;
			r.blocked = said[2] != 0;
			r.looks = said[3];  // here: a seam flag left set
		}
		::close(report[0]);
		int wait_status = 0;
		EXPECT_EQ(::waitpid(child, &wait_status, 0), child);
		if (WIFSIGNALED(wait_status))
			r.death = WTERMSIG(wait_status);
		r.err = without_locations(slurp(err));
		return r;
	}

	// A big input is far past stdio's buffer, so the write that meets the dead
	// reader is the utility's own; a small one is all still in stdio when it
	// returns, so the FLUSH meets it. The words are GNU 9.12's, measured with
	// gcat, ghead, gtail and gls with SIGPIPE ignored.
	struct utility_case {
		std::string label;
		std::string command;
		std::string ignored_words;
		int ignored_status;
	};

	std::vector<utility_case> every_utility() {
		write_file("big", std::string(std::size_t{1} << 18, 'x') + "\n");
		write_file("small", "a\nb\n");
		namespace fs = std::filesystem;
		fs::create_directories(data_file("bigdir"));
		fs::create_directories(data_file("smalldir"));
		for (int i = 0; i < 3000; ++i)
			std::ofstream{data_file("bigdir/a_rather_long_name_to_fill_a_pipe_" + std::to_string(i))};
		std::ofstream{data_file("smalldir/x")};
		const std::string big = data_file("big");
		const std::string small = data_file("small");
		const std::string fwrite = "error writing 'standard output': Broken pipe\n";
		const std::string flush = "write error: Broken pipe\n";
		return {
			{"cat big", "cat " + big, "cat: " + flush, 1},
			{"cat small", "cat " + small, "cat: " + flush, 1},
			{"cat -n big", "cat -n " + big, "cat: " + flush, 1},
			{"head big", "head -c 200000 " + big, "head: " + fwrite, 1},
			{"head small", "head " + small, "head: " + flush, 1},
			{"tail big", "tail -c +1 " + big, "tail: " + fwrite, 1},
			{"tail small", "tail " + small, "tail: " + flush, 1},
			{"ls big", "ls " + data_file("bigdir"), "ls: " + flush, 2},
			{"ls small", "ls " + data_file("smalldir"), "ls: " + flush, 2},
		};
	}
};

// THE REAL BINARY, where the defect was seen.
// SIGPIPE's disposition as lesh STARTS is the test's to choose, and never the
// runner's: `popen`'s shell inherits this process's, and hands it on.
std::string lesh_output(const std::string& dir, const std::string& script,
                        bool pipe_ignored_on_entry = false) {
	const std::string command =
		"cd '" + dir + "' && '" LESH_BINARY "' -c '" + script + "' 2>&1";
	struct sigaction entry {};
	struct sigaction saved {};
	entry.sa_handler = pipe_ignored_on_entry ? SIG_IGN : SIG_DFL;
	sigemptyset(&entry.sa_mask);
	::sigaction(SIGPIPE, &entry, &saved);
	FILE* const pipe = ::popen(command.c_str(), "r");
	std::string got;
	if (pipe != nullptr) {
		char buffer[256];
		for (std::size_t n = 0; (n = std::fread(buffer, 1, sizeof buffer, pipe)) > 0;)
			got.append(buffer, n);
		(void)::pclose(pipe);
	}
	::sigaction(SIGPIPE, &saved, nullptr);
	return got;
}

// `lesh -c` names itself by the path it was started as, so a diagnostic there
// reads `/path/to/lesh:1:34: tail: ...`; what is asserted is the words.
std::string without_binary_location(const std::string& text) {
	std::string kept;
	std::size_t at = 0;
	while (at < text.size()) {
		std::size_t end = text.find('\n', at);
		end = end == std::string::npos ? text.size() : end + 1;
		std::string_view line{text.data() + at, end - at};
		if (const std::size_t words = line.find(": tail: "); words != std::string_view::npos)
			line.remove_prefix(words + 2);
		kept.append(line);
		at = end;
	}
	return kept;
}

std::string numbered_lines(int count) {
	std::string lines;
	for (int i = 0; i < count; ++i)
		lines += "line " + std::to_string(i) + "\n";
	return lines;
}

} // namespace

TEST_F(LeshniciUtilitiesGoneReaderTest, SeenByThePollItIs141AndTheShellLives) {
	const gone_reader_report r = follow_into_gone_reader(reader_leaves::before_the_follow);
	EXPECT_EQ(r.status, 141) << "-1 is the shell killed by the signal";
	EXPECT_EQ(r.looks, 0) << "the follow waited before it asked about its reader";
	EXPECT_EQ(r.err, "");
	EXPECT_FALSE(r.pending);
	EXPECT_FALSE(r.blocked);
	EXPECT_EQ(r.death, SIGPIPE) << "the next writer to a dead pipe did not die of it";
}

TEST_F(LeshniciUtilitiesGoneReaderTest, SeenByAFailedWriteItIs141AndTheShellLives) {
	const gone_reader_report r = follow_into_gone_reader(reader_leaves::between_looks);
	EXPECT_EQ(r.status, 141) << "-1 is the shell killed by the signal";
	EXPECT_EQ(r.looks, 1);
	EXPECT_EQ(r.err, "") << "an external tail dies of the signal without a word";
	EXPECT_FALSE(r.pending) << "the signal the write raised was left to be delivered";
	EXPECT_FALSE(r.blocked) << "SIGPIPE was left blocked";
	EXPECT_EQ(r.death, SIGPIPE) << "the next writer to a dead pipe did not die of it";
}

// IGNORED IS STATUS 1 WHEN AN EXEC'D TAIL WOULD INHERIT THE IGNORE: a user's
// `trap '' PIPE`, or an ignore the shell was started with (#37). The `next
// writer` then survives too, because the kernel ignore is real.
//
// AND A FAILED WRITE SAYS SO, once, in gtail 9.12's words: the initial pass's
// fwrite is `xwrite_stdout`'s, a look's flush is `write_error`'s. The poll finds
// the reader gone without writing, and is silent - gtail too.
namespace {

[[nodiscard]] std::string ignored_pipe_words(reader_leaves when) {
	switch (when) {
	case reader_leaves::before_the_follow:
		return "";
	case reader_leaves::between_looks:
		return "tail: write error: Broken pipe\n";
	case reader_leaves::before_a_big_initial_pass:
		return "tail: error writing 'standard output': Broken pipe\n";
	}
	return "?";
}

constexpr std::array kEveryPath{reader_leaves::before_the_follow, reader_leaves::between_looks,
                                reader_leaves::before_a_big_initial_pass};

} // namespace

TEST_F(LeshniciUtilitiesGoneReaderTest, IgnoredByTheUserItIsStatusOneAndAFailedWriteSaysSo) {
	const auto trap_ignore = [&] { (void)run("trap '' PIPE"); };
	for (const reader_leaves when : kEveryPath) {
		const gone_reader_report r = follow_into_gone_reader(when, trap_ignore);
		EXPECT_EQ(r.status, 1) << static_cast<int>(when);
		EXPECT_EQ(r.err, ignored_pipe_words(when)) << static_cast<int>(when);
		EXPECT_FALSE(r.pending) << static_cast<int>(when);
		EXPECT_FALSE(r.blocked) << static_cast<int>(when);
		EXPECT_EQ(r.death, 0) << static_cast<int>(when);
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, IgnoredOnEntryItIsStatusOneAndAFailedWriteSaysSo) {
	for (const reader_leaves when : kEveryPath) {
		const gone_reader_report r = follow_into_gone_reader(when, {}, true);
		EXPECT_EQ(r.status, 1) << static_cast<int>(when);
		EXPECT_EQ(r.err, ignored_pipe_words(when)) << static_cast<int>(when);
		EXPECT_FALSE(r.pending) << static_cast<int>(when);
		EXPECT_FALSE(r.blocked) << static_cast<int>(when);
		EXPECT_EQ(r.death, 0) << static_cast<int>(when);
	}
}

// THE INTERACTIVE HOST'S OWN IGNORE IS NOT INHERITED, so it is 141 - what an
// exec'd tail, handed the default by `become_command`, would die of. Simulated
// the way the host does it: a bare `sigaction` the shell's trap table never saw,
// after the shell captured its entry disposition. The kernel ignore is real, so
// the next writer survives it.
TEST_F(LeshniciUtilitiesGoneReaderTest, TheHostsOwnIgnoreIsStill141OnEveryPath) {
	const auto host_ignore = [] { (void)::signal(SIGPIPE, SIG_IGN); };
	for (const reader_leaves when : kEveryPath) {
		const gone_reader_report r = follow_into_gone_reader(when, host_ignore);
		EXPECT_EQ(r.status, 141) << static_cast<int>(when);
		EXPECT_EQ(r.err, "") << static_cast<int>(when);
		EXPECT_FALSE(r.pending) << static_cast<int>(when);
		EXPECT_EQ(r.death, 0) << static_cast<int>(when);
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, ATrapOnPipeDoesNotRunForTailsOwnBrokenPipe) {
	// An exec'd tail has the trap reset to the default and is killed: 141, and
	// the parent's trap does not fire for a signal it never received.
	const auto trap = [&] { (void)run("trap 'echo TRAPPED >&2' PIPE"); };
	for (const reader_leaves when : kEveryPath) {
		const gone_reader_report r = follow_into_gone_reader(when, trap);
		EXPECT_EQ(r.status, 141) << static_cast<int>(when);
		EXPECT_EQ(r.err, "") << static_cast<int>(when);
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, ASigpipeAlreadyPendingIsNotSwallowed) {
	// Blocked and pending before the follow begins - not this tail's to take,
	// whether the write that fails is a look's or the initial pass's.
	const auto pending_already = [] {
		sigset_t pipe_only;
		sigemptyset(&pipe_only);
		sigaddset(&pipe_only, SIGPIPE);
		(void)::pthread_sigmask(SIG_BLOCK, &pipe_only, nullptr);
		(void)::raise(SIGPIPE);
	};
	for (const reader_leaves when :
	     {reader_leaves::between_looks, reader_leaves::before_a_big_initial_pass}) {
		const gone_reader_report r = follow_into_gone_reader(when, pending_already);
		EXPECT_EQ(r.status, 141) << static_cast<int>(when);
		EXPECT_TRUE(r.pending) << "a SIGPIPE pending before the write was swallowed";
		EXPECT_TRUE(r.blocked) << "the caller's mask was not restored";
		EXPECT_EQ(r.death, SIGPIPE) << "unblocked, the pending signal must still be delivered";
	}
}

// THE INITIAL PASS IS HELD TOO. A mebibyte is far past what stdio buffers, so
// the write that meets the dead reader is the initial pass's own, before the
// loop ever runs - and unguarded, it killed the process running the builtin.
TEST_F(LeshniciUtilitiesGoneReaderTest, AFailedInitialPassIs141AndTheShellLives) {
	const gone_reader_report r =
		follow_into_gone_reader(reader_leaves::before_a_big_initial_pass);
	EXPECT_EQ(r.status, 141) << "-1 is the shell killed by the signal";
	EXPECT_EQ(r.looks, 0) << "the follow went on after its initial pass broke";
	EXPECT_EQ(r.err, "") << "an external tail dies of the signal without a word";
	EXPECT_FALSE(r.pending) << "the signal the write raised was left to be delivered";
	EXPECT_FALSE(r.blocked) << "SIGPIPE was left blocked";
	EXPECT_EQ(r.death, SIGPIPE) << "the next writer to a dead pipe did not die of it";
}

TEST_F(LeshniciUtilitiesGoneReaderTest, TheSubshellCarriesOnWithStatus141) {
	write_file("q", "a\n");
	EXPECT_EQ(lesh_output(data, "set -o leshnici; "
	                            "( tail -f -s 0.05 q; echo \"after st=$?\" >&2 ) | head -1"),
	          "a\nafter st=141\n");
	EXPECT_EQ(lesh_output(data, "set -o leshnici; trap \"\" PIPE; "
	                            "( tail -f -s 0.05 q; echo \"after st=$?\" >&2 ) | head -1"),
	          "a\nafter st=1\n");
}

// AN IGNORE GIVEN ON ENTRY STANDS (#37), for an exec'd command and for the
// builtin alike - and the default given on entry is the default for both. The
// reporter is `/bin/sh` sending itself SIGPIPE: killed, nothing is printed.
TEST_F(LeshniciUtilitiesGoneReaderTest, TheEntryDispositionReachesACommandAndTailAlike) {
	write_file("q", "a\n");
	const std::string reporter = "/bin/sh -c \"kill -PIPE \\$\\$; echo ignored\"; echo st=$?";
	EXPECT_EQ(lesh_output(data, reporter, true), "ignored\nst=0\n");
	EXPECT_EQ(lesh_output(data, reporter, false), "st=141\n");
	const std::string follow = "set -o leshnici; "
	                           "( tail -f -s 0.05 q; echo \"after st=$?\" >&2 ) | head -1";
	EXPECT_EQ(lesh_output(data, follow, true), "a\nafter st=1\n");
	EXPECT_EQ(lesh_output(data, follow, false), "a\nafter st=141\n");
}

// THE INITIAL PASS IN THE REAL BINARY: a file far bigger than stdio's buffer, so
// `head -1` has gone while tail is still writing what was already there.
TEST_F(LeshniciUtilitiesGoneReaderTest, ABigInitialPassLetsTheSubshellCarryOn) {
	write_file("big", numbered_lines(20000));
	const std::string follow =
		"( tail -n +1 -f -s 0.05 big; echo \"after st=$?\" >&2 ) | head -1";
	EXPECT_EQ(lesh_output(data, "set -o leshnici; " + follow), "line 0\nafter st=141\n");
	const std::string said =
		"line 0\ntail: error writing 'standard output': Broken pipe\nafter st=1\n";
	EXPECT_EQ(without_binary_location(
		          lesh_output(data, "set -o leshnici; trap \"\" PIPE; " + follow)),
	          said);
	EXPECT_EQ(without_binary_location(lesh_output(data, "set -o leshnici; " + follow, true)),
	          said);
}

// EVERY LESHNICI UTILITY ENDS LIKE ITS EXTERNAL (#233), where only `tail -f`
// did: the reader gone is 141 and the subshell carries on, as bash, zsh and dash
// print for gcat, ghead, gtail and gls; ignored, it is GNU's one line and its
// status. Before the seam a plain `tail` died of the signal and took the
// subshell with it, and an ignore printed `tail: Broken pipe` and `tail: I/O
// error`.
TEST_F(LeshniciUtilitiesGoneReaderTest, APlainTailIntoAGoneReaderLetsTheSubshellCarryOn) {
	write_file("big", numbered_lines(20000));
	const std::string plain = "( tail -n +1 big; echo \"after st=$?\" >&2 ) | head -1";
	EXPECT_EQ(lesh_output(data, "set -o leshnici; " + plain), "line 0\nafter st=141\n");
	EXPECT_EQ(without_binary_location(
		          lesh_output(data, "set -o leshnici; trap \"\" PIPE; " + plain)),
	          "line 0\ntail: error writing 'standard output': Broken pipe\nafter st=1\n");
}

TEST_F(LeshniciUtilitiesGoneReaderTest, EveryUtilityIs141AndSilentAndTheShellLives) {
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command);
		EXPECT_EQ(r.status, 141) << c.label << ": -1 is the shell killed by the signal";
		EXPECT_EQ(r.err, "") << c.label;
		EXPECT_FALSE(r.pending) << c.label;
		EXPECT_FALSE(r.blocked) << c.label;
		EXPECT_EQ(r.looks, 0) << c.label << ": a seam flag was left set";
		EXPECT_EQ(r.death, SIGPIPE) << c.label << ": the next writer did not die of it";
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, IgnoredByTheUserEveryUtilitySaysGnusWordsOnce) {
	const auto trap_ignore = [&] { (void)run("trap '' PIPE"); };
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command, trap_ignore);
		EXPECT_EQ(r.status, c.ignored_status) << c.label;
		EXPECT_EQ(r.err, c.ignored_words) << c.label << ": and no `I/O error` after it";
		EXPECT_FALSE(r.pending) << c.label;
		EXPECT_EQ(r.death, 0) << c.label;
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, IgnoredOnEntryEveryUtilitySaysGnusWordsOnce) {
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command, {}, true);
		EXPECT_EQ(r.status, c.ignored_status) << c.label;
		EXPECT_EQ(r.err, c.ignored_words) << c.label;
		EXPECT_EQ(r.death, 0) << c.label;
	}
}

// The interactive host's own SIG_IGN, which the trap table never saw: what an
// exec'd utility would get is the default, so it is 141 - and silent.
TEST_F(LeshniciUtilitiesGoneReaderTest, TheHostsOwnIgnoreIsStill141ForEveryUtility) {
	const auto host_ignore = [] { (void)::signal(SIGPIPE, SIG_IGN); };
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command, host_ignore);
		EXPECT_EQ(r.status, 141) << c.label;
		EXPECT_EQ(r.err, "") << c.label;
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, ATrapOnPipeDoesNotRunForAUtilitysOwnBrokenPipe) {
	const auto trap = [&] { (void)run("trap 'echo TRAPPED >&2' PIPE"); };
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command, trap);
		EXPECT_EQ(r.status, 141) << c.label;
		EXPECT_EQ(r.err, "") << c.label;
	}
}

TEST_F(LeshniciUtilitiesGoneReaderTest, ASigpipeAlreadyPendingIsNotSwallowedByAnyUtility) {
	const auto pending_already = [] {
		sigset_t pipe_only;
		sigemptyset(&pipe_only);
		sigaddset(&pipe_only, SIGPIPE);
		(void)::pthread_sigmask(SIG_BLOCK, &pipe_only, nullptr);
		(void)::raise(SIGPIPE);
	};
	for (const utility_case& c : every_utility()) {
		const gone_reader_report r = utility_into_gone_reader(c.command, pending_already);
		EXPECT_EQ(r.status, 141) << c.label;
		EXPECT_TRUE(r.pending) << c.label << ": a SIGPIPE pending before the write was swallowed";
		EXPECT_TRUE(r.blocked) << c.label << ": the caller's mask was not left alone";
		EXPECT_EQ(r.death, SIGPIPE) << c.label << ": unblocked, it must still be delivered";
	}
}

// A SIGPIPE NO WRITE CAUSED is the default action, late: `kill -PIPE` landing
// while a utility runs still kills the shell, at the utility's next breath -
// here the follow's next look, after the wait the signal interrupted.
TEST_F(LeshniciUtilitiesGoneReaderTest, AStraySigpipeDuringAUtilityIsStillDeath) {
	write_file("f", "a\n");
	host.steps = {[] { (void)::raise(SIGPIPE); }};
	const gone_reader_report r =
		utility_into_gone_reader("tail -f " + data_file("f"), {}, false, true);
	EXPECT_EQ(r.status, -1) << "the shell answered instead of dying";
	EXPECT_EQ(r.death, SIGPIPE);
}

// THE SHELL'S OWN SIGPIPE (#233). The default action is a handler now, so these
// pin that it still behaves as the default everywhere a leshnici utility is not
// running: `kill -PIPE $$` kills, a trap runs, an ignore spares, and a builtin
// `echo` into a dead pipe ends the loop - bash, zsh and dash, measured.
TEST_F(LeshniciUtilitiesGoneReaderTest, TheShellsOwnSigpipeIsStillTheDefaultAction) {
	EXPECT_EQ(lesh_output(data, "kill -PIPE $$; echo survived"), "");
	EXPECT_EQ(lesh_output(data, "trap \"echo T\" PIPE; kill -PIPE $$; echo survived"),
	          "T\nsurvived\n");
	EXPECT_EQ(lesh_output(data, "trap \"\" PIPE; kill -PIPE $$; echo survived"), "survived\n");
	EXPECT_EQ(lesh_output(data, "while :; do echo y; done | head -1; echo after"), "y\nafter\n");
	EXPECT_EQ(lesh_output(data, "( while :; do echo y; done; echo inner >&2 ) | head -1; "
	                            "echo after"),
	          "y\nafter\n");
}

TEST_F(LeshniciUtilitiesGoneReaderTest, KillPipeEndsANonInteractiveShellWith141) {
	const std::string command =
		"'" LESH_BINARY "' -c 'kill -PIPE $$; echo survived'; echo \"st=$?\"";
	FILE* const pipe = ::popen(command.c_str(), "r");
	ASSERT_NE(pipe, nullptr);
	std::string got;
	char buffer[256];
	for (std::size_t n = 0; (n = std::fread(buffer, 1, sizeof buffer, pipe)) > 0;)
		got.append(buffer, n);
	(void)::pclose(pipe);
	EXPECT_EQ(got, "st=141\n");
}

TEST_F(LeshniciUtilitiesGoneReaderTest, PipefailStillReports141) {
	write_file("q", "a\n");
	EXPECT_EQ(lesh_output(data, "set -o leshnici; set -o pipefail; "
	                            "tail -f -s 0.05 q | head -1; echo \"st=$?\""),
	          "a\nst=141\n");
}

TEST_F(LeshniciUtilitiesFollowTest, ALiveReaderKeepsTheFollowGoingAndLosesNothing) {
	// THE CONTROL: the same pipe with its reader still open. The question must
	// neither end the follow nor take a byte from the pipe.
	write_file("f", "a\n");
	int ends[2] = {-1, -1};
	ASSERT_EQ(::pipe(ends), 0);
	host.steps = {[&] { append("f", "b\n"); }, [&] { append("f", "c\n"); }};
	const std::string err = scratch.file("live_err.txt");
	std::fflush(stdout);
	const int out = ::dup(STDOUT_FILENO);
	(void)::dup2(ends[1], STDOUT_FILENO);
	::close(ends[1]);
	const int status = run("tail -n 0 -f " + data_file("f") + " 2>" + err);
	std::fflush(stdout);
	(void)::dup2(out, STDOUT_FILENO);  // the pipe's last writer closes here
	::close(out);

	std::string got;
	char buffer[64];
	for (ssize_t n = 0; (n = ::read(ends[0], buffer, sizeof buffer)) > 0;)
		got.append(buffer, static_cast<std::size_t>(n));
	::close(ends[0]);
	EXPECT_EQ(status, 130) << "only the interrupt ends a follow whose reader is there";
	EXPECT_EQ(got, "b\nc\n");
	EXPECT_EQ(without_locations(slurp(err)), "");
	EXPECT_EQ(host.intervals.size(), 3u);
	// #217: STANDARD OUTPUT IS IN THE WAIT, after the watch, so a reader that
	// leaves ends a follow that has no deadline at all.
	ASSERT_FALSE(host.woken_by.empty());
	ASSERT_EQ(host.woken_by.front().size(), 2u);
	EXPECT_EQ(host.woken_by.front().back(), STDOUT_FILENO);
}

// ---------------------------------------------------------------------------
// `z` and `leshper import` (#251), over a console the test owns
// ---------------------------------------------------------------------------

namespace {

// The directory store's door, answered by the test: what `z` asked is recorded
// and what it gets is scripted. The store behind the real one is
// `UiDirectoryStore`'s; this is the builtin's branches.
class scripted_directories final : public directory_console {
public:
	outcome answer = outcome::found;
	std::string target;
	std::vector<std::string> asked;
	std::string excluded;
	std::string imported_from = "(none)";

	outcome best(std::span<const std::string_view> words, std::string_view exclude,
	             lesh::tl::small_string& out) override {
		asked.assign(words.begin(), words.end());
		excluded.assign(exclude);
		out.assign(target);
		return answer;
	}
	void list(std::span<const std::string_view> words, lesh::tl::small_string& out) override {
		asked.assign(words.begin(), words.end());
		out += "   4.0 /listed\n";
	}
	bool import_zoxide(std::string_view path, lesh::tl::small_string& line) override {
		imported_from.assign(path);
		line = "zoxide: 1 directories from x: 1 new, 0 raised, 0 unchanged, 0 skipped";
		return true;
	}
	pick_outcome picked = pick_outcome::picked;
	pick_outcome pick(std::span<const std::string_view> words, lesh::tl::small_string& out) override {
		asked.assign(words.begin(), words.end());
		out.assign(target);
		return picked;
	}
};

// `z` cds IN THIS PROCESS, so every case puts the working directory back. An
// earlier case may have left the process in a directory since deleted, where
// getcwd fails on Linux; the temp directory stands in for it then.
std::filesystem::path working_directory_or_temp() {
	std::error_code error;
	std::filesystem::path here = std::filesystem::current_path(error);
	return error ? std::filesystem::temp_directory_path() : here;
}

class LeshniciZTest : public LeshniciBuiltinsTest {
protected:
	std::filesystem::path before = working_directory_or_temp();
	scripted_directories directories;

	void SetUp() override {
		LeshniciBuiltinsTest::SetUp();
		state.mutable_opts().leshnici = true;
	}
	void TearDown() override {
		state.set_directory_console(nullptr);
		std::filesystem::current_path(before);
	}
};

} // namespace

TEST_F(LeshniciZTest, WordsAskTheStoreAndTheAnswerIsCdsToCarryOut) {
	state.set_directory_console(&directories);
	directories.target = data;
	EXPECT_EQ(run("cd " + scratch.dir() + "; z Da TA"), 0);
	EXPECT_EQ(directories.asked, (std::vector<std::string>{"Da", "TA"}));
	EXPECT_EQ(directories.excluded, scratch.dir()) << "the current directory is excluded";
	std::string_view pwd;
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, data);
	ASSERT_TRUE(state.lookup("OLDPWD", pwd));
	EXPECT_EQ(pwd, scratch.dir());

	directories.answer = directory_console::outcome::no_match;
	EXPECT_EQ(capture("z nothing 2>&1; echo \"st=$?\""), "lesh:1:3: z: no match found\nst=1\n");
	directories.answer = directory_console::outcome::only_excluded;
	EXPECT_EQ(capture("z data 2>&1; echo \"st=$?\""),
	          "lesh:1:3: z: you are already in the only match\nst=1\n");
	EXPECT_EQ(capture("z -l a b"), "   4.0 /listed\n");
	EXPECT_EQ(directories.asked, (std::vector<std::string>{"a", "b"}));
}

TEST_F(LeshniciZTest, ThePathFormsAreCdAndNeedNoStore) {
	// No console: a script with `set -o leshnici` has no store, and the forms
	// that are a plain `cd` still work.
	EXPECT_EQ(run("cd " + data + "; z " + scratch.dir()), 0);
	std::string_view pwd;
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, scratch.dir());
	EXPECT_EQ(run("z -"), 0);
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, data);
	EXPECT_EQ(run("z -- " + scratch.dir()), 0);
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, scratch.dir());
	EXPECT_EQ(run("HOME=" + data + "; z"), 0);
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, data);
	// A query has nothing to ask.
	EXPECT_EQ(capture("z somewhere 2>&1; echo \"st=$?\""),
	          "lesh:1:3: z: no directory store in this shell\nst=1\n");
}

TEST_F(LeshniciZTest, ZiAsksForAPickWithItsWordsAndCdsToIt) {
	state.set_directory_console(&directories);
	directories.target = data;
	EXPECT_EQ(run("cd " + scratch.dir() + "; zi -- Da TA"), 0);
	EXPECT_EQ(directories.asked, (std::vector<std::string>{"Da", "TA"}))
		<< "a leading -- only separates";
	std::string_view pwd;
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, data);
	ASSERT_TRUE(state.lookup("OLDPWD", pwd));
	EXPECT_EQ(pwd, scratch.dir());
	EXPECT_EQ(run("zi"), 0);
	EXPECT_TRUE(directories.asked.empty());
}

TEST_F(LeshniciZTest, ZiCancelledStaysAndAnswersOne) {
	state.set_directory_console(&directories);
	directories.target = data;
	ASSERT_EQ(run("cd " + scratch.dir()), 0);
	directories.picked = directory_console::pick_outcome::cancelled;
	EXPECT_EQ(capture("zi 2>&1; echo \"st=$?\""), "st=1\n") << "a cancel is silent";
	std::string_view pwd;
	ASSERT_TRUE(state.lookup("PWD", pwd));
	EXPECT_EQ(pwd, scratch.dir());
	directories.picked = directory_console::pick_outcome::no_match;
	EXPECT_EQ(capture("zi nope 2>&1; echo \"st=$?\""), "lesh:1:3: zi: no match found\nst=1\n");
	directories.picked = directory_console::pick_outcome::no_terminal;
	EXPECT_EQ(capture("zi 2>&1; echo \"st=$?\""), "lesh:1:3: zi: no terminal to pick on\nst=1\n");
}

TEST_F(LeshniciZTest, ZiWithoutAStoreSaysSo) {
	EXPECT_EQ(capture("zi 2>&1; echo \"st=$?\""),
	          "lesh:1:3: zi: no directory store in this shell\nst=1\n");
}

TEST_F(LeshniciZTest, LeshperImportDispatchesBySourceAndNeedsAStore) {
	EXPECT_EQ(capture("leshper import zoxide 2>&1; echo \"st=$?\""),
	          "lesh:1:3: leshper: import zoxide: no directory store in this shell\nst=1\n");
	state.set_directory_console(&directories);
	EXPECT_EQ(capture("leshper import zoxide /some/db.txt 2>&1; echo \"st=$?\""),
	          "zoxide: 1 directories from x: 1 new, 0 raised, 0 unchanged, 0 skipped\nst=0\n");
	EXPECT_EQ(directories.imported_from, "/some/db.txt");
	(void)capture("leshper import zoxide");
	EXPECT_EQ(directories.imported_from, "") << "no PATH: the console looks where zoxide does";
	EXPECT_EQ(capture("leshper import nosuch 2>&1; echo \"st=$?\""),
	          "lesh:1:3: leshper: import: nosuch: no such source\nst=2\n");
	EXPECT_EQ(capture("leshper import 2>&1; echo \"st=$?\""),
	          "lesh:1:3: leshper: import: missing source (atuin or zoxide)\nst=2\n");
	EXPECT_EQ(capture("leshper import zoxide a b 2>&1; echo \"st=$?\""),
	          "lesh:1:3: leshper: import: too many operands\nst=2\n");
}
