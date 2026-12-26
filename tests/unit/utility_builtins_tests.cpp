// umask, ulimit, type, hash and fc (#274, #254), through the real binary.
//
// THROUGH THE BINARY, NOT IN PROCESS, because two of the five change the
// PROCESS: `umask` would leave the test runner creating files with the mask a
// case set, and `ulimit -n 20` with neither -H nor -S lowers the HARD limit,
// which nothing short of root can raise again. A `lesh -c` per case costs one
// fork and keeps every case's damage inside a process that exits.
//
// Every expectation was measured against bash 5.3 on the same machine. Where
// lesh follows dash, zsh or POSIX instead, the case says so and names what bash
// prints.

#include "runtime/command_hash.h"
#include "session_run.h"
#include "temp_path.h"

#include "runtime/shell_state.h"

#include "interactive_signal_guard.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct outcome {
	std::string out;
	std::string err;
	int status = -1;
};

class Utility : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;

	// `lesh -c SCRIPT` in the scratch directory, standard output and standard
	// error kept apart. The script travels in the environment, so nothing has to
	// be quoted for the `sh` popen starts.
	outcome run(const std::string& script, const std::string& options = {}) const {
		const std::string err_path = scratch.file(".stderr");
		::setenv("LESH_UTILITY_SCRIPT", script.c_str(), 1);
		const std::string command = "cd '" + scratch.dir() + "' && '" LESH_BINARY
		                            "' " + options + " -c \"$LESH_UTILITY_SCRIPT\" 2>'" + err_path + "'";
		outcome result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		std::ifstream in{err_path};
		std::ostringstream text;
		text << in.rdbuf();
		result.err = text.str();
		::unsetenv("LESH_UTILITY_SCRIPT");
		return result;
	}

	// Under the bash preset, for the forms and words that are bash's.
	outcome run_bash(const std::string& script) const { return run(script, "--emulate bash"); }

	// A one-line executable script at `dir/name` that prints `word`.
	void tool(const std::string& dir, const std::string& name, const std::string& word) const {
		::mkdir(dir.c_str(), 0755);
		const std::string path = dir + "/" + name;
		std::ofstream{path} << "#!/bin/sh\necho " << word << "\n";
		::chmod(path.c_str(), 0755);
	}
};

using UtilityUmask = Utility;
using UtilityUlimit = Utility;
using UtilityType = Utility;
using UtilityHash = Utility;
using UtilityFc = Utility;

// --- umask ----------------------------------------------------------------

// The defect #274 was opened for: on macOS `umask` ran `/usr/bin/umask` in a
// child, so the shell's mask never changed and this printed 0022.
TEST_F(UtilityUmask, AnOctalMaskIsTheShellsOwn) {
	const outcome r = run("umask 077; umask");
	EXPECT_EQ(r.out, "077\n");
	EXPECT_EQ(r.status, 0);
	// zsh writes the zero of the first digit once, the others four digits.
	EXPECT_EQ(run("umask 0; umask; umask 277; umask").out, "000\n0277\n");
	EXPECT_EQ(run_bash("umask 77; umask").out, "0077\n");
}

TEST_F(UtilityUmask, TheMaskReachesTheFilesTheShellCreates) {
	const outcome r = run("umask 077; : > made; ls -ln made | cut -c1-10");
	EXPECT_EQ(r.out, "-rw-------\n");
}

TEST_F(UtilityUmask, DashSWritesThePermissionsTheMaskLeaves) {
	EXPECT_EQ(run("umask 022; umask -S").out, "u=rwx,g=rx,o=rx\n");
	EXPECT_EQ(run("umask 077; umask -S").out, "u=rwx,g=,o=\n");
}

TEST_F(UtilityUmask, SymbolicModesAreAppliedToTheCurrentMask) {
	const outcome r = run("umask 022; umask u=rwx,g=rx,o=; umask; umask g+w; umask; "
	                      "umask o-x,a+r; umask; umask a=; umask; "
	                      "umask 022; umask g=u; umask; umask 0777; umask +x; umask");
	EXPECT_EQ(r.out, "027\n007\n003\n0777\n002\n0666\n");
	EXPECT_EQ(r.status, 0);
}

