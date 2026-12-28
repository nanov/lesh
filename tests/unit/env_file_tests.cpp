// lesh's env file (#355): `~/.config/lesh/env`, which every lesh in the lesh
// preset reads first. What it shares with zsh's .zshenv is compared with zsh in
// tests/spec_zsh_native/env_file.spec; here is what is lesh's own.
//
// Every case runs the real binary, since main is what reads the file. None of
// them lets the file start lesh: the count that stops such a file is set by hand,
// so a mistake in it cannot start shells without end.

#include "interactive_signal_guard.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

class EnvFile : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM}, _pipe{SIGPIPE};

	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE})
			(void)std::signal(signo, SIG_DFL);
		std::filesystem::create_directories(scratch.file("c/lesh"));
	}
	[[nodiscard]] std::string env() const { return scratch.file("c/lesh/env"); }
	void write(const std::string& path, const std::string& text) const {
		std::ofstream{path, std::ios::binary} << text;
	}
	void env_says(const std::string& text) const { write(env(), text); }

	// `$L` is lesh, in the scratch folder, which is HOME; stdout and stderr
	// together, the folder's name taken out.
	std::string sh(const std::string& command) const {
		const std::string dir = scratch.dir();
		std::string out = lesh::testing::run_in_session(
			"cd '" + dir + "' && exec 2>&1 </dev/null; L='" LESH_BINARY "'; HOME='" + dir +
			"' XDG_CONFIG_HOME='" + dir + "/c' PATH=/usr/bin:/bin; export HOME XDG_CONFIG_HOME PATH; " +
			command).out;
		for (size_t at; (at = out.find(dir)) != std::string::npos;)
			out.replace(at, dir.size(), "~");
		return out;
	}
};

} // namespace

TEST_F(EnvFile, OnlyTheLeshPresetReadsIt) {
	env_says("echo env\n");
	EXPECT_EQ(sh("$L -c 'echo on'"), "env\non\n");
	for (const char* preset : {"sh", "bash", "zsh", "ksh"})
		EXPECT_EQ(sh(std::string{"$L --emulate "} + preset + " -c 'echo on'"), "on\n") << preset;
	for (const char* name : {"sh", "bash", "zsh"})
		EXPECT_EQ(sh(std::string{"ln -s \"$L\" "} + name + "; ./" + name + " -c 'echo on'"), "on\n")
			<< name;
	EXPECT_EQ(sh("$L -f -c 'echo on'; $L -o norcs -c 'echo on'"), "on\non\n");
}

TEST_F(EnvFile, WhereItIs) {
	std::filesystem::create_directories(scratch.file(".config/lesh"));
	write(scratch.file(".config/lesh/env"), "echo home\n");
	env_says("echo xdg\n");
	EXPECT_EQ(sh("$L -c :"), "xdg\n");
	EXPECT_EQ(sh("unset XDG_CONFIG_HOME; $L -c :"), "home\n");
	EXPECT_EQ(sh("XDG_CONFIG_HOME=c $L -c :"), "home\n") << "a relative one does not count";
	EXPECT_EQ(sh("unset XDG_CONFIG_HOME HOME; $L -c 'echo on'"), "on\n");
}

// zsh leaves the file's last status, last word and arguments behind; a mistake in
// lesh's file reaches no script.
TEST_F(EnvFile, LeavesNothingBehindForTheScript) {
	const std::string clean = sh("$L -c 'echo \"$? $_ $0 $# $* $LINENO [$pipestatus] $-\"' name a b");
	for (const char* text : {
			 "false", "nosuchcommand 2>/dev/null", "return 3", "false | true", "set -- p q r", "shift",
			 "0=other", "echo $_ last >/dev/null", "set -e", "set -n", "set -e; false",
			 "\n\n\n(exit 4)", "f() { return 5; }; f", ": ${nope?} 2>/dev/null"}) {
		env_says("exec 9>&2 2>/dev/null\n" + std::string{text} + "\n");
		EXPECT_EQ(sh("$L -c 'echo \"$? $_ $0 $# $* $LINENO [$pipestatus] $-\"' name a b"), clean) << text;
	}
	env_says("set -e\n");
	EXPECT_EQ(sh("$L -c 'false; echo on'; $L -e -c 'false; echo on'; echo $?"), "on\n1\n")
		<< "the command line's own -e stays";
}

TEST_F(EnvFile, AnErrorNamesTheFileAndItsLine) {
	env_says(":\n: ${nope?missing}\necho not here\n");
	EXPECT_EQ(sh("$L -c 'echo on'"), "~/c/lesh/env:2: nope: missing\non\n");
	env_says(":\nif true; then\n");
	const std::string said = sh("$L -c 'echo on'");
	EXPECT_EQ(said.find("~/c/lesh/env:3: parse error"), 0u) << said;
	EXPECT_NE(said.find("\non\n"), std::string::npos) << said;
}

TEST_F(EnvFile, RepeatsInPathGoOnce) {
	const std::string show = "$L -c 'echo $PATH'";
	env_says("export PATH=\"$HOME/b:$PATH\"\n");
	EXPECT_EQ(sh("PATH=/usr/bin:/bin:/usr/bin " + show), "~/b:/usr/bin:/bin\n");
	EXPECT_EQ(sh("$L -c '$0 -c '\\''$0 -c \"echo \\$PATH\"'\\'' $0' $L"), "~/b:/usr/bin:/bin\n")
		<< "three lesh deep";
	env_says("PATH=/a::/b:/a::/a/:\n");
	EXPECT_EQ(sh(show), "/a::/b:/a/\n") << "an empty entry is one too, and /a/ is not /a";
	env_says("PATH=/a:/aa:/a\n");
	EXPECT_EQ(sh("$L -c 'PATH=$PATH:/a:/a; echo $PATH'"), "/a:/aa:/a:/a\n") << "once, not from then on";
	env_says("PATH=::\n");
	EXPECT_EQ(sh(show), "::\n") << "an empty $PATH would be something else";
	env_says("typeset -r PATH=/a:/a\n");
	EXPECT_EQ(sh(show), "/a:/a\n");
	std::filesystem::remove(env());
	EXPECT_EQ(sh("PATH=/usr/bin:/bin:/usr/bin " + show), "/usr/bin:/bin:/usr/bin\n") << "no file";
}

