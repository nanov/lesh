// The `path` builtin (#502): PATH's entries, and paths as text. That a script
// written for zsh notices nothing of it is tests/spec_zsh_native/path_name.spec.
// What the text half prints and answers was compared with fish 4.9's on some
// thousands of random paths; the tables here are the cases that taught something.

#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

using namespace lesh::runtime;

namespace {

class PathBuiltin : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM}, _pipe{SIGPIPE};

	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE})
			(void)std::signal(signo, SIG_DFL);
	}
	void write(const std::string& name, const std::string& text) const {
		std::ofstream{scratch.file(name), std::ios::binary} << text;
	}
	// `script` in a lesh of its own, stdout and stderr together. The scratch
	// folder is the working directory and HOME, and reads `~` in the answer.
	std::string lesh(const std::string& script, const std::string& arguments = "-f") const {
		const std::string dir = scratch.dir();
		write("script", script);
		std::string out = lesh::testing::run_in_session(
			"cd '" + dir + "' && exec 2>&1 </dev/null; HOME='" + dir + "' XDG_CONFIG_HOME='" + dir +
			"/c' PATH=/usr/bin:/bin; export HOME XDG_CONFIG_HOME PATH; exec '" LESH_BINARY "' " +
			arguments + " ./script").out;
		for (size_t at; (at = out.find(dir)) != std::string::npos;)
			out.replace(at, dir.size(), "~");
		return out;
	}
	// `path WORDS` and its status.
	std::string answer(const std::string& words) const {
		return lesh("path " + words + "; echo \"=$?\"");
	}
};

class PathBuiltinLane : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	struct counts {
		uint64_t in_process, in_layer, forked;
		bool operator==(const counts&) const = default;
	};
	counts run(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		(void)ex.run(lesh::syntax::parse(pool, source, &state));
		return {ex.captured_in_process(), ex.captured_in_layer(), ex.forked_out_of_layer()};
	}
	std::string value_of(std::string_view name) const {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}
};

} // namespace

// --- PATH's entries ----------------------------------------------------------

TEST_F(PathBuiltin, PrependPutsTheFoldersInFrontInTheOrderGiven) {
	EXPECT_EQ(lesh("PATH=/a:/b::/a; path prepend /x /b /x; print $? $PATH; path prepend /b /x; print $PATH"),
	          "0 /x:/b:/a::/a\n/b:/x:/a::/a\n");
}

TEST_F(PathBuiltin, AppendLeavesAFolderWhereItIs) {
	EXPECT_EQ(lesh("PATH=/a:/b; path append /a /c /c /d; print $? $PATH"), "0 /a:/b:/c:/d\n");
}

TEST_F(PathBuiltin, RemoveTakesEveryEntryThatIsEqual) {
	EXPECT_EQ(lesh("PATH=/a:/b:/a/:/a::/c; path remove /a /nowhere; print $? $PATH; path remove ''; "
	               "print $PATH; path remove /b /a/ /c; print \"[$PATH]\""),
	          "0 /b:/a/::/c\n/b:/a/:/c\n[]\n");
}

TEST_F(PathBuiltin, HasAnswersAndPrintsNothing) {
	EXPECT_EQ(lesh("PATH=/a:/b/; path has /a; print $?; path has /b; print $?; path has ''; print $?"),
	          "0\n1\n1\n");
}

TEST_F(PathBuiltin, ATildeIsTheHomeFolderInQuotesToo) {
	EXPECT_EQ(lesh("PATH=/a; path prepend '~/bin' \"~\" '~root'; print $PATH; path has \"$HOME/bin\"; "
	               "print $?; path remove '~/bin' '~'; print $PATH"),
	          "~/bin:~:~root:/a\n0\n~root:/a\n");
}

TEST_F(PathBuiltin, AnotherListIsNamed) {
	EXPECT_EQ(lesh("M=/m; path prepend -v M /n; path append -vNEW -- -x; print $M $NEW $PATH; "
	               "path has -v M /n; print $?; typeset -p M NEW"),
	          "/n:/m -x /usr/bin:/bin\n0\ntypeset M=/n:/m\ntypeset NEW=-x\n");
}