TEST_F(UtilityUmask, DashPWritesACommandThatRestoresTheMask) {
	EXPECT_EQ(run("umask 0; umask -p; umask -S -p").out,
	          "umask 000\numask -S u=rwx,g=rwx,o=rwx\n");
}

// dash, zsh and POSIX: `-S` describes the no-operand form's output, so setting
// with it prints nothing. bash prints `u=rwx,g=rx,o=rx` here.
TEST_F(UtilityUmask, SettingUnderDashSIsSilent) {
	EXPECT_EQ(run("umask -S 022; umask").out, "022\n");
}

TEST_F(UtilityUmask, ABadModeFailsWithStatusOneAndLeavesTheMask) {
	const outcome r = run("umask 022; umask 999; echo $?; umask u=q; echo $?; umask");
	EXPECT_EQ(r.out, "1\n1\n022\n");
	EXPECT_NE(r.err.find("umask: 999: octal number out of range"), std::string::npos) << r.err;
	EXPECT_NE(r.err.find("umask: `q': invalid symbolic mode character"), std::string::npos)
		<< r.err;
}

TEST_F(UtilityUmask, AnUnknownOptionIsAUsageError) {
	const outcome r = run_bash("umask -x; echo $?");
	EXPECT_EQ(r.out, "2\n");
	EXPECT_FALSE(r.err.empty());
}

// --- ulimit ---------------------------------------------------------------

// The other half of #274's report: `ulimit -n 20; ulimit -n` printed the
// untouched limit, because the child that set it had exited.
TEST_F(UtilityUlimit, ALimitSetIsTheShellsAndItsChildrens) {
	const outcome r = run("ulimit -n 64; ulimit -n; sh -c 'ulimit -n'");
	EXPECT_EQ(r.out, "64\n64\n");
	EXPECT_EQ(r.status, 0);
}

TEST_F(UtilityUlimit, NoResourceMeansTheFileSize) {
	const outcome r = run("[ \"$(ulimit)\" = \"$(ulimit -f)\" ] && echo same");
	EXPECT_EQ(r.out, "same\n");
}

TEST_F(UtilityUlimit, SoftAndHardAreReadAndSetApart) {
	const outcome r = run("ulimit -Sn 50; ulimit -Hn 60; ulimit -Sn; ulimit -Hn; ulimit -n");
	EXPECT_EQ(r.out, "50\n60\n50\n");
}

// Neither -H nor -S sets both, as bash, zsh and dash do: the hard limit came
// down with the soft one, so raising the soft one past it must fail.
TEST_F(UtilityUlimit, SettingWithNeitherFlagSetsBoth) {
	const outcome r = run("ulimit -n 40; ulimit -Hn; ulimit -Sn 50; echo $?");
	EXPECT_EQ(r.out, "40\n1\n");
	EXPECT_NE(r.err.find("ulimit: open files: cannot modify limit"), std::string::npos) << r.err;
}

// POSIX's 512-byte blocks, dash's and zsh's. bash counts 1024 outside posix
// mode, so under bash both writes below would succeed.
TEST_F(UtilityUlimit, FileSizeBlocksAre512Bytes) {
	const outcome r = run("ulimit -f 4; ulimit -f; head -c 2048 /dev/zero > a; echo $?; "
	                      "trap '' XFSZ; head -c 4096 /dev/zero > b 2>/dev/null; echo $?");
	EXPECT_EQ(r.out.substr(0, 4), "4\n0\n") << r.out;
	EXPECT_NE(r.out.substr(4), "0\n") << "a 4096-byte write fit under `ulimit -f 4`";
}

