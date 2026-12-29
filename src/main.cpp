/*
 *

      ..               .x+=:.
x .d88"               z`    ^%    .uef^"
 5888R                   .   <k :d88E
 '888R        .u       .@8Ned8" `888E
  888R     ud8888.   .@^%8888"   888E .z8k
  888R   :888'8888. x88:  `)8b.  888E~?888L
  888R   d888 '88%" 8888N=*8888  888E  888E
  888R   8888.+"     %8"    R88  888E  888E
  888R   8888L        @8Wou 9%   888E  888E
 .888B . '8888c. .+ .888888P`    888E  888E
 ^*888%   "88888%   `   ^"F     m888N= 888>
   "%       "YP'                 `Y"   888
                                      J88"
                                      @%
                                    :"
*/
	/*
┓   ┓
┃┏┓┏┣┓
┗┗ ┛┛┗
	*/


#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <string_view>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif
#include <unistd.h>
#include <utility>

#include "leshnici/leshnici.h"
#include "leshper/banner.h"
#include "lua/locations.h"
#include "runtime/executor.h"
#include "runtime/invocation.h"
#include "runtime/nul_values.h"
#include "runtime/script_host.h"
#include "runtime/shell_state.h"
#include "sound/engine.h"
#include "substrate/environ.h"
#include "substrate/fork_guard.h"
#include "substrate/log.h"
#include "substrate/stack_room.h"
#include "substrate/unwind_canary.h"
#include "syntax/parser.h"
#include "ui/consoles.h"
#include "ui/history/import.h"
#include "ui/lua_check.h"
#include "ui/session.h"

namespace {

constexpr const char* kUsage =
	"usage: lesh [-abCefhilmnsuvx] [-o option]... [-c command | script] [args...]\n";

[[noreturn]] void usage_error(const char* message, const char* operand = nullptr,
                              int status = 2) {
	if (operand != nullptr)
		std::fprintf(stderr, "lesh: %s: %s\n", message, operand);
	else
		std::fprintf(stderr, "lesh: %s\n", message);
	// zsh's `--emulate` errors are zsh's: status 1 and no usage line.
	if (status != 2)
		std::exit(status);
	std::fputs(kUsage, stderr);
	// POSIX: a shell that cannot parse its own invocation exits >0; 2 is the
	// conventional choice, matching a syntax error.
	std::exit(2);
}

} // namespace

// Runs input through the shell: read, parse, execute, one complete command at a
// time.
//
// The read loop lives in the executor, not here. Each command's tree dies once
// it has run: a function it defines copies its body into storage shell state
// owns (#234). See tree_walking_executor::run_input and
// syntax::owned_subtree.
//
// THE POOL IS THE CALLER'S: the trees are parsed into it, and it outlives the
// executor built over it here.
//
// `echo_when_verbose` is false for `-c`: POSIX makes `set -v` a property of
// reading INPUT, and dash prints nothing for `dash -v -c 'echo hi'`.
int run_shell(std::string_view source, lesh::tl::buffer_pool& pool,
              lesh::runtime::shell_state& state,
              bool echo_when_verbose = true,
              lesh::runtime::script_input* input = nullptr, bool last_in_place = false,
              std::span<const lesh::tl::string> startup = {}, bool prompts = false,
              bool typed = false, lesh::runtime::script_feed* feed = nullptr) {
	lesh::runtime::tree_walking_executor executor{pool, state};
	for (const lesh::tl::string& file : startup) {
		// $BASH_ENV, whose value is expanded first.
		lesh::tl::string expanded;
		const bool expands = !state.interactive() && !state.login_shell() &&
		                     state.substitute_prompt(file, expanded);
		executor.run_startup_file(expands ? expanded : file);
		if (executor.exit_requested())
			return executor.finish(state.last_status());
	}
	executor.set_prompts_on_pipe(prompts);
	executor.set_typed_on_pipe(typed);
	executor.set_last_in_place(last_in_place);
	return executor.run_input(source, echo_when_verbose, input, feed);
}

// Reads a whole stream. The bytes are still slurped up front - stdin is drained
// so `read` can share the descriptor with the script (#31) - but they are PARSED
// one command at a time, which is what makes an alias defined on one line take
// effect on the next.
//
// Slurping is no longer visible to anything else on a SEEKABLE input: the read
// loop hands the descriptor back at each command boundary, so what the shell
// holds in memory and what the file offset says are two different questions
// (#67, and see runtime::script_input).
//
// read(2) to end of file, not an istream (#357): the same bytes, and a final
// line without its newline gets one, as reading it line by line gave it. In bash
// and dash a `\\` before that end stays, so it is doubled.
lesh::tl::string read_all(int fd, bool zsh) {
	lesh::tl::string out;
	char chunk[16384];
	for (;;) {
		const ssize_t got = ::read(fd, chunk, sizeof chunk);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		out.append(chunk, static_cast<size_t>(got));
		// `yes | lesh` has no end (#493): the caller finds the limit passed.
		if (lesh::tl::memory_limit::passed()) [[unlikely]]
			return {};
	}
	if (!out.empty() && out.back() != '\n') {
		if (!zsh && lesh::runtime::ends_escaped(out.view()))
			out.push_back('\\');
		out.push_back('\n');
	}
	return out;
}