TEST_F(PathBuiltin, TheWriteIsTheAssignmentsOwn) {
	write("one", "echo one\n");
	EXPECT_EQ(lesh("path prepend /zz; print $path[1] $#path; path=(/q $path); path remove /q; print $PATH"),
	          "/zz 3\n/zz:/usr/bin:/bin\n");
	// The command hash goes, and only when PATH changes.
	EXPECT_EQ(lesh("ls >/dev/null; path append /bin; hash; path append /zz; hash; print end"),
	          "ls=/bin/ls\nend\n");
	// Still exported, and the variable of a function is that function's.
	EXPECT_EQ(lesh("path append /zz; /bin/sh -c 'echo $PATH'; f() { local PATH=/l; path append /m; "
	               "print $PATH; }; f; print $PATH"),
	          "/usr/bin:/bin:/zz\n/l:/m\n/usr/bin:/bin:/zz\n");
	// -U on the array leaves a repeat a scalar assignment brings, as in zsh; -U on
	// PATH takes it out.
	for (const std::string name : {"path", "PATH"})
		EXPECT_EQ(lesh("PATH=/a:/b:/a; typeset -U " + name + "; PATH=/a:/b:/a; path prepend /b; print $PATH"),
		          lesh("PATH=/a:/b:/a; typeset -U " + name + "; PATH=/b:/a:/a; print $PATH")) << name;
}

TEST_F(PathBuiltin, AReadonlyListIsRefusedOnlyWhenItWouldChange) {
	EXPECT_EQ(lesh("typeset -r R=/a:/b; path prepend -v R /a; print $?; path remove -v R /c; print $?; "
	               "path prepend -v R /b"),
	          "0\n0\n./script:1: read-only variable: R\n");
}

TEST_F(PathBuiltin, TheEnvFileMayUseIt) {
	std::filesystem::create_directories(scratch.file("c/lesh"));
	write("c/lesh/env", "path prepend ~/.local/bin\n");
	EXPECT_EQ(lesh("print $PATH", ""), "~/.local/bin:/usr/bin:/bin\n");
}

TEST_F(PathBuiltin, AWrongUseIsStatusTwo) {
	for (const auto& [words, said] : {
	         std::pair{"", "path: missing subcommand"}, std::pair{"foo", "path: foo: no such subcommand"},
	         std::pair{"prepend", "path prepend: missing folder"},
	         std::pair{"has", "path has: missing folder"},
	         std::pair{"has a b", "path has: too many operands"},
	         std::pair{"append /a:/b", "path append: /a:/b: a colon cannot be in an entry"},
	         std::pair{"prepend ''", "path prepend: an empty name is no folder"},
	         std::pair{"has -v 1x a", "path has: 1x: not a variable name"},
	         std::pair{"has -v path a", "path has: path: an array, not a list with colons"},
	         std::pair{"has -k a", "bad option: -k"}, std::pair{"dirname -x a", "bad option: -x"},
	         std::pair{"filter -t nothing a", "nothing"}, std::pair{"sort --key size a", "size"},
	         std::pair{"change-extension", "path change-extension: missing"}}) {
		const std::string out = answer(words);
		EXPECT_NE(out.find(said), std::string::npos) << words << ": " << out;
		EXPECT_NE(out.find("=2\n"), std::string::npos) << words << ": " << out;
	}
}

// --- paths as text ------------------------------------------------------------