TEST_F(UtilityUlimit, DashAListsEveryResourceInBashsFormat) {
	const outcome r = run("ulimit -a");
	EXPECT_NE(r.out.find("core file size              (blocks, -c) "), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("open files                          (-n) "), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("stack size                  (kbytes, -s) "), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("cpu time                   (seconds, -t) "), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("pipe size                (512 bytes, -p) "), std::string::npos) << r.out;
#ifdef __linux__
	EXPECT_NE(r.out.find("pending signals                     (-i) "), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("file locks                          (-x) "), std::string::npos) << r.out;
#endif
}

TEST_F(UtilityUlimit, SeveralResourcesAreLabelledInTheOrderAsked) {
	const outcome r = run("ulimit -Sc 0; ulimit -n -c");
	EXPECT_EQ(r.out.rfind("open files                          (-n) ", 0), 0u) << r.out;
	EXPECT_NE(r.out.find("\ncore file size              (blocks, -c) 0\n"), std::string::npos)
		<< r.out;
}

TEST_F(UtilityUlimit, TheWordsHardSoftAndUnlimited) {
	const outcome r = run("ulimit -Sn 30; ulimit -Hn 70; ulimit -Sn hard; ulimit -Sn; "
	                      "ulimit -St unlimited; ulimit -St");
	EXPECT_EQ(r.out, "70\nunlimited\n");
}

TEST_F(UtilityUlimit, ABadNumberIsStatusOneAndABadOptionIsTwo) {
	const outcome r = run_bash("ulimit -n abc; echo $?; ulimit -Q; echo $?; ulimit -p 3; echo $?");
	EXPECT_EQ(r.out, "1\n2\n1\n");
	EXPECT_NE(r.err.find("ulimit: abc: invalid number"), std::string::npos) << r.err;
	EXPECT_NE(r.err.find("ulimit: pipe size: cannot modify limit"), std::string::npos) << r.err;
}

// --- type -----------------------------------------------------------------

// `f(){ :; }; type f` said "not found" (#274): `type` was `/usr/bin/type` in a
// child, which knows none of this shell's aliases or functions.
TEST_F(UtilityType, EachKindInBashsWording) {
	const outcome r = run_bash(
		"shopt -s expand_aliases; alias ll='ls -l'; f() { :; }; type ll f if export cat");
	std::string cat;
	EXPECT_EQ(r.status, 0);
	EXPECT_EQ(r.out.substr(0, r.out.find("cat is ")),
	          "ll is aliased to `ls -l'\n"
	          // The text in lesh's own layout.
	          "f is a function\nf () {\n\t:\n}\n"
	          "if is a shell keyword\n"
	          // bash's wording for a special builtin too; dash says "special".
	          "export is a shell builtin\n");
	EXPECT_NE(r.out.find("cat is /"), std::string::npos) << r.out;
}

TEST_F(UtilityType, DashTWritesOneWordPerName) {
	const outcome r = run("alias ll=ls; f() { :; }; type -t ll if f echo cat nosuch; echo $?");
	EXPECT_EQ(r.out, "alias\nkeyword\nfunction\nbuiltin\nfile\n1\n");
	EXPECT_TRUE(r.err.empty()) << "-t is silent about a name it cannot find: " << r.err;
}

TEST_F(UtilityType, ANameNotFoundIsReportedInOrderAndFailsTheCommand) {
	const outcome r = run_bash("type nosuch echo 2>&1; echo $?");
	EXPECT_NE(r.out.find("type: nosuch: not found\necho is a shell builtin\n1\n"),
	          std::string::npos)
		<< r.out;
}

TEST_F(UtilityType, DashPWritesOnlyFilesAndDashCapitalPSearchesAnyway) {
	const outcome r = run_bash("type -p echo if; echo $?; type -P echo | grep -c /echo");
	EXPECT_EQ(r.out, "0\n1\n");
}

TEST_F(UtilityType, DashAWritesEveryAnswer) {
	const outcome r = run("type -a echo");
	EXPECT_EQ(r.out.rfind("echo is a shell builtin\necho is /", 0), 0u) << r.out;
	EXPECT_EQ(run("type -at echo").out.rfind("builtin\nfile\n", 0), 0u);
}

