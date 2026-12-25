// Lesh's own scripts run in the forked child, without an exec of lesh (#330).
//
// `ScriptHostClassify` pins what the classification reads off a file: which
// shebangs name this lesh, and the argv the kernel would have built for it.
// `ScriptInPlaceEquivalence` is the acceptance test: the real binary runs one
// driver per preset twice - once as it is, once under `LESH_SCRIPT=exec`,
// which is the re-exec every script took before - and every script kind it
// starts reports its argv, its pid relations, its variables, functions,
// aliases, traps, options, umask, directories, environment and descriptors.
// The two reports must be byte-identical. The pty half, from an interactive
// shell, is in ui_pty_tests.cpp.

#include "runtime/script_host.h"

#include "interactive_signal_guard.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace lesh::runtime;

namespace {

void write_executable(const std::string& path, const std::string& body, mode_t mode = 0755) {
	std::ofstream{path} << body;
	::chmod(path.c_str(), mode);
}

std::vector<std::string> words_of(const fresh_invocation& inv) {
	std::vector<std::string> out;
	for (char* const* a = inv.argv.data(); *a != nullptr; ++a)
		out.emplace_back(*a);
	return out;
}

class ScriptHostClassify : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	const image_identity self = identity_of(LESH_BINARY);
	char arg0[8] = "script";
	char arg1[8] = "one";
	char* args[3] = {arg0, arg1, nullptr};

	std::string path_entry() const { return "PATH=" + scratch.dir() + "/bin:/usr/bin:/bin"; }
};

TEST_F(ScriptHostClassify, ALeshShebangByPathKeepsItsArguments) {
	ASSERT_TRUE(self.known);
	const std::string script = scratch.file("s");
	write_executable(script, std::string{"#!"} + LESH_BINARY + " -e  --emulate\tsh\necho\n");
	fresh_invocation inv;
	ASSERT_EQ(lesh_shebang(script.c_str(), args, nullptr, self, inv), script_kind::lesh);
#if defined(__APPLE__)
	EXPECT_EQ(words_of(inv), (std::vector<std::string>{LESH_BINARY, "-e", "--emulate", "sh",
	                                                   script, "one"}));
#else
	EXPECT_EQ(words_of(inv), (std::vector<std::string>{LESH_BINARY, "-e  --emulate\tsh",
	                                                   script, "one"}));
#endif
}

TEST_F(ScriptHostClassify, EnvFindsLeshOnTheEnvironmentsPath) {
	::mkdir(scratch.file("bin").c_str(), 0755);
	const std::string link = scratch.file("bin/lesh");
	ASSERT_EQ(::symlink(LESH_BINARY, link.c_str()), 0);
	const std::string script = scratch.file("s");
	write_executable(script, "#!/usr/bin/env lesh\necho\n");
	std::string path = path_entry();
	char* envp[] = {path.data(), nullptr};
	fresh_invocation inv;
	ASSERT_EQ(lesh_shebang(script.c_str(), args, envp, self, inv), script_kind::lesh);
	// execvp gives the program the name it was asked for.
	EXPECT_EQ(words_of(inv), (std::vector<std::string>{"lesh", script, "one"}));
#if defined(__APPLE__)
	EXPECT_EQ(std::string_view{inv.own_path}, link);
#endif

	// No PATH, and env's own default is not reproduced here: exec'd.
	char* bare[] = {nullptr};
	fresh_invocation none;
	EXPECT_EQ(lesh_shebang(script.c_str(), args, bare, self, none), script_kind::other);
}

TEST_F(ScriptHostClassify, WhatIsNotThisLeshIsExeced) {
	char* envp[] = {nullptr};
	const auto refuses = [&](const std::string& body, mode_t mode = 0755) {
		const std::string script = scratch.file("r");
		::unlink(script.c_str());
		write_executable(script, body, mode);
		fresh_invocation inv;
		return lesh_shebang(script.c_str(), args, envp, self, inv) != script_kind::lesh;
	};
	EXPECT_TRUE(refuses("#!/bin/sh\necho\n"));
	EXPECT_TRUE(refuses("echo no shebang\n"));
	EXPECT_TRUE(refuses("#!\n"));
	// A CR the kernel would make part of the interpreter's name.
	EXPECT_TRUE(refuses(std::string{"#!"} + LESH_BINARY + "\r\necho\n"));
	// A line longer than the shorter kernel's buffer.
	EXPECT_TRUE(refuses(std::string{"#!"} + LESH_BINARY + " " + std::string(300, 'x') + "\n"));
	// Not executable: execve's EACCES, not a script run anyway.
	EXPECT_TRUE(refuses(std::string{"#!"} + LESH_BINARY + "\necho\n", 0644));
	// env with an option or an assignment before the name.
	EXPECT_TRUE(refuses("#!/usr/bin/env -i lesh\necho\n"));
	EXPECT_TRUE(refuses("#!/usr/bin/env X=1 lesh\necho\n"));
}