TEST_F(PathBuiltin, TextFollowsFish) {
	for (const auto& [words, want] : {
	         std::pair{"basename a/b /c.d/ / '' x", "b\nc.d\n/\nx\n=0\n"},
	         std::pair{"basename x", "x\n=0\n"},  // fish: 1
	         std::pair{"basename -E a/b.c .d ../e.", "b\n.d\ne\n=0\n"},
	         std::pair{"dirname a/b a /a // //a /", "a\n.\n/\n//\n/\n/\n=0\n"},
	         std::pair{"extension a.b/c a.b .a a.", "\n.b\n\n.\n=0\n"},
	         std::pair{"extension a", "\n=1\n"},
	         std::pair{"change-extension mp3 a.b c", "a.mp3\nc.mp3\n=0\n"},
	         std::pair{"change-extension '' a.b.c d", "a.b\nd\n=0\n"},
	         std::pair{"normalize -- a//b/../c/ -x ''", "a/c\n./-x\n=0\n"},
	         std::pair{"normalize /../a", "/a\n=0\n"},
	         std::pair{"sort a10 a9 B b", "a9\na10\nB\nb\n=0\n"},
	         std::pair{"sort -r a9 a10", "a10\na9\n=0\n"},
	         std::pair{"sort -u --key basename x/a y/a z/b", "x/a\nz/b\n=0\n"},
	         std::pair{"basename -q a/b", "=0\n"}, std::pair{"basename", "=1\n"}, std::pair{"extension -q a", "=1\n"}})
		EXPECT_EQ(answer(words), want) << words;
}

// fish answers 1 when no path changes; here an answer is no failure.
TEST_F(PathBuiltin, AnAnswerIsStatusZeroEvenWhenNothingChanged) {
	for (const auto& [words, want] : {
	         std::pair{"basename / .", "/\n.\n=0\n"}, std::pair{"basename -q x", "=0\n"},
	         std::pair{"basename ''", "=1\n"}, std::pair{"basename -q ''", "=1\n"},
	         std::pair{"dirname / .", "/\n.\n=0\n"}, std::pair{"dirname -q .", "=0\n"},
	         std::pair{"dirname '' ''", "=1\n"}, std::pair{"normalize a /", "a\n/\n=0\n"},
	         std::pair{"normalize ''", "=1\n"}, std::pair{"normalize -q a /", "=1\n"},
	         std::pair{"normalize -q a b//c", "=0\n"}})
		EXPECT_EQ(answer(words), want) << words;
	EXPECT_EQ(lesh("echo x | path basename; echo $?; echo x | path basename -q; echo $?; "
	               "echo x | path normalize -q; echo $?"),
	          "x\n0\n0\n1\n");
}

// fish 4.9 takes the last dot of `b.c/` for the place to cut in `b.c`.
TEST_F(PathBuiltin, AnExtensionBeforeATrailingSlash) {
	EXPECT_EQ(answer("extension a/b.c/ b.c//"), ".c\n.c\n=0\n");
	EXPECT_EQ(answer("change-extension d a/b.c/ b.c//"), "a/b.d\nb.d\n=0\n");
}

TEST_F(PathBuiltin, FilesAreAsked) {
	std::filesystem::create_directories(scratch.file("d/sub"));
	write("d/f", "x");
	std::filesystem::create_symlink("d", scratch.file("ld"));
	std::filesystem::create_symlink("nowhere", scratch.file("broken"));
	EXPECT_EQ(answer("filter d d/f ld nosuch broken"), "d\nd/f\nld\n=0\n");
	EXPECT_EQ(answer("filter -d d d/f ld"), "d\nld\n=0\n");
	EXPECT_EQ(answer("filter -t link,file d d/f ld"), "d/f\nld\n=0\n");
	EXPECT_EQ(answer("filter -v d nosuch"), "nosuch\n=0\n");
	EXPECT_EQ(answer("filter -x d/f"), "=1\n");
	EXPECT_EQ(answer("is -f d/f nosuch"), "=0\n");
	EXPECT_EQ(answer("is --all d/f nosuch"), "=1\n");
	EXPECT_EQ(answer("resolve ld/f ld/../none/./x"), "~/d/f\n~/none/x\n=0\n");
	EXPECT_EQ(lesh("[[ $(path mtime d/f) -gt 1000000000 ]] && [[ $(path mtime -R d/f) -lt 1000 ]] && print ok"),
	          "ok\n");
}