TEST_F(UtilityType, DashFSkipsFunctions) {
	const outcome r = run_bash("f() { :; }; type -f f; echo $?");
	EXPECT_EQ(r.out, "1\n");
}

TEST_F(UtilityType, AHashedCommandSaysSo) {
	const outcome r = run_bash("cat </dev/null; type cat; type -t cat");
	EXPECT_EQ(r.out.rfind("cat is hashed (/", 0), 0u) << r.out;
	EXPECT_NE(r.out.find(")\nfile\n"), std::string::npos) << r.out;
}

TEST_F(UtilityType, APathIsAnsweredAsGiven) {
	const outcome r = run_bash("type /bin/sh ./missing; echo $?");
	EXPECT_EQ(r.out, "/bin/sh is /bin/sh\n1\n");
	EXPECT_NE(r.err.find("type: ./missing: not found"), std::string::npos) << r.err;
}

// --- hash -----------------------------------------------------------------

TEST_F(UtilityHash, AFreshShellHasAnEmptyTable) {
	const outcome r = run_bash("hash; echo $?");
	EXPECT_EQ(r.out, "hash: hash table empty\n0\n");
}

// `hash -r` was command-not-found (#254).
TEST_F(UtilityHash, DashRIsABuiltin) {
	const outcome r = run("hash -r; echo $?");
	EXPECT_EQ(r.out, "0\n");
	EXPECT_TRUE(r.err.empty()) << r.err;
}

TEST_F(UtilityHash, RunningACommandRemembersItAndCountsItsHits) {
	const outcome r = run_bash("p=$(command -v cat); cat </dev/null; cat </dev/null; "
	                      "[ \"$(hash -t cat)\" = \"$p\" ] && echo same; hash | sed 1q; "
	                      "hash | sed -n 2p | cut -f1");
	EXPECT_EQ(r.out, "same\nhits\tcommand\n   2\n");
}

TEST_F(UtilityHash, NamingACommandRemembersItWithoutAHit) {
	const outcome r = run_bash("hash cat; hash | sed -n 2p | cut -f1; hash nosuch; echo $?");
	EXPECT_EQ(r.out, "   0\n1\n");
	EXPECT_NE(r.err.find("hash: nosuch: not found"), std::string::npos) << r.err;
}

TEST_F(UtilityHash, BuiltinsFunctionsAndPathsAreNotRememberedAndNotErrors) {
	const outcome r = run_bash("f() { :; }; hash echo f /bin/sh; echo $?; hash");
	EXPECT_EQ(r.out, "0\nhash: hash table empty\n");
}

// bash's `-d`; in the lesh and zsh presets it is a named directory (#444).
TEST_F(UtilityHash, DashRAndDashDForget) {
	const outcome r = run("emulate bash; cat </dev/null; sed q </dev/null; hash -d cat; hash -t cat; echo $?; "
	                      "hash -r; hash; hash -d sed; echo $?");
	EXPECT_EQ(r.out, "1\nhash: hash table empty\n1\n");
}

// #418: rehash and zcompile are zsh's names.
TEST_F(UtilityHash, TheShAndBashPresetsHaveNoRehash) {
	for (const char* shell : {"sh", "bash"}) {
		const outcome r = run(std::string{"emulate "} + shell +
		                      "; rehash 2>/dev/null; echo $?; zcompile x 2>/dev/null; echo $?");
		EXPECT_EQ(r.out, "127\n127\n") << shell;
	}
}

// #444: neither dash nor bash has them, and a name given before the `emulate`
// is not read after it.
TEST_F(UtilityHash, TheShAndBashPresetsHaveNoNamedDirectories) {
	for (const char* shell : {"sh", "bash"}) {
		const outcome r = run("hash -d a=/x; emulate " + std::string{shell} +
		                      "; foo=/tmp; echo ~a ~foo; unhash -d a; echo $?");
		EXPECT_EQ(r.out, "~a ~foo\n127\n") << shell;
	}
}