TEST_F(ScriptHostClassify, AMissingFileAnswersWhatExecveWould) {
	fresh_invocation inv;
	errno = 0;
	EXPECT_EQ(lesh_shebang(scratch.file("none").c_str(), args, nullptr, self, inv),
	          script_kind::missing);
	EXPECT_EQ(errno, ENOENT);
	// A binary is `other` after one read.
	EXPECT_EQ(lesh_shebang("/bin/sh", args, nullptr, self, inv), script_kind::other);
}

TEST(ScriptVerdicts, RemembersOnlyWhatItWasTold) {
	script_verdicts table;
	EXPECT_FALSE(table.known_other("/usr/bin/true"));
	table.note_other("/usr/bin/true");
	EXPECT_TRUE(table.known_other("/usr/bin/true"));
	EXPECT_FALSE(table.known_other("/usr/bin/tru"));
	// A colliding pathname replaces the slot, never answers for it.
	for (int i = 0; i < 1000; ++i)
		table.note_other("/p/" + std::to_string(i));
	for (int i = 0; i < 1000; ++i)
		if (table.known_other("/p/" + std::to_string(i)))
			continue;  // still there, or evicted: both fine
	EXPECT_FALSE(table.known_other("/p/1000"));
}

TEST_F(ScriptHostClassify, NoShebangIsWhatTheReExecWouldStart) {
	fresh_invocation inv;
	ASSERT_TRUE(no_shebang(LESH_BINARY, self, "./plain", args, inv));
	EXPECT_EQ(words_of(inv), (std::vector<std::string>{LESH_BINARY, "./plain", "one"}));
	EXPECT_EQ(std::string_view{inv.own_path}, LESH_BINARY);

	// A binary that is not this image - one rebuilt since - is exec'd.
	const std::string other = scratch.file("other");
	write_executable(other, "x\n");
	fresh_invocation refused;
	EXPECT_FALSE(no_shebang(other, self, "./plain", args, refused));
}

// ---------------------------------------------------------------------------
// The differential harness.
// ---------------------------------------------------------------------------

// What every script reports. `$1` is the driver's pid, so the relations are
// asserted and the numbers never printed; LESH_SCRIPT is the one variable the
// two runs differ by on purpose.
constexpr std::string_view kProbe =
	"echo \"argv0=$0 argc=$# args=${2-} ${3-}\"\n"
	"[ \"$PPID\" = \"$1\" ] && echo ppid=parent\n"
	"[ \"$$\" != \"$1\" ] && echo pid=new\n"
	"echo \"secret=${secret-unset} E=${E-unset}\"\n"
	"command -v f >/dev/null 2>&1 && echo function-leaked\n"
	"echo '-- alias'; alias\n"
	"echo '-- trap'; trap\n"
	"echo '-- set -o'; set -o\n"
	"echo '-- umask'; umask\n"
	"pwd; echo \"PWD=$PWD OLDPWD=${OLDPWD-unset}\"\n"
	"echo '-- emulate'; emulate 2>&1\n"
	"echo '-- env'; env | grep -v '^LESH_SCRIPT=' | LC_ALL=C sort\n"
	"echo '-- fds'; n=0; while [ $n -lt 64 ]; do [ -e /dev/fd/$n ] && printf '%s ' $n; "
	"n=$((n+1)); done; echo\n"
	"echo '-- ignored'; kill -HUP $$; echo survived-hup\n"
	"echo '-- trapped'; kill -USR1 $$; echo survived-usr1\n";