TEST_F(PathBuiltin, PathsComeFromStandardInput) {
	EXPECT_EQ(lesh(R"(printf 'a/b\nc/d' | path basename; echo $?
printf 'a/b\0c\nd/e\0' | path basename -Z | od -An -c | tr -d ' \n'; echo
printf 'x\n' | path basename a/y
while read -r l; do path basename $l; done <<< $'a/b\nc/d'
path basename </dev/null; echo $?)"),
	          "b\nd\n0\nb\\0e\\0\ny\nb\nd\n1\n");
}

// --- the name --------------------------------------------------------------------

TEST_F(PathBuiltin, OnlyTheLeshPresetHasIt) {
	EXPECT_EQ(lesh("whence -w path; command -v path; print $+builtins[path]"),
	          "path: builtin\npath\n1\n");
	for (const char* shell : {"sh", "bash", "zsh", "ksh"})
		EXPECT_EQ(lesh("PATH=; path basename a/b >/dev/null 2>&1; echo $?",
		               std::string{"--emulate "} + shell),
		          "127\n") << shell;
}

TEST_F(PathBuiltin, AFunctionAndAnAliasWin) {
	EXPECT_EQ(lesh("path() { echo mine $*; }; path has x; echo $(path dirname a/b); builtin path "
	               "basename a/b; unfunction path; path basename a/c\nalias path='echo alias'\npath has x"),
	          "mine has x\nmine dirname a/b\nb\nc\nalias has x\n");
	EXPECT_EQ(lesh("disable path; path has x 2>/dev/null; echo $?; enable path; path basename a/b"),
	          "127\nb\n");
}

TEST_F(PathBuiltin, TheUsageLineNamesEverySubcommand) {
	std::string_view usage;
	for (const auto& one : kBuiltinRegistry)
		if (one.name == "path")
			usage = one.synopsis;
	for (const auto& one : path_commands()) {
		EXPECT_NE(usage.find(one.name), std::string_view::npos) << one.name;
		EXPECT_FALSE(one.description.empty()) << one.name;
	}
}

// --- no process ----------------------------------------------------------------

TEST_F(PathBuiltinLane, ACaptureOfItIsRunInTheShell) {
	EXPECT_EQ(run("f='a b/c.d'; x=$(path dirname \"$f\")"), (counts{1, 0, 0}));
	EXPECT_EQ(value_of("x"), "a b");
	EXPECT_EQ(run("x=$(path sort b a)"), (counts{1, 0, 0}));
	EXPECT_EQ(run("x=$(path filter -d / /nosuch)"), (counts{1, 0, 0}));
	EXPECT_EQ(value_of("x"), "/");
	EXPECT_EQ(run("x=$(path has /nosuch || path basename a/b)"), (counts{0, 1, 0}));
	EXPECT_EQ(value_of("x"), "b");
}

// What it assigns is undone with the layer, and what it reads is the body's.
TEST_F(PathBuiltinLane, WhatAssignsOrReadsRunsInTheLayer) {
	EXPECT_EQ(run("L=/a; x=$(path prepend -v L /b; echo $L)"), (counts{0, 1, 0}));
	EXPECT_EQ(value_of("x"), "/b:/a");
	EXPECT_EQ(value_of("L"), "/a");
	EXPECT_EQ(run("x=$(path prepend -v L /b)"), (counts{0, 1, 0}));
	EXPECT_EQ(value_of("L"), "/a");
	EXPECT_EQ(run("x=$(path basename <<< a/b)").forked, 0u);
	EXPECT_EQ(value_of("x"), "b");
}

// The file fd 1 is, is the shell's there and the pipe in a child (#432).
TEST_F(PathBuiltinLane, AQuestionAboutStandardOutputForks) {
	const counts seen = run("x=$(path is -t fifo /dev/stdout && echo yes)");
	EXPECT_EQ(seen.in_process, 0u);
	EXPECT_EQ(seen.forked, 1u);
	EXPECT_EQ(value_of("x"), "yes");
}