// Whether read_all met the memory limit, reported.
bool input_too_large(bool was = false) {
	if (!lesh::tl::memory_limit::take() && !was) [[likely]]
		return false;
	std::fprintf(stderr, "lesh: input: too large: the shell may hold %llu MiB of memory\n",
	             lesh::tl::memory_limit::mebibytes());
	return true;
}

// The terminal `fd` is, as `ttyname` names it. The caller knows that it is one.
//
// NOT `ttyname` ITSELF (#356): on macOS it goes through `devname_r`, which scans
// `/dev` (367 entries) and cost ~0.55 ms of every interactive start, for a name
// that only the log's startup line prints. The descriptor already knows its
// path: `F_GETPATH` on macOS, the `/proc/self/fd` link on Linux. `ttyname` stays
// the answer anywhere else, and wherever those two do not give one.
const char* terminal_name(int fd, char (&into)[PATH_MAX]) {
#if defined(__APPLE__)
	if (::fcntl(fd, F_GETPATH, into) != -1)
		return into;
#elif defined(__linux__)
	char link[32];
	std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	const ssize_t length = ::readlink(link, into, sizeof into - 1);
	if (length > 0) {
		into[length] = '\0';
		return into;
	}
#endif
	return ::ttyname(fd);
}

// Everything an INTERACTIVE shell has and a non-interactive one does not.
//
// #101's ordering, and it is the whole shape of this function: the state exists
// (main built it), the rc runs, the first read begins. An rc file may bind keys
// and set modes because the editing context is built before it - which is why
// the session is constructed first and started second.
//
// NON-INTERACTIVE SHELLS REACH NONE OF THIS. Not the rc, not the history file,
// not the editor, and not one fiber: `lesh -c` and a script construct no
// scheduler, no stack and no channel (ADR-0011). That is #101's decision and it
// is also what keeps `-c` fast and the conformance score honest: the two paths
// share `shell_state`, the parser and the executor, and nothing else.
//
// AND THE INTERACTIVE ONE SPAWNS NO THREAD AT ALL (#201, #202). The loop runs on
// this thread - `run_interactive_shell` returns when the read is over - and what
// an interactive session adds to the process is a `fiber::scheduler` with one
// fiber per reactor on that same thread. Main is still the thread that forks,
// execs and reaps, still the one a signal is delivered to, and now the only one
// there is.
int run_interactive(lesh::runtime::shell_state& state, lesh::tl::buffer_pool& pool,
                    const char* term, const lesh::runtime::invocation& inv) {
	// #97 decision 3: below the floor, leshper never starts. One line, exit 2,
	// the shape this file already had. The owner explicitly held open the
	// courtesy of exec'ing /bin/sh instead; that is not taken here, because a
	// shell that silently becomes a different shell is worse to debug than one
	// that says why it stopped.
	if (!lesh::ui::terminal_meets_floor(term)) {
		std::fprintf(stderr,
		             "lesh: %s is below the terminal floor (ANSI, 256 colours, "
		             "bracketed paste)\n",
		             term == nullptr || term[0] == '\0' ? "an unset $TERM" : term);
		return 2;
	}

	// #120 left this awaiting a caller, and this is it. `interactive = true`
	// FORBIDS the stderr sink outright (#98): a diagnostic written over the edit
	// line corrupts the one surface the user is looking at, and there is no
	// override because the message that corrupted it is the message they cannot
	// read. A log file that will not open costs diagnostics, not the session, so
	// the answer is deliberately not checked.
	lesh::log::options logging;
	logging.interactive = true;
	char tty_name[PATH_MAX];
	logging.tty = terminal_name(STDIN_FILENO, tty_name);
	logging.floor = "ansi+256+paste";
	(void)lesh::log::configure_from_environment(logging);

	// THE PROVIDERS (#94). `syntax` and `prompt` are SHELL FACTS the session
	// reads, so they are built here from the state and lent to it, outliving
	// the session that borrows them (ADR-0007). History is NOT one of them: it
	// is editor state and nothing else, and `run_interactive_shell` builds and
	// owns the real store itself when the two history verbs are left null
	// (#193, ADR-0010). The completer is #94's fourth provider and v1 has none.
	const lesh::ui::shell_syntax_layer syntax{state};
	const lesh::ui::shell_prompt_source prompt{state};

	lesh::ui::provider_bundle providers;
	providers.syntax = &syntax;
	providers.prompt = &prompt;
	providers.completion = nullptr;

	// WHICH rc, decided here; WHEN it runs is the session's (#101 decision 3).
	// `$ENV` wins when it is set, per POSIX for an interactive shell; otherwise
	// `~/.leshrc`, one file, no search. init.lua is looked up beside it, below.
	// bash's --rcfile and --norc say so on the command line.
	lesh::tl::string rc;
	if (inv.rc_file != nullptr || inv.no_rc) {
		if (!inv.no_rc)
			rc.assign(inv.rc_file);
	} else if (const char* env = std::getenv("ENV"); env != nullptr && env[0] != '\0') {
		rc.assign(env);
	} else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
		rc = lesh::tl::concat(home, "/.leshrc");
	}
	// THE SAVED TTY (#158 decision 6, #159). One dup of the terminal, taken here
	// because here is where the shell becomes the kind that manages one, and lent
	// to the state so the runtime can hand the terminal to a foreground child and
	// take it back after the wait. The runtime cannot use fd 0 for that: by the
	// time a child does the handoff its stdin may be a pipe, and `tcsetpgrp` on a
	// pipe is ENOTTY.
	//
	// THE EDITOR READS AND WRITES THROUGH DESCRIPTORS OF ITS OWN TOO (#525, #526),
	// as zsh's does. 0 and 1 are the user's: `exec <file` or `exec >log` typed at
	// the prompt changes them for commands, and `{ cd /usr; } >out` for as long as
	// it runs, while the lines still come from the terminal and the prompt and the
	// OSC sequences still go there.
	//
	// CLOEXEC, because the command that replaces a child has no business holding a
	// spare descriptor onto its own terminal, and #98's rule is about who may touch
	// the tty. From 60, because `exec 10>file` may name any small descriptor and
	// would take the editor's terminal away; from 10 when the limit is lower.
	//
	// A failure costs what the descriptor is for and nothing else. For the state,
	// -1 is the default and reads back as "this shell manages no terminal"; the
	// editor falls back to 0 and 1.
	const auto own = [](int fd) {
		const int copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 60);
		return copy != -1 ? copy : ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
	};
	const int tty_fd = own(STDIN_FILENO);
	// `lesh >out` draws on the terminal it reads (#529), which `<` may have opened
	// for reading only.
	int out_fd;
	if (::isatty(STDOUT_FILENO) != 0) [[likely]] {
		out_fd = own(STDOUT_FILENO);
	} else if ((::fcntl(STDIN_FILENO, F_GETFL) & O_ACCMODE) == O_RDWR || logging.tty == nullptr) {
		out_fd = own(STDIN_FILENO);
	} else {
		const int opened = ::open(logging.tty, O_WRONLY | O_NOCTTY | O_CLOEXEC);
		out_fd = own(opened != -1 ? opened : STDIN_FILENO);
		if (opened != -1)
			::close(opened);
	}
	if (tty_fd != -1)
		state.set_tty_fd(tty_fd);

	// THE SHIPPED EXTENSION SET, NAMED HERE AND NOWHERE ELSE (#163, #164).
	// `lesh_ui` does not link `lesh_leshnici` - leshnici is the layer above the
	// session, not inside it - so the session takes an installer and this is the
	// one caller that can supply the real one. A session built by a test passes
	// nothing and gets the bare seven-module engine.
	// AND init.lua (#258, ADR-0012): `${XDG_CONFIG_HOME:-~/.config}/lesh/`,
	// read only here, so only an interactive shell ever looks. The session runs
	// it after the rc when both exist.
	const lesh::lua::locations lua = lesh::lua::locations::from_environment();
	const int status = lesh::ui::run_interactive_shell(state, pool, providers,
	                                                   tty_fd != -1 ? tty_fd : STDIN_FILENO,
	                                                   out_fd != -1 ? out_fd : STDOUT_FILENO, rc,
	                                                   &lesh::leshnici::install_prompt_modules,
	                                                   inv.no_rc && state.like_zsh() ? nullptr : &lua);
	// The state outlives this function (main built it), so the borrowed fd is
	// taken back before it is closed - ADR-0007's ownership, and it also means a
	// late `tcsetpgrp` cannot reach a descriptor that has been reused.
	state.set_tty_fd(-1);
	for (const int fd : {tty_fd, out_fd})
		if (fd != -1)
			::close(fd);
	// ADR-0007: the logger owns two descriptors, and this is where they go back.
	// The sound engine first: it may log as it closes the device (#416).
	lesh::sound::shutdown();
	lesh::log::shutdown();
	return status;
}