// The parent's state a script must NOT see - an unexported variable, a
// function, an alias, traps, an option - and what it must: an export, an
// ignored signal, the umask, a logical directory, a descriptor without
// close-on-exec.
constexpr std::string_view kDriver =
	"secret=1; export E=1; f() { :; }; alias al=echo; trap 'echo int' INT; "
	"trap 'echo usr1' USR1; trap '' HUP; umask 027; set -f; cd link; exec 7>/dev/null\n"
	"for p in p_nb p_env p_envarg p_abs p_sh p_bash p_bad p_nest; do echo \"==== $p\"; "
	"../$p $$ a 'b c' 2>&1; echo \"status=$?\"; v=$(../$p $$ 2>&1 | wc -l); echo \"captured=$v\"; "
	"done\n";

struct report {
	std::string out;
	int status = -1;
};

class ScriptInPlaceEquivalence : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE}, _usr1{SIGUSR1}, _hup{SIGHUP};

	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGUSR1, SIGHUP})
			(void)std::signal(signo, SIG_DFL);
		::mkdir(scratch.file("bin").c_str(), 0755);
		::mkdir(scratch.file("real").c_str(), 0755);
		(void)::symlink("real", scratch.file("link").c_str());
		(void)::symlink(LESH_BINARY, scratch.file("bin/lesh").c_str());
		(void)::symlink(LESH_BINARY, scratch.file("bin/sh").c_str());
		const std::string body{kProbe};
		const std::string lesh{LESH_BINARY};
		write_executable(scratch.file("p_nb"), body);
		write_executable(scratch.file("p_env"), "#!/usr/bin/env lesh\n" + body);
		write_executable(scratch.file("p_abs"), "#!" + lesh + " -e\n" + body);
		write_executable(scratch.file("p_sh"), "#!" + scratch.file("bin/sh") + "\n" + body);
		write_executable(scratch.file("p_bad"), "#!" + lesh + " -j\n" + body);
		write_executable(scratch.file("p_nest"), "echo nested; ../p_nb \"$@\"\n");
#if defined(__APPLE__)
		// Shebang arguments past the first are macOS's: Linux passes the rest
		// of the line as one.
		write_executable(scratch.file("p_envarg"), "#!/usr/bin/env lesh -f\n" + body);
		write_executable(scratch.file("p_bash"), "#!" + lesh + " --emulate bash\n" + body);
#else
		write_executable(scratch.file("p_envarg"), "#!/usr/bin/env lesh\n" + body);
		write_executable(scratch.file("p_bash"), "#!" + lesh + " -f\n" + body);
#endif
		write_executable(scratch.file("driver"), std::string{kDriver});
	}

	// `shell` started on the driver - `-c` text, or the file when `as_file` -
	// with the scratch bin first on PATH, in place or under LESH_SCRIPT=exec.
	report run_in(const std::string& shell, const std::string& options, bool as_file,
	              bool exec_lane) const {
		std::string command = "cd '" + scratch.dir() + "' && PATH='" + scratch.dir() +
		                      "/bin':/usr/bin:/bin " + (exec_lane ? "LESH_SCRIPT=exec " : "") +
		                      "'" + scratch.file("bin/" + shell) + "' " + options + " ";
		command += as_file ? std::string{"driver"} : "\"$(cat driver)\"";
		command += " 2>&1 </dev/null";
		report result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		return result;
	}

	report run(const std::string& shell, const std::string& options, bool as_file = false) const {
		const report exec = run_in(shell, options, as_file, true);
		const report in_place = run_in(shell, options, as_file, false);
		EXPECT_EQ(exec.out, in_place.out) << shell << " " << options;
		EXPECT_EQ(exec.status, in_place.status);
		return in_place;
	}

	// What both runs must also agree with: the facts, not only each other.
	static void expect_fresh(const std::string& out) {
		EXPECT_EQ(out.find("function-leaked"), std::string::npos);
		EXPECT_EQ(out.find("secret=1"), std::string::npos);
		EXPECT_NE(out.find("secret=unset E=1"), std::string::npos);
		EXPECT_EQ(out.find("survived-usr1"), std::string::npos) << "a trap crossed into a script";
		EXPECT_NE(out.find("survived-hup"), std::string::npos) << "an ignore did not cross";
		// fd 7 crossed; what the test runner itself hands down (ctest's
		// descriptors under -j) is in both reports alike.
		EXPECT_NE(out.find(" 7 \n"), std::string::npos) << out;
		EXPECT_NE(out.find("ppid=parent\npid=new\n"), std::string::npos);
		EXPECT_NE(out.find("invalid option: -j"), std::string::npos);
	}
};

} // namespace

