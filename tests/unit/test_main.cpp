// lesh_tests' main: gtest_main's, plus the listeners for the working directory
// (#257) and for the signals (#480), on a standard input that is /dev/null and
// with SIGINT and SIGQUIT at their defaults.

#include "signal_dispositions.h"
#include "temp_path.h"
#include "working_directory.h"
#include "sound/engine.h"
#include "substrate/stack_room.h"

#include <gtest/gtest.h>

#include <csignal>
#include <fcntl.h>
#if !defined(__APPLE__)
#include <sys/auxv.h>
#endif
#include <unistd.h>

#if defined(__APPLE__)
int main(int argc, char** argv, char**, char** apple) {
	// The shell run in this process asks how much stack is left, as in lesh's
	// own main.
	lesh::stack_room::start_main(lesh::stack_room::highest_of(apple));
#else
int main(int argc, char** argv) {
	lesh::stack_room::start_main(reinterpret_cast<const char*>(::getauxval(AT_EXECFN)));
#endif
	// STDIN IS /dev/null, whoever started the binary. A test that runs shell code
	// in this process hands this fd to every command it starts, and a command
	// that reads it waits for an end of file that a terminal, or the socket an
	// agent's shell gives ctest, never sends. Under the lesh preset a
	// redirection with no command reads it: `$(3<f)` runs $READNULLCMD (`more`)
	// on the inherited stdin, `$(<&0)` runs $NULLCMD (`cat`), and one such case
	// held a sanitized gate for eight hours. The binary harnesses already run
	// the shell `</dev/null`; this gives the in-process ones the same stdin, so
	// the case reads an empty file and finishes. A test that needs input on fd 0
	// sets it up itself.
	const int null_fd = ::open("/dev/null", O_RDONLY);
	if (null_fd > STDIN_FILENO) {
		::dup2(null_fd, STDIN_FILENO);
		::close(null_fd);
	}
	// AND SIGINT AND SIGQUIT AT THEIR DEFAULTS, whoever started the binary. A
	// non-interactive shell starts `cmd &` with both ignored, and a shell keeps a
	// signal that was ignored on entry ignored, whatever `trap` says. So a gate
	// run from a backgrounded script had every in-process `trap ... INT` quietly
	// do nothing, and a case that ends its wait with a real SIGINT -
	// `LeshniciUtilitiesFollowTest`'s `tail -f` under a trap - waited forever.
	// A test about an inherited ignore sets the ignore itself.
	::signal(SIGINT, SIG_DFL);
	::signal(SIGQUIT, SIG_DFL);
	// The other three a shell ignores when it has a terminal, so the listener
	// for #480 sees the same changes whoever started the binary.
	::signal(SIGTERM, SIG_DFL);
	::signal(SIGTTIN, SIG_DFL);
	::signal(SIGTTOU, SIG_DFL);
	// NO TEST MAKES A SOUND (#416). Anything in this process that reaches the
	// sound engine - a `sound` builtin, `lesh.sound`, `setopt sound` - gets
	// miniaudio's null device, which renders into nothing on a thread of its
	// own. The real binary the pty tests exec keeps the platform's device, and
	// no case there plays.
	lesh::sound::testing::select(lesh::sound::testing::backend::null);
	// NO TEST WRITES THE OWNER'S CACHE (#407 phase 4). The spec cache writes
	// `${XDG_CACHE_HOME:-~/.cache}/lesh/specs/` on a command's first Tab, and
	// a test that completes through the default registry - or a shell this
	// process starts - would otherwise write the real one. Every cache under
	// `$XDG_CACHE_HOME` (Lua's compiled chunks too) lands in a directory this
	// run owns and removes. A test about the variable sets it itself.
	const lesh::testing::temp_path cache;
	::setenv("XDG_CACHE_HOME", cache.dir().c_str(), 1);
	// NOR READS THE OWNER'S CONFIGURATION: every lesh a test starts, a script and
	// `-c` too, would read `~/.config/lesh/env` (#355).
	::setenv("XDG_CONFIG_HOME", cache.file("config").c_str(), 1);
	::testing::InitGoogleTest(&argc, argv);
	// Appended, so it runs BEFORE the default printer at the end of a case: see
	// the note on the class.
	::testing::UnitTest::GetInstance()->listeners().Append(
		new lesh::testing::working_directory_listener);
	::testing::UnitTest::GetInstance()->listeners().Append(
		new lesh::testing::signal_disposition_listener);
	const int status = RUN_ALL_TESTS();
	lesh::sound::shutdown();
	return status;
}