namespace {

bool fresh_accepts(char** argv);
[[noreturn]] void fresh_run(char** argv, char** envp, const char* own_path);

// What main lends the executor so a forked child can become a fresh lesh
// instead of exec'ing one (#330); see runtime/script_host.h.
constexpr lesh::runtime::fresh_shell kFreshShell{&fresh_accepts, &fresh_run};

int start_shell(int argc, char** argv, const char* own_path);

// THE STACK IS THE ONE STATE A FORK CANNOT HAND BACK FRESH. A child that
// becomes a fresh lesh keeps running on the stack it was forked on, below the
// frames of every lesh above it in the chain - an exec'd one starts on an empty
// one. So a chain of scripts that call scripts would carry its ancestors'
// frames down with it, and a self-calling script would run out of stack where
// the exec'd chain never did (measured: under `ulimit -s 512`, a 60-deep chain
// that the re-exec finishes died of SIGSEGV in place).
//
// `g_stack_top` is where the stack this chain runs on began: main's frame, or
// - when the fork happened on another stack, an interactive shell's execution
// fiber - the frame `fresh_run` was entered in. A child whose inherited part
// is past a sixteenth of the stack limit is exec'd instead, and its chain
// starts again from an empty stack, as every chain did before.
char* g_stack_top = nullptr;

std::size_t stack_limit() {
	struct rlimit limit{};
	if (::getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY &&
	    limit.rlim_cur > 0)
		return static_cast<std::size_t>(limit.rlim_cur);
	return std::size_t{8} << 20;
}

// How much of this stack lies above `here`, or nothing when `here` is on
// another stack than the one the chain began on.
std::optional<std::size_t> inherited_stack(const char* here) {
	if (g_stack_top == nullptr || here > g_stack_top)
		return std::nullopt;
	const auto used = static_cast<std::size_t>(g_stack_top - here);
	if (used >= stack_limit())
		return std::nullopt;
	return used;
}

int count_of(char** argv) {
	int argc = 0;
	while (argv[argc] != nullptr)
		++argc;
	return argc;
}

// Whether `start_shell` on `argv` would run a script, a `-c` string or stdin
// without a terminal - and without the usage error, whose `exit` would run
// this process's atexit handlers. Anything else is exec'd, as it was.
bool fresh_accepts(char** argv) {
	// A process that has loaded the system's audio libraries (#416) has their
	// threads; a forked child of it cannot use them (CoreFoundation refuses
	// after a fork), and a script run in place would be silent. The exec'd one
	// starts with none and plays.
	if (lesh::sound::touched())
		return false;
	if (const auto used = inherited_stack(static_cast<const char*>(__builtin_frame_address(0)));
	    used && *used > stack_limit() / 16)
		return false;
	const int argc = count_of(argv);
	if (argc > 1 && std::string_view{argv[1]} == "--version")
		return true;
	const lesh::runtime::invocation inv = lesh::runtime::parse_invocation(argc, argv);
	if (inv.error != nullptr)
		return false;
	return !inv.interactive.value_or(!inv.command_string && !inv.script_path &&
	                                 isatty(STDIN_FILENO) && isatty(STDERR_FILENO));
}

// THE EXEC, WITHOUT THE EXEC (#330). Everything below the runtime that a fresh
// image starts without is put back first - the logger's descriptors before the
// sweep that would close them under it, the fork and canary bookkeeping the
// debug assertions read - then the runtime's half (script_host.h), then the
// environment the exec would have passed. The startup is main's own.
//
// `_exit`, not a return into the frames this child was forked in, and not
// `exit`: the parent's atexit handlers - the terminal restore an interactive
// shell arms - are the parent's, and an exec would have dropped them.
[[noreturn]] void fresh_run(char** argv, char** envp, const char* own_path) {
	if (char* const here = static_cast<char*>(__builtin_frame_address(0)); !inherited_stack(here))
		g_stack_top = here;
	lesh::log::shutdown();
	lesh::forget_forked_child();
	lesh::unwind_canary::reset_to_fresh_image();
	lesh::runtime::reset_process_for_fresh_image();
	lesh::tl::memory_limit::start_over();
	lesh::process_environ() = envp;
	const int status = start_shell(count_of(argv), argv, own_path);
	std::fflush(nullptr);
	_exit(status);
}

} // namespace