TEST_F(ScriptInPlaceEquivalence, FromTheLeshPreset) {
	const report r = run("lesh", "-c");
	expect_fresh(r.out);
	// The no-shebang script runs as what started the re-exec: the lesh preset.
	EXPECT_NE(r.out.find("==== p_nb\nargv0=../p_nb argc=3 args=a b c\n"), std::string::npos);
	EXPECT_NE(r.out.find("-- emulate\nzsh\n"), std::string::npos);
}

TEST_F(ScriptInPlaceEquivalence, FromTheShPreset) {
	expect_fresh(run("lesh", "--emulate sh -c").out);
}

TEST_F(ScriptInPlaceEquivalence, FromTheBashPreset) {
	expect_fresh(run("lesh", "--emulate bash -c").out);
}

// Conformance's shape: the testee started as `sh`, so a script without a
// shebang re-execs `sh` and runs in the sh preset - in place too.
TEST_F(ScriptInPlaceEquivalence, StartedAsSh) {
	const report r = run("sh", "-c");
	expect_fresh(r.out);
	EXPECT_NE(r.out.find("==== p_nb\n"), std::string::npos);
	const size_t nb = r.out.find("==== p_nb\n");
	EXPECT_EQ(r.out.find("-- emulate\nsh\n", nb), r.out.find("-- emulate\n", nb));
}

TEST_F(ScriptInPlaceEquivalence, FromAScript) {
	expect_fresh(run("lesh", "", true).out);
}

// A remembered "not a lesh script" that has gone stale - the file rewritten
// into one - is exec'd, as every script was before #330: slower, never wrong.
TEST_F(ScriptInPlaceEquivalence, AStaleVerdictIsExeced) {
	write_executable(scratch.file("p_flip"), "#!/bin/sh\necho sh-version\n");
	write_executable(scratch.file("driver"),
	                 "./p_flip; printf '#!/usr/bin/env lesh\\necho lesh-version; "
	                 "ps -o args= -p $$\\n' >p_flip; ./p_flip\n");
	// In place only: the driver rewrites the file, so there is no second run.
	const report r = run_in("lesh", "", true, false);
	EXPECT_NE(r.out.find("sh-version\nlesh-version\n"), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("p_flip"), std::string::npos) << "the stale verdict ran in place";
}

// The whole point, asserted rather than assumed: the script's process shows
// the parent's command line, because nothing exec'd. Under LESH_SCRIPT=exec
// it shows its own.
// `disable -p`, the commands of `sched` and those of `zpty` are the shell's own
// (#347).
TEST_F(ScriptInPlaceEquivalence, WhatThePatternsAndTheScheduleWere) {
	write_executable(scratch.file("p_own"), "[[ ab == a* ]]; echo $?; sched; zmodload zsh/zpty; zpty; echo end\n");
	write_executable(scratch.file("driver"),
	                 "disable -p '*'; sched 1798222694000 far; zmodload zsh/zpty; zpty p sleep 1\n"
	                 "./p_own; [[ ab == a* ]]; echo $?; sched -1; echo $?; zpty -d p # marker-330\n");
	const report in_place = run_in("lesh", "", true, false);
	const report exec = run_in("lesh", "", true, true);
	EXPECT_EQ(in_place.out, exec.out);
	EXPECT_NE(in_place.out.find("0\nend\n1\n0\n"), std::string::npos) << in_place.out;
}

TEST_F(ScriptInPlaceEquivalence, NothingIsExeced) {
	write_executable(scratch.file("p_ps"), "ps -o args= -p $$\n");
	write_executable(scratch.file("driver"), "./p_ps; v=$(./p_ps); echo \"$v\" # marker-330\n");
	const report in_place = run_in("lesh", "", true, false);
	const report exec = run_in("lesh", "", true, true);
	EXPECT_EQ(in_place.out.find("p_ps"), std::string::npos) << in_place.out;
	EXPECT_NE(exec.out.find("p_ps"), std::string::npos) << exec.out;
}