// Not one of these may hold the shell up.
TEST_F(EnvFile, WhatIsNoFileCountsAsNone) {
	ASSERT_EQ(::mkfifo(env().c_str(), 0600), 0);
	EXPECT_EQ(sh("$L -c 'echo on'"), "on\n") << "a FIFO";
	std::filesystem::remove(env());
	std::filesystem::create_directory(env());
	EXPECT_EQ(sh("$L -c 'echo on'"), "on\n") << "a folder";
	std::filesystem::remove(env());
	for (const char* to : {"/dev/zero", "/dev/null", "/no/such/file"}) {
		std::filesystem::create_symlink(to, env());
		EXPECT_EQ(sh("$L -c 'echo on'"), "on\n") << to;
		std::filesystem::remove(env());
	}
	if (::geteuid() != 0) {
		env_says("echo env\n");
		ASSERT_EQ(::chmod(env().c_str(), 0), 0);
		EXPECT_EQ(sh("$L -c 'echo on'"), "on\n") << "unreadable";
	}
}

// The shell with another group's rights than its user's: a copy that only its owner
// may run, in another group the owner is in anyway, so it gives nobody anything.
TEST_F(EnvFile, AShellWithOtherRightsThanItsUsersDoesNotReadIt) {
	env_says("echo env\n");
	gid_t groups[64];
	const int count = ::getgroups(64, groups);
	const std::string copy = scratch.file("lesh");
	std::filesystem::copy_file(LESH_BINARY, copy);
	ASSERT_EQ(::chmod(copy.c_str(), 0700), 0);
	EXPECT_EQ(sh("./lesh -c 'echo on'"), "env\non\n") << "the copy as it is";
	for (int i = 0; i < count; ++i) {
		if (groups[i] == ::getgid() || ::chown(copy.c_str(), static_cast<uid_t>(-1), groups[i]) != 0 ||
		    ::chmod(copy.c_str(), 02700) != 0)
			continue;
		if (sh("./lesh -f -c '[ $GID = $EGID ] || echo other'") != "other\n")
			continue;
		EXPECT_EQ(sh("./lesh -c 'echo on'"), "on\n");
		return;
	}
	GTEST_SKIP() << "no group to give it, or a file system without setgid";
}

// The file starting lesh: read once more inside itself, and then no more.
TEST_F(EnvFile, AFileThatStartsLeshIsStopped) {
	env_says("echo \"env $LESH_ENV_DEPTH\"; /usr/bin/env | grep LESH_ENV\n");
	EXPECT_EQ(sh("$L -c 'echo \"on [$LESH_ENV_DEPTH]\"; /usr/bin/env | grep LESH_ENV'"),
	          "env 1\nLESH_ENV_DEPTH=1\non []\n");
	EXPECT_EQ(sh("LESH_ENV_DEPTH=1 $L -c 'echo \"on [$LESH_ENV_DEPTH]\"'"),
	          "env 2\nLESH_ENV_DEPTH=2\non []\n");
	EXPECT_EQ(sh("LESH_ENV_DEPTH=2 $L -c 'echo \"on [$LESH_ENV_DEPTH]\"'"),
	          "lesh: ~/c/lesh/env: starts lesh, which reads it again; stopped (use `lesh -f' there)\non []\n");
}

// #330, #420, #290, #331: whichever way a lesh starts, the file is read once by
// each lesh and by nothing that is not one.
TEST_F(EnvFile, EveryLaneReadsItAlike) {
	env_says("echo env $# $*; f() { echo f; }; export E=e; u=1\n");
	write(scratch.file("s"), "echo script $# $* $E u=$u; f; (f); x=$(f); echo $x; f | cat\n");
	write(scratch.file("t"), std::string{"#!"} + LESH_BINARY + " -f\necho t $E u=$u\n");
	ASSERT_EQ(::chmod(scratch.file("s").c_str(), 0755), 0);
	ASSERT_EQ(::chmod(scratch.file("t").c_str(), 0755), 0);
	const std::string script = "env 1 x\nscript 1 x e u=1\nf\nf\nf\nf\n";
	const std::string want = "env 0\n" + script + "t e u=\n" + script + "last\n";
	for (const char* lane : {"", "LESH_SCRIPT=exec ", "LESH_SPAWN=fork ", "LESH_LAST=wait ",
	                         "LESH_SUBSHELL=fork "})
		EXPECT_EQ(sh(std::string{lane} + "$L -c './s x; ./t; y=$(./s x); echo \"$y\"; /bin/echo last'"),
		          want) << lane;
}

// Its exports are in the process's own environment too, where the C library and
// the paths of the other files look.
TEST_F(EnvFile, ExportsReachTheShellItself) {
	env_says("export TZ=Asia/Tokyo\n");
	EXPECT_EQ(sh("$L -c 'print -P \"%D{%z}\"'"), "+0900\n");
	std::filesystem::create_directories(scratch.file("other/lesh"));
	write(scratch.file("other/lesh/init.lua"), "lesh.var.x = 1\n");
	env_says("export XDG_CONFIG_HOME=$HOME/other\n");
	EXPECT_EQ(sh("$L -c 'leshper lua check >/dev/null; echo $?'"), "0\n");
}