// The same presets have no math functions, whatever zsh's named before.
TEST_F(UtilityHash, TheShAndBashPresetsHaveNoMathFunctions) {
	const outcome r = run("functions -M f; f() { ((4)); }; emulate bash; echo $((f(1))); echo no");
	EXPECT_EQ(r.out, "");
	EXPECT_NE(r.err.find("unexpected character"), std::string::npos) << r.err;
	EXPECT_NE(run("emulate bash; functions -M f; echo $?").err.find("not supported"), std::string::npos);
}

// Interactive zsh names the parameter or the user a `~name` found, so a path
// is shortened to it from then on; the entry follows the parameter.
TEST(NamedDirectories, AnInteractiveShellRemembersWhatATildeFound) {
	const lesh::testing::interactive_disposition_guard signals;
	lesh::runtime::shell_state state;
	(void)state.set("proj", "/usr/lib");
	std::string_view path;
	ASSERT_TRUE(state.home_directory_of("proj", path));
	EXPECT_EQ(path, "/usr/lib");
	EXPECT_TRUE(state.named_directories().empty());
	state.set_interactive(true);
	ASSERT_TRUE(state.home_directory_of("proj", path));
	EXPECT_EQ(state.directory_base_of("/usr/lib/x", "/home").name, "proj");
	(void)state.set("proj", "/opt/local/");
	EXPECT_EQ(state.directory_base_of("/usr/lib/x", "/home").name, "");
	EXPECT_EQ(state.directory_base_of("/opt/local/x", "/home").path, "/opt/local");
	(void)state.unset("proj");
	EXPECT_TRUE(state.named_directories().empty());
	ASSERT_TRUE(state.home_directory_of("root", path));
	EXPECT_EQ(state.named_directories().size(), 1u);
}

TEST_F(UtilityHash, DashPAssignsAPathThatTheSearchThenUses) {
	const outcome r = run("hash -p \"$(command -v cat)\" mycat; echo through | mycat; "
	                      "hash -l | grep -c 'hash -p /.* mycat'");
	EXPECT_EQ(r.out, "through\n1\n");
}

TEST_F(UtilityHash, ChangingPathEmptiesTheTable) {
	const outcome r = run_bash("cat </dev/null; PATH=\"/nonexistent:$PATH\"; hash");
	EXPECT_EQ(r.out, "hash: hash table empty\n");
}

// POSIX: any assignment to PATH forgets the table, even one that keeps the value.
TEST_F(UtilityHash, AssigningPathItsOwnValueEmptiesTheTable) {
	const outcome r = run_bash("cat </dev/null; PATH=\"$PATH\"; hash");
	EXPECT_EQ(r.out, "hash: hash table empty\n");
}

TEST_F(UtilityHash, APrefixPathAssignmentIsNotAnsweredFromTheTable) {
	const outcome r = run("cat </dev/null; PATH=/nonexistent cat </dev/null; echo $?");
	EXPECT_EQ(r.out, "127\n");
}

// The table is a hint: a remembered file that has gone falls back to the
// search, which finds where it went (bash's `checkhash`, always on).
TEST_F(UtilityHash, ARememberedFileThatMovedIsFoundWhereItWent) {
	tool(scratch.file("a"), "tool", "found");
	::mkdir(scratch.file("b").c_str(), 0755);
	const outcome r = run("PATH=\"$PWD/a:$PWD/b:$PATH\"; tool; mv a/tool b/tool; tool; "
	                      "hash -t tool");
	EXPECT_EQ(r.out, "found\nfound\n" + scratch.file("a") + "/tool\n");
}

// Every hashing shell's answer: a command installed EARLIER in PATH is not seen
// until `hash -r`.
TEST_F(UtilityHash, ShadowingIsSeenAfterDashR) {
	tool(scratch.file("late"), "tool", "late");
	::mkdir(scratch.file("early").c_str(), 0755);
	const outcome r = run("PATH=\"$PWD/early:$PWD/late:$PATH\"; tool; "
	                      "printf '#!/bin/sh\\necho early\\n' > early/tool; chmod +x early/tool; "
	                      "tool; hash -r; tool");
	EXPECT_EQ(r.out, "late\nlate\nearly\n");
}