// There is ONE front end (#28). The strangler seam ADR-0002 opened - two front
// ends compiled in and chosen by LESH_FRONTEND - closed when src/legacy/ was
// deleted, so the variable is no longer read and setting it does nothing.
//
// `apple` is macOS's fourth argument, strings the kernel put at the very top of
// the stack. Linux passes three; its top is the program's name.
#if defined(__APPLE__)
int main(int argc, char** argv, char** /*envp*/, char** apple) {
	lesh::stack_room::start_main(lesh::stack_room::highest_of(apple));
#else
int main(int argc, char** argv) {
	lesh::stack_room::start_main(reinterpret_cast<const char*>(::getauxval(AT_EXECFN)));
#endif
	g_stack_top = static_cast<char*>(__builtin_frame_address(0));
	const int status = start_shell(argc, argv, nullptr);
	lesh::sound::shutdown();  // ADR-0007; nothing to do unless a sound played (#416)
	return status;
}

namespace {

// The files bash reads before its first command (#469): $BASH_ENV in a script,
// /etc/profile and the first of its three in a login shell, and --rcfile's at a
// prompt. Without --rcfile a prompt reads lesh's own file, in run_interactive:
// a ~/.bashrc is written for another shell.
[[gnu::cold]] void bash_startup_files(lesh::runtime::shell_state& state,
                                      const lesh::runtime::invocation& inv, bool interactive,
                                      lesh::tl::vector<lesh::tl::string>& files) {
	if (inv.login) {
		std::string_view home;
		if (inv.no_profile)
			return;
		files.push_back(lesh::tl::string{"/etc/profile"});
		if (state.lookup("HOME", home) && !home.empty())
			for (const char* const name : {"/.bash_profile", "/.bash_login", "/.profile"})
				if (lesh::tl::string path = lesh::tl::concat(home, name);
				    ::access(path.c_str(), R_OK) == 0) {
					files.push_back(std::move(path));
					break;
				}
		return;
	}
	if (interactive) {
		if (inv.rc_file != nullptr && !inv.no_rc && (inv.command_string || !isatty(STDIN_FILENO)))
			files.push_back(lesh::tl::string{inv.rc_file});
		return;
	}
	std::string_view named;
	if (state.lookup("BASH_ENV", named) && !named.empty()) {
		files.push_back(lesh::tl::string{named});
	}
}

// What the env file exported, in this process's own environment too: the terminal,
// the locale, the time zone, the history and Lua's files are found through
// getenv, and a lesh started by this one finds them there. A copy, since the
// state's block moves with the next export.
class environment_in_process {
public:
	environment_in_process() = default;
	environment_in_process(const environment_in_process&) = delete;
	environment_in_process& operator=(const environment_in_process&) = delete;
	~environment_in_process() {
		if (_was != nullptr)
			lesh::process_environ() = _was;
	}
	void publish(char* const* block) {
		size_t bytes = 0;
		size_t count = 0;
		for (; block[count] != nullptr; ++count)
			bytes += std::strlen(block[count]) + 1;
		_text.resize(bytes);
		_entries.reserve(count + 1);
		char* at = _text.data();
		for (size_t i = 0; i < count; ++i) {
			const size_t size = std::strlen(block[i]) + 1;
			std::memcpy(at, block[i], size);
			_entries.push_back(at);
			at += size;
		}
		_entries.push_back(nullptr);
		_was = std::exchange(lesh::process_environ(), _entries.data());
	}

private:
	lesh::tl::string _text;
	lesh::tl::vector<char*> _entries;
	char** _was = nullptr;
};

// Whether there is a terminal this shell could do job control on.
bool controls_a_terminal() {
	const int tty = ::open("/dev/tty", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (tty < 0)
		return false;
	::close(tty);
	return true;
}

// Everything a lesh does from its argv: main's whole body, and what a forked
// child runs when it becomes a fresh lesh in place of an exec (#330), with
// `own_path` the executable path that exec would have resolved.
int start_shell(int argc, char** argv, const char* own_path) {
	// zsh's `--version`: first or not at all.
	if (argc > 1 && std::string_view{argv[1]} == "--version") {
		std::printf("lesh (%s)\n", LESH_BUILD_TYPE);
		return 0;
	}
	// `--banner`, on the same terms: first or not at all, and on the
	// user's own TERM.
	if (argc > 1 && std::string_view{argv[1]} == "--banner")
		return lesh::leshper::write_banner(
			       STDOUT_FILENO, lesh::leshper::terminal_capabilities::from_env(
				                      std::getenv("TERM"), std::getenv("COLORTERM"),
				                      std::getenv("NO_COLOR")))
			? 0
			: 1;
	// Command-line parsing lives in runtime/invocation.h, not here: main() cannot
	// be unit-tested, and getting this wrong silently gated 3,600 conformance
	// assertions (issue #33).
	const lesh::runtime::invocation inv = lesh::runtime::parse_invocation(argc, argv);
	if (inv.error != nullptr)
		usage_error(inv.error, inv.error_operand, inv.error_status);

	if (inv.help) {
		std::fputs(kUsage, stdout);
		return 0;
	}

	const char* const command_string = inv.command_string;
	const char* const script_path = inv.script_path;
	const int i = inv.first_argument;

	// POSIX: interactive means -i, or no operands with both stdin and stderr
	// attached to a terminal. Everything user-facing hangs off this one decision
	// rather than off separate ad-hoc checks. `+i` says NOT interactive explicitly,
	// which is why the flag is a tri-state rather than a bool.
	const bool interactive = inv.interactive.value_or(
		!command_string && !script_path && isatty(STDIN_FILENO) && isatty(STDERR_FILENO));

	// BEFORE the state, so it outlives it: the state holds the trees a function
	// body is a node in, and those nodes are allocated here (#106).
	lesh::tl::buffer_pool pool{BUFFER_POOL_SIZE};
	lesh::runtime::shell_state state;
	if (own_path != nullptr)
		state.set_own_path(own_path);
	state.set_fresh_shell(&kFreshShell);
	state.set_interactive(interactive);
	state.set_reads_commands_from_stdin(!command_string && !script_path);
	// THE PRESET (#286, #329). zsh reads its emulation from `--emulate NAME`,
	// or else from the name it was started as, and so does lesh: started as
	// `sh` (or `ksh`, `bash`, `csh`, `zsh`) it is that shell from the first
	// byte, interactive or not; started as `lesh` or anything it does not
	// know, the lesh preset - a script and `-c` as much as the prompt. Then
	// `-o zsh`/`+o zsh`, which name a preset too, and only THEN the options
	// the command line named, so they win and nothing else is overwritten:
	// assigning the whole struct here once threw away the rows the preset had
	// set (`--emulate csh` lost nounset, a plain lesh lost notify).
	state.install_emulation({inv.emulate ? *inv.emulate : lesh::runtime::started_as(argv[0]), true});
	if (inv.zsh)
		state.install_emulation(
			{*inv.zsh ? lesh::runtime::emulation::zsh : lesh::runtime::emulation::sh, false});
	// zsh's tied PATH and path (#367) are zsh's, csh's and lesh's, decided
	// here once as zsh decides them at startup: under sh, ksh and bash the
	// scalar is a plain variable and the array an ordinary name.
	if (const auto preset = state.current_emulation().shell;
	    preset == lesh::runtime::emulation::sh || preset == lesh::runtime::emulation::ksh ||
	    preset == lesh::runtime::emulation::bash)
		state.untie_specials();
	if (state.like_zsh()) {
		state.step_shell_level(1);
		state.start_as_zsh(interactive);
	} else if (state.current_emulation().shell == lesh::runtime::emulation::bash) {
		state.step_shell_level(1);
	}
	{
		const auto& table = lesh::runtime::shell_state::option_table();
		for (size_t i = 0; i < table.size(); ++i)
			if ((inv.options_named >> i & 1U) != 0)
				state.mutable_opts().*table[i].field = inv.options.*table[i].field;
		for (const auto& [row, on] : inv.zsh_options)
			state.set_zsh_option(row, on);
	}
	// `sh -m script`: an editor's session turns it on itself.
	if (state.opts().monitor && !interactive && !state.like_zsh()) [[unlikely]]
		state.set_job_control(true);
	const bool bash = state.current_emulation().shell == lesh::runtime::emulation::bash;
	const bool prompts_on_pipe =
		bash && interactive && !command_string && !script_path && !isatty(STDIN_FILENO);
	if (bash) {
		state.set_login_shell(inv.login);
		state.set_runs_command_string(command_string != nullptr);
		state.start_as_bash(interactive && !isatty(STDIN_FILENO));
		if (!lesh::runtime::apply_bash_options(state, inv))
			return 2;
		if (inv.list != lesh::runtime::invocation::listing::none) {
			lesh::runtime::list_for_invocation(state, inv.list);
			return 0;
		}
	}
	// THE SHIPPED EXTENSION BUILTINS (#165), installed once and before either mode
	// runs a byte. `lesh_leshnici` is linked by this executable and by nothing
	// below it, so this is the one place in the program that can name them - the
	// same argument, and the same line of the CMake graph, that makes
	// `install_prompt_modules` main's to pass.
	//
	// INSTALLED IN BOTH MODES AND GATED BY THE OPTION, rather than installed only
	// when interactive: `set -o leshnici` in a script has to be able to turn them
	// on, and a table that was never handed over could not be turned on by
	// anything. Which is also why the option and the install are two decisions -
	// the install says what EXISTS, the option says whether this shell looks.
	//
	// A collision with a core builtin is reported by `set_extension_builtins` and
	// leaves the shell running the core set; there is nothing useful to add here,
	// and refusing to start over it would be a worse answer than a POSIX shell.
	lesh::leshnici::install_builtins(state);
	// `-o leshnici` ON THE COMMAND LINE WINS; otherwise the default is
	// INTERACTIVE, which is #165's decision. A script sees the POSIX command
	// search and nothing else - which is what keeps the conformance corpus, every
	// line of it non-interactive, measuring the same shell it measured before.
	state.mutable_opts().leshnici = inv.leshnici.value_or(interactive);
	// `-o emacs` (#262): an interactive shell edits in emacs unless the command
	// line chose, as in bash and zsh; a script has neither on, as theirs do.
	if (interactive && !inv.editing_mode_named)
		state.mutable_opts().emacs = true;
	// THE DIRECTORY OPTIONS (#415): an interactive shell in the lesh preset
	// starts with autocd, autopushd, pushdignoredups and pushdminus on, the
	// .zshrc lines nearly everyone writes. A script, `-c` and every other
	// preset keep zsh's defaults, all four off, so no corpus sees them. Set
	// before init.lua and the rc, which may turn any of them off, and not over
	// one the command line named.
	if (interactive && state.current_emulation().shell == lesh::runtime::emulation::lesh)
		lesh::runtime::apply_interactive_defaults(state, inv.zsh_options);
	// The two aliases zsh starts with, which a .zshrc takes away with `unalias
	// run-help` (#486). A script does without: it would pay for them.
	if (interactive && state.like_zsh()) {
		state.set_alias("run-help", "man");
		state.set_alias("which-command", "whence");
	}
	// `leshper import` (#251), in both modes for the same reason: what it writes
	// is lesh's history file, and a script may write it as well as a prompt.
	// The data directory is the one an interactive session's store opens.
	lesh::ui::history::import_console importer{state};
	state.set_history_console(&importer);
	// `bindkey`, `zle -N` and `bind` (#369), in both modes: a script works on
	// keymaps of its own, as zsh's does with zle off, made on first use only.
	// An interactive session installs its editor's in place of this one.
	lesh::ui::leshper_binding_console keymaps;
	state.set_binding_console(&keymaps);
	// $0. With -c the operand after the command string is the command name, not
	// the first positional parameter - which is why first_argument is past it.
	// parse_invocation falls back to argv[0] when no operand names $0, so this
	// is set for every real invocation and shell_state's literal default never
	// reaches a running shell (issue #43). The guard is for an empty argv, not
	// for an ordinary one.
	if (inv.command_name != nullptr)
		state.set_script_name(inv.command_name);
	state.set_positional(argv + i);
	if (bash)
		state.keep_script_arguments(argv + i);

	if (script_path == nullptr && argc > 0 && argv[0] != nullptr)
		state.set_own_name(argv[0]);
	// THE ENV FILE (#355), before anything else is read or looked for: a script's
	// name may be on the $PATH it sets, and what it exports decides where the
	// other files are. The lesh preset's only, and `-f` reads no file.
	lesh::lua::locations places = lesh::lua::locations::from_environment();
	environment_in_process exported;
	if (state.current_emulation().shell == lesh::runtime::emulation::lesh && !inv.no_rc) {
		const lesh::tl::small_string path = places.env_file();
		// O_NONBLOCK: opening a FIFO would wait for its writer.
		if (const int fd = path.empty() ? -1 : ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		    fd >= 0) [[unlikely]] {
			lesh::runtime::tree_walking_executor executor{pool, state};
			if (const std::optional<int> left = executor.run_env_file(fd, path.c_str()))
				return executor.finish(*left);
			exported.publish(state.environment_block());
			places = lesh::lua::locations::from_environment();
		}
	}
	// `leshper lua check` (#277), in both modes as `leshper import` is: it reads
	// files and applies nothing.
	lesh::ui::lua_check_console lua_checker{state, std::move(places),
	                                        &lesh::leshnici::install_prompt_modules};
	state.set_lua_console(&lua_checker);

	lesh::tl::vector<lesh::tl::string> startup;
	if (state.current_emulation().shell == lesh::runtime::emulation::sh && inv.login) [[unlikely]] {
		std::string_view home;
		state.set_login_shell(true);
		startup.push_back(lesh::tl::string{"/etc/profile"});
		if (state.lookup("HOME", home) && !home.empty())
			startup.push_back(lesh::tl::concat(home, "/.profile"));
	}
	if (bash) {
		bash_startup_files(state, inv, interactive, startup);
		if (interactive && !controls_a_terminal())
			std::fputs("bash: no job control in this shell\n", stderr);
	}

	if (command_string) {
		state.set_command_string();
		// `-c` does not echo under `set -v`; see run_shell. Its last command may
		// replace the shell, as in dash, bash and zsh (#420) - a script's does
		// not, in any of the three, and does not here.
		// bash echoes it.
		return run_shell(command_string, pool, state, bash, nullptr, state.last_in_place(),
		                 startup);
	}
	if (script_path) {
		int script = ::open(script_path, O_RDONLY | O_CLOEXEC);
		// zsh's PATHSCRIPT: a script named without a slash that is not in the
		// working directory is looked for on $PATH.
		lesh::tl::string found;
		if (script < 0 && std::strchr(script_path, '/') == nullptr &&
		    state.zsh_option_on(static_cast<size_t>(lesh::runtime::zsh_opt::row("pathscript")))) {
			std::string_view path;
			if (state.lookup("PATH", path)) {
				size_t at = 0;
				while (script < 0 && at <= path.size()) {
					const size_t colon = path.find(':', at);
					found.assign(path.substr(at, colon == std::string_view::npos ? std::string_view::npos
					                                                         : colon - at));
					found += found.empty() ? "./" : "/";
					found.append(script_path);
					script = ::open(found.c_str(), O_RDONLY | O_CLOEXEC);
					if (colon == std::string_view::npos)
						break;
					at = colon + 1;
				}
			}
		}
		if (script < 0) {
			// zsh's words under its diagnostics, `$0` as it was started.
			if (state.opts().on(lesh::runtime::zsh_opt::opt::zshdiagnostics))
				std::fprintf(stderr, "%s: can't open input file: %s\n", argv[0], script_path);
			else
				std::fprintf(stderr, "lesh: %s: cannot open\n", script_path);
			return 127;
		}
		lesh::tl::string source = read_all(script, state.like_zsh());
		if (input_too_large())
			return 2;
		// Closed before the first command runs: held open, it reached every
		// command the script ran as an fd 3 the user never opened (#302).
		::close(script);
		if (!state.like_zsh()) {
			// bash runs no file with a NUL in its first line.
			const std::string_view line = source.view().substr(0, source.view().find('\n'));
			if (bash && line.find('\0') != std::string_view::npos) {
				std::fprintf(stderr, "%s: %s: cannot execute binary file\n", script_path, script_path);
				return 126;
			}
			lesh::runtime::drop_nul_bytes(source);
		} else {
			lesh::runtime::note_value(source);
		}
		return run_shell(source, pool, state, true, nullptr, false, startup);
	}
	// `-i` with input that is not a terminal is an ordinary POSIX invocation:
	// interactive is about SEMANTICS - which signals are fatal, whether an error
	// exits - not about line editing. There is nothing to edit when the input is
	// a file, so only a terminal gets the editor.
	//
	// Refusing it outright cost 1,800 conformance assertions: ten of the signal
	// files run the shell under test as `sh -i` with the case piped in.
	if (!interactive || !isatty(STDIN_FILENO)) {
		// Bound BEFORE a byte is read: what it records is where the script
		// begins, and read_all drains the descriptor to EOF on the next line.
		// A pipe or a terminal leaves it inert and nothing below changes (#67).
		lesh::runtime::script_input input{STDIN_FILENO};
		// dash reads a pipe ahead.
		if (state.current_emulation().shell != lesh::runtime::emulation::sh) {
			if (lesh::runtime::script_feed feed{STDIN_FILENO, state.like_zsh()}; feed.usable()) {
				const int status = run_shell({}, pool, state, true, &input, false, startup,
				                             prompts_on_pipe, interactive && state.like_zsh(), &feed);
				return feed.too_large() && input_too_large(true) ? 2 : status;
			}
		}
		lesh::tl::string source = read_all(STDIN_FILENO, state.like_zsh());
		if (input_too_large())
			return 2;
		if (state.like_zsh())
			lesh::runtime::note_value(source);
		else
			input.drop_nul_bytes(source);
		const int status = run_shell(source, pool, state, true, &input, false, startup,
		                             prompts_on_pipe, interactive && state.like_zsh());
		return input.too_large && input_too_large(true) ? 2 : status;
	}
	// A login shell's files first, as a script's: the terminal is the
	// session's to take.
	if (!startup.empty()) {
		lesh::runtime::tree_walking_executor executor{pool, state};
		for (const lesh::tl::string& file : startup) {
			executor.run_startup_file(file);
			if (executor.exit_requested())
				return executor.finish(state.last_status());
		}
	}
	// THE USER'S `$TERM`, for #97's floor check. lesh never exports a TERM it
	// invented (#393): a set TERM is used as-is by lesh and its children, and an
	// unset or empty one on an interactive tty is assumed xterm-256color by
	// lesh's own terminal_capabilities while the environment stays unset.
	return run_interactive(state, pool, std::getenv("TERM"), inv);
}

} // namespace