TEST_F(UtilityHash, ARelativePathElementIsNeverRemembered) {
	tool(scratch.file("bin"), "tool", "relative");
	const outcome r = run_bash("PATH=\"bin:$PATH\"; tool; hash");
	EXPECT_EQ(r.out, "relative\nhash: hash table empty\n");
}

// The table keeps the order names were remembered in (#350 stage 4); the
// listing sorts, as it did when the table was a node map in hash order.
TEST_F(UtilityHash, TheListingIsSortedByName) {
	const outcome r = run_bash("hash -p /x/zz zz; hash -p /x/aa aa; hash -p /x/mm mm; hash -l; hash");
	EXPECT_EQ(r.out, "hash -p /x/aa aa\nhash -p /x/mm mm\nhash -p /x/zz zz\n"
	                 "hits\tcommand\n   0\t/x/aa\n   0\t/x/mm\n   0\t/x/zz\n");
}

// `hash -r NAME`: the table is emptied, every pathname with it, and the same
// call then searches for NAME and remembers it afresh.
TEST_F(UtilityHash, DashRWithANameEmptiesThenRemembersIt) {
	const outcome r = run_bash("p=$(command -v sed); cat </dev/null; hash -r sed; "
	                      "hash | sed 1d | cut -f2 | { read -r one; [ \"$one\" = \"$p\" ] && echo sed; }; "
	                      "hash -t cat; echo $?");
	EXPECT_EQ(r.out, "sed\n1\n");
}

// What the executor and the forked child read: the pathname `find` returns
// stays where it is while other names are remembered, and goes with `hash -r`.
TEST(HashTable, ARememberedPathnameStaysPutWhileTheTableGrows) {
	lesh::runtime::command_hash table;
	table.assign("first", "/somewhere/first", "/p");
	const char* const before = table.find("first", "/p");
	ASSERT_NE(before, nullptr);
	for (int i = 0; i < 500; ++i) {
		const std::string name = "n" + std::to_string(i);
		table.assign(name, "/somewhere/" + name, "/p");
	}
	EXPECT_EQ(table.find("first", "/p"), before);
	EXPECT_STREQ(before, "/somewhere/first");
	EXPECT_STREQ(table.find("n499", "/p"), "/somewhere/n499");
	table.assign("first", "/x", "/p");
	EXPECT_EQ(table.find("first", "/p"), before) << "a shorter reassignment reuses the block";
	EXPECT_STREQ(before, "/x");
	table.clear();
	EXPECT_EQ(table.find("first", "/p"), nullptr);
	EXPECT_TRUE(table.empty("/p"));
	EXPECT_EQ(table.find("n0", "/other"), nullptr) << "another $PATH misses";
}

// --- fc, non-interactive --------------------------------------------------

// No history outside an interactive shell, and bash's answers to that.
TEST_F(UtilityFc, WithNoHistoryListingAndEditingDoNothing) {
	const outcome r = run_bash("fc -l; echo $?; fc -e true; echo $?; fc; echo $?");
	EXPECT_EQ(r.out, "0\n0\n0\n");
	EXPECT_TRUE(r.err.empty()) << r.err;
}

TEST_F(UtilityFc, WithNoHistoryDashSFindsNoCommand) {
	const outcome r = run_bash("fc -s; echo $?; fc -s a=b; echo $?");
	EXPECT_EQ(r.out, "1\n1\n");
	EXPECT_NE(r.err.find("fc: no command found"), std::string::npos) << r.err;
}

TEST_F(UtilityFc, AnUnknownOptionIsAUsageError) {
	const outcome r = run_bash("fc -x; echo $?");
	EXPECT_EQ(r.out, "2\n");
}

} // namespace
