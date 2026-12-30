#include "runtime/executor.h"
#include "substrate/unwind_canary.h"
#include "substrate/stack_room.h"

#include "substrate/numeric.h"

#include "runtime/alias_packs.h"
#include "runtime/bash_tables.h"
#include "runtime/diagnostic.h"
#include "runtime/history_expand.h"
#include "runtime/modifiers.h"
#include "runtime/name_filter.h"
#include "runtime/builtins.h"
#include "runtime/nul_values.h"
#include "runtime/own_functions.h"
#include "runtime/pattern.h"
#include "runtime/prompt_escapes.h"
#include "runtime/zpattern.h"
#include "runtime/script_host.h"
#include "runtime/shell_completion.h"
#include "runtime/signals.h"
#include "runtime/zsh_function_folders.h"
#include "leshtl/decimal.h"
#include "leshtl/find_byte.h"
#include "leshtl/nul_terminated.h"
#include "substrate/assert.h"
#include "substrate/fork_guard.h"
#include "substrate/shell_name.h"
#include "syntax/deparse.h"
#include "syntax/parser.h"

#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <csignal>
#include <cstdio>
#include <cstring>

#include <utility>

#include <unistd.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <spawn.h>
#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif

namespace lesh::runtime {

using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::token;
using syntax::token_kind;
using syntax::tree;

namespace {

// Puts the shell's idea of WHERE IT IS back when a nested source finishes (#76).
//
// An `eval`, a dot script and a trap body each read a source of their own, so
// `$LINENO` and any diagnostic inside one count that source's lines - which is
// what dash, bash and zsh all do for a dot script. What must not survive is the
// pointer: the nested trees die with run_source, and an offset left pointing into
// one would be measured against a buffer that is gone.
//
// RAII rather than a restore at the end of run_source, because that function
// returns from inside its loop for every unwind an `eval` can take.
class origin_guard : private unwind_canary::guard {
public:
	explicit origin_guard(shell_state& state) noexcept
		: _state(state), _saved(state.command_origin_now()) {}
	~origin_guard() { _state.restore_command_origin(_saved); }
	origin_guard(const origin_guard&) = delete;
	origin_guard& operator=(const origin_guard&) = delete;

private:
	shell_state& _state;
	shell_state::command_origin _saved;
};

// Pins `$LINENO` where it is for a trap action, or frees it for an `eval` in
// one, which counts its own lines.
class lineno_pin_guard : private unwind_canary::guard {
public:
	lineno_pin_guard(shell_state& state, bool pin) noexcept
		: _state(state), _saved(state.lineno_pin_now()) {
		if (pin)
			state.pin_lineno();
		else
			state.set_lineno_pin({});
	}
	~lineno_pin_guard() { _state.set_lineno_pin(_saved); }
	lineno_pin_guard(const lineno_pin_guard&) = delete;
	lineno_pin_guard& operator=(const lineno_pin_guard&) = delete;

private:
	shell_state& _state;
	shell_state::lineno_pin _saved;
};

// bash's $BASH_COMMAND while a trap runs: the command it came after. A null
// `text` leaves an outer trap's.
class command_pin_guard : private unwind_canary::guard {
public:
	command_pin_guard(shell_state& state, const tl::string* text) noexcept
		: _state(state), _pinned(text != nullptr),
		  _saved(_pinned ? state.exchange_command_pin(text) : nullptr) {}
	~command_pin_guard() {
		if (_pinned)
			(void)_state.exchange_command_pin(_saved);
	}
	command_pin_guard(const command_pin_guard&) = delete;
	command_pin_guard& operator=(const command_pin_guard&) = delete;

private:
	shell_state& _state;
	bool _pinned;
	const tl::string* _saved;
};

// What is running (shell_state::call_frame), set for a call, an `eval`, a dot
// script, a trap or a substitution, and the caller's put back however it ends.
class call_frame_guard : private unwind_canary::guard {
public:
	using frame = shell_state::call_frame;
	// A call, an `eval` or a dot script: `caller` outlives the guard.
	call_frame_guard(shell_state& state, frame::kind what, std::string_view name,
	                const shell_state::command_origin& caller) noexcept
		: _state(state) {
		_frame.name = name;
		_frame.what = what;
		_frame.caller = &caller;
		_frame.pin = state.lineno_pin_now();
		_frame.outer = &state.call_frame_now();
		state.set_call_frame(&_frame);
	}
	// A trap or a substitution, which a diagnostic does not name.
	call_frame_guard(shell_state& state, frame::kind what) noexcept : _state(state) {
		_frame.what = what;
		_frame.outer = &state.call_frame_now();
		state.set_call_frame(&_frame);
	}
	~call_frame_guard() { _state.set_call_frame(_frame.outer); }
	[[nodiscard]] frame& now() noexcept { return _frame; }
	call_frame_guard(const call_frame_guard&) = delete;
	call_frame_guard& operator=(const call_frame_guard&) = delete;

private:
	shell_state& _state;
	frame _frame;
};

// `$0` for a function call or a dot script under functionargzero (#343),
// read when the call starts as zsh's doshfunc reads it: with the option off
// the caller's `$0` carries through, the caller's own name included.
class argzero_guard : private unwind_canary::guard {
public:
	argzero_guard(shell_state& state, std::string_view name) noexcept
		: _state(state), _saved(state.argzero_now()) {
		if (state.opts().on(zsh_opt::opt::functionargzero))
			state.set_argzero(name);
	}
	~argzero_guard() { _state.set_argzero(_saved); }
	argzero_guard(const argzero_guard&) = delete;
	argzero_guard& operator=(const argzero_guard&) = delete;

private:
	shell_state& _state;
	std::string_view _saved;
};

// Tells the state a nested source's text is going away, on every way out of the
// frame that owns it. See shell_state::forget_source (#234).
class source_forgetter : private unwind_canary::guard {
public:
	source_forgetter(shell_state& state, std::string_view source) noexcept
		: _state(state), _source(source) {}
	~source_forgetter() { _state.forget_source(_source); }
	source_forgetter(const source_forgetter&) = delete;
	source_forgetter& operator=(const source_forgetter&) = delete;

private:
	shell_state& _state;
	std::string_view _source;
};

// Turns a wait(2) status into the value POSIX defines for `$?`.
int status_from_wait(int wait_status) noexcept {
	if (WIFEXITED(wait_status))
		return WEXITSTATUS(wait_status);
	if (WIFSIGNALED(wait_status))
		return 128 + WTERMSIG(wait_status);
	return 0;
}

// Whether a command's prefix assignments (`NAME=value`, already expanded) set
// PATH, which is what keeps such a command out of the hash table (#254).
bool assigns_path(const tl::arena_array<std::string_view>& assignments) noexcept {
	for (const std::string_view a : assignments)
		if (a.starts_with("PATH="))
			return true;
	return false;
}

// The path `command -p` searches: the one the system guarantees finds the standard
// utilities, whatever $PATH holds. That is the whole point of the option -
// `PATH= command -p cat` must still run cat, which is command-p.tst's 'executing
// with standard path'.
std::string_view standard_path() {
	static const tl::string value = [] {
		const size_t needed = confstr(_CS_PATH, nullptr, 0);
		if (needed == 0)
			return tl::string{"/usr/bin:/bin"};
		tl::string out;
		out.resize(needed);
		confstr(_CS_PATH, out.data(), needed);
		// confstr counts the terminating NUL; a string_view over it would carry the
		// NUL into the middle of a candidate pathname.
		out.resize(needed - 1);
		return out;
	}();
	return value;
}

// A pathname made absolute against the LOGICAL working directory - $PWD when it
// can be believed, and the real one otherwise, which is the rule `cd` and `pwd`
// already follow.
//
// POSIX requires `command -v` to write an ABSOLUTE pathname, and both a relative
// operand (`command -v ./foo`) and a relative PATH entry (`PATH=. command -v foo`)
// reach here.
tl::string absolute_pathname(const shell_state& state, std::string_view path) {
	if (!path.empty() && path[0] == '/')
		return tl::string{path};
	// The FOURTH copy of this rule, and the comment above was already claiming to
	// follow it while doing something weaker: `$PWD` was taken on the strength of
	// being absolute alone, so a stale or inherited-and-wrong one was believed here
	// after #51 had stopped believing it in `cd` and `pwd`. One caller of one rule.
	tl::string base = state.logical_working_directory();
	if (base.empty())
		return tl::string{path};
	if (base.empty() || base.back() != '/')
		base += '/';
	base.append(path);
	return base;
}

// Searches PATH and runs what it finds.
//
// execve takes a path, not a command name, and macOS has no execvpe - so either
// the environment goes through `environ` and we use execvp, or the search is
// explicit. Explicit, because the child's environment is built from shell state,
// and assigning to environ to smuggle it into execvp is the hidden coupling this
// design avoids.
//
// ONE SEARCH, TWO WAYS TO RUN WHAT IT FINDS (#290). `attempt(file, argv)` is
// either `execve`, which returns only on failure, or `posix_spawn`, which
// returns either way; it answers true when `file` now runs and false with errno
// saying why not. The order of the candidates, which errno means "keep looking"
// and which is the answer, and the ENOEXEC retry all live in this one template,
// so the spawn lane cannot drift from the fork lane on any of them.
//
// POSIX 2.9.1.1: when execve rejects a file with ENOEXEC - no shebang, no magic
// number - the shell runs it as a SHELL SCRIPT rather than reporting a format
// error. `self` is this shell's own executable, resolved at startup, because
// argv[0] is not a usable path when the shell was itself found on PATH.
//
// Answers false, errno set, when the shell could not be run either.
template <class Attempt>
bool run_as_script(Attempt& attempt, std::string_view self, const char* file, char** argv) {
	if (self.empty())
		return false;
	// The same lesh, started without the exec when it can be (#330).
	if (attempt.no_shebang_in_place(self, file, argv))
		return true;
	// argv becomes: <self> <file> <the original arguments after argv[0]>.
	tl::vector<char*> rewritten;
	tl::string self_owned{self};
	tl::string file_owned{file};
	rewritten.push_back(self_owned.data());
	rewritten.push_back(file_owned.data());
	for (size_t i = 1; argv[i] != nullptr; ++i)
		rewritten.push_back(argv[i]);
	rewritten.push_back(nullptr);
	return attempt.start(self_owned.c_str(), rewritten.data());
}

// `dir` and `name` as one pathname in `into`, false when it does not fit.
bool join_candidate(std::string_view dir, std::string_view name, char (&into)[PATH_MAX]) {
	if (dir.empty())
		dir = ".";
	if (dir.size() + 1 + name.size() >= sizeof into)
		return false;
	std::memcpy(into, dir.data(), dir.size());
	into[dir.size()] = '/';
	std::memcpy(into + dir.size() + 1, name.data(), name.size());
	into[dir.size() + 1 + name.size()] = '\0';
	return true;
}

// The first executable file of that name along PATH, true when there is one.
bool first_along_path(std::string_view path_value, std::string_view name, char (&found)[PATH_MAX]) {
	for (size_t at = 0; at <= path_value.size();) {
		const size_t colon = std::min(path_value.find(':', at), path_value.size());
		struct stat info;
		if (join_candidate(path_value.substr(at, colon - at), name, found) &&
		    ::access(found, X_OK) == 0 && ::stat(found, &info) == 0 && S_ISREG(info.st_mode))
			return true;
		at = colon + 1;
	}
	return false;
}

// zsh looks for a `#!` interpreter written without a slash along PATH, which the
// kernel does not: `#!sh`, `#!echo foo`. Asked only once nothing else ran the
// command. False, errno as it was, when `file` is no such script.
template <class Attempt>
[[gnu::cold]] bool run_named_interpreter(Attempt& attempt, std::string_view path_value,
                                         const char* file, char** argv) {
	const int saved = errno;
	char head[256];
	const int fd = ::open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	const ssize_t got = fd < 0 ? 0 : ::read(fd, head, sizeof head);
	if (fd >= 0)
		::close(fd);
	std::string_view line{head, got > 0 ? static_cast<size_t>(got) : 0};
	const size_t end = line.find('\n');
	char program[PATH_MAX];
	bool ran = false;
	if (line.starts_with("#!") && end != std::string_view::npos && ::access(file, X_OK) == 0) {
		line = line.substr(2, end - 2);
		while (line.ends_with(' ') || line.ends_with('\t'))
			line.remove_suffix(1);
		line.remove_prefix(std::min(line.find_first_not_of(' '), line.size()));
		const size_t space = std::min(line.find(' '), line.size());
		tl::string name{line.substr(0, space)};
		tl::string argument{line.substr(std::min(space + 1, line.size()))};
		if (!name.empty() && name.view().find('/') == std::string_view::npos &&
		    first_along_path(path_value, name.view(), program)) {
			tl::string file_owned{file};
			tl::vector<char*> rewritten;
			rewritten.push_back(name.data());
			if (!argument.empty())
				rewritten.push_back(argument.data());
			rewritten.push_back(file_owned.data());
			for (size_t i = 1; argv[i] != nullptr; ++i)
				rewritten.push_back(argv[i]);
			rewritten.push_back(nullptr);
			ran = attempt.start(program, rewritten.data());
		}
	}
	if (!ran)
		errno = saved;
	return ran;
}

// The same for the command argv names, looked for as the search does.
template <class Attempt>
[[gnu::cold]] bool run_script_of_named(Attempt& attempt, std::string_view path_value, char** argv) {
	if (!attempt.may_lack_interpreter() || g_diagnostic_state == nullptr ||
	    !g_diagnostic_state->like_zsh())
		return false;
	if (std::strchr(argv[0], '/') != nullptr)
		return run_named_interpreter(attempt, path_value, argv[0], argv);
	char file[PATH_MAX];
	return first_along_path(path_value, argv[0], file) &&
	       run_named_interpreter(attempt, path_value, file, argv);
}

// Answers 0 when something now runs, and otherwise the errno that says why
// nothing does, rather than acting on it.
//
// Split out of exec_or_die because the `exec` builtin must be able to SURVIVE a
// failure: POSIX lets an interactive shell report and carry on, and a process
// that has already _exit()ed cannot. A forked child still wants exec_or_die.
//
// `remembered` is the command hash table's pathname for argv[0] (#254), tried
// FIRST and alone - one attempt where the search below makes one per `$PATH`
// directory up to the match. Any failure falls through to the full search, so
// a remembered pathname whose file has gone costs one ENOENT and is never the
// answer by itself.
template <class Attempt>
int search_and_run(Attempt& attempt, char** argv, std::string_view path_value,
                   std::string_view self_path, const char* remembered = nullptr) {
	if (std::strchr(argv[0], '/') != nullptr) {
		if (attempt(argv[0], argv))
			return 0;
		if (errno == ENOEXEC && run_as_script(attempt, self_path, argv[0], argv))
			return 0;
		if (errno == ENOENT && run_script_of_named(attempt, path_value, argv))
			return 0;
	} else {
		if (remembered != nullptr) {
			if (attempt(remembered, argv))
				return 0;
			if (errno == ENOEXEC && run_as_script(attempt, self_path, remembered, argv))
				return 0;
		}
		// PATH_MAX on the stack, as command_hash's search (#350): a candidate
		// that does not fit is one execve would refuse with ENAMETOOLONG, which
		// is what it is recorded as.
		char candidate[PATH_MAX];
		const size_t name_size = std::strlen(argv[0]);
		size_t at = 0;
		int last_errno = ENOENT;
		while (at <= path_value.size()) {
			const size_t colon = path_value.find(':', at);
			std::string_view dir = path_value.substr(
				at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
			if (dir.empty())
				dir = ".";
			if (dir.size() + 1 + name_size >= sizeof candidate) {
				last_errno = ENAMETOOLONG;
				if (colon == std::string_view::npos)
					break;
				at = colon + 1;
				continue;
			}
			std::memcpy(candidate, dir.data(), dir.size());
			candidate[dir.size()] = '/';
			std::memcpy(candidate + dir.size() + 1, argv[0], name_size + 1);
			if (attempt(candidate, argv))
				return 0;
			// Found it, and it is a script without a shebang. This is the one
			// "failure" that is not a failure.
			if (errno == ENOEXEC && run_as_script(attempt, self_path, candidate, argv))
				return 0;
			// Only ENOENT means "keep looking"; anything else is the real answer.
			if (errno != ENOENT)
				last_errno = errno;
			// No process for this one is no reason to run another's file.
			if (errno == EAGAIN) [[unlikely]]
				break;
			if (colon == std::string_view::npos)
				break;
			at = colon + 1;
		}
		errno = last_errno;
		if (last_errno == ENOENT && run_script_of_named(attempt, path_value, argv))
			return 0;
	}
	return errno;
}

// The question both lanes ask of a file before running it (#330), answered
// from `not_lesh_scripts` when the shell already knows. `learn` where the
// answer outlives the call - in the shell itself; a forked child's copy of the
// table dies with it, which is why `plan_exec` asks in the shell first. A
// missing file is remembered with the rest: next time execve says so itself,
// one call either way.
script_kind classify_script(const shell_state& state, const char* file, char* const* args,
                            char* const* envp, fresh_invocation& inv, bool learn) {
	if (state.not_lesh_scripts().known_other(file))
		return script_kind::other;
	const script_kind kind = lesh_shebang(file, args, envp, state.own_identity(), inv);
	if (kind != script_kind::lesh && learn) {
		const int saved = errno;
		state.not_lesh_scripts().note_other(file);
		errno = saved;
	}
	return kind;
}

// The fork lane's attempt: execve, which never comes back from a success.
//
// `in_place` is the shell whose `fresh_shell` may run a lesh script in this
// process instead (#330): set only in a forked child that is about to become
// its command, and only when the state has a host to lend. Null - the `exec`
// builtin, which has no child to spend - and every script is exec'd.
struct exec_attempt {
	char** env;
	const shell_state* in_place = nullptr;

	// execve gives ENOENT for the file and for its interpreter alike.
	[[nodiscard]] bool may_lack_interpreter() const noexcept { return true; }
	bool start(const char* file, char** args) const {
		execve(file, args, env);
		return false;
	}
	// Returns only when `inv` is not one the host will run.
	void become(fresh_invocation& inv) const {
		const fresh_shell* host = in_place->fresh_shell_host();
		if (host->accepts(inv.argv.data()))
			host->run(inv.argv.data(), env, inv.own_path.c_str());
	}
	bool operator()(const char* file, char** args) const {
		if (in_place != nullptr) {
			fresh_invocation inv;
			switch (classify_script(*in_place, file, args, env, inv, false)) {
				case script_kind::lesh:
					become(inv);
					break;
				case script_kind::missing:
					return false;
				case script_kind::other:
					break;
			}
		}
		return start(file, args);
	}
	bool no_shebang_in_place(std::string_view self, const char* file, char** args) const {
		if (in_place == nullptr)
			return false;
		fresh_invocation inv;
		if (no_shebang(self, in_place->own_identity(), file, args, inv))
			become(inv);
		return false;
	}
};

// The spawn lane's attempt: `posix_spawn`, whose failure comes back as the
// return value - there is no child to report it - and is handed to the search
// as errno, as execve's is.
//
// A LESH SCRIPT IS FORKED INSTEAD (#330), when the state has a host to lend:
// a fork, the spawn's own attributes applied by hand - the group, the
// dispositions SETSIGDEF names, the mask - and the child becomes the fresh
// lesh. Decided before the fork, so a child that exists always runs: nothing
// is left for it to report that the shell would have had to.
struct spawn_attempt {
	pid_t& pid;
	const posix_spawnattr_t& attr;
	char** envp;
	const shell_state& state;
	const fresh_shell* host;
	const sigset_t& defaults;
	const sigset_t& mask;
	bool set_group;
	pid_t group;
	// The terminal its new group is given, or -1. The command then starts
	// suspended (spawn_without_fork), so it cannot look before it has it.
	int tty = -1;
	// A file that was there gave ENOENT: its interpreter was not.
	mutable bool lacked_interpreter = false;

	[[nodiscard]] bool may_lack_interpreter() const noexcept { return lacked_interpreter; }
	bool start(const char* file, char** args) const {
		work_begins();
		const int rc = ::posix_spawn(&pid, file, nullptr, &attr, args, envp);
		if (rc == 0) {
			if (tty >= 0) {
				(void)::tcsetpgrp(tty, pid);
				(void)::kill(pid, SIGCONT);
			}
			return true;
		}
		lacked_interpreter = lacked_interpreter || rc == ENOENT;
		errno = rc;
		return false;
	}
	bool fork_fresh(fresh_invocation& inv) const {
		const pid_t child = fork_shell();
		if (child == -1)
			return false;
		if (child == 0) {
			if (set_group)
				(void)::setpgid(0, group);
			// Before SIGTTOU is at its default again.
			if (tty >= 0)
				(void)::tcsetpgrp(tty, ::getpgrp());
			struct sigaction dfl{};
			dfl.sa_handler = SIG_DFL;
			sigemptyset(&dfl.sa_mask);
			for (int signo = 1; signo < NSIG; ++signo)
				if (sigismember(&defaults, signo) == 1)
					(void)::sigaction(signo, &dfl, nullptr);
			(void)::sigprocmask(SIG_SETMASK, &mask, nullptr);
			host->run(inv.argv.data(), envp, inv.own_path.c_str());
			_exit(127);  // unreachable: `run` ends the process
		}
		// Both sides set the group, as `spawn` does: whichever runs first wins.
		if (set_group)
			(void)::setpgid(child, group == 0 ? child : group);
		pid = child;
		return true;
	}
	bool operator()(const char* file, char** args) const {
		// A candidate that does not exist is skipped by a cheap probe (#425): on
		// macOS a failed posix_spawn builds and tears down a process (~15 us), and
		// a long PATH pays it per directory. Any other outcome goes to the spawn.
		if (::access(file, F_OK) != 0 && (errno == ENOENT || errno == ENOTDIR))
			return false;
		if (host != nullptr) {
			fresh_invocation inv;
			switch (classify_script(state, file, args, envp, inv, true)) {
				case script_kind::lesh:
					if (host->accepts(inv.argv.data()))
						return fork_fresh(inv);
					break;
				case script_kind::missing:
					return false;
				case script_kind::other:
					break;
			}
		}
		return start(file, args);
	}
	bool no_shebang_in_place(std::string_view self, const char* file, char** args) const {
		if (host == nullptr)
			return false;
		fresh_invocation inv;
		return no_shebang(self, state.own_identity(), file, args, inv) &&
		       host->accepts(inv.argv.data()) && fork_fresh(inv);
	}
};

// An attempt that runs the file it is handed under another argv[0]: zsh's
// `exec -a NAME`, `exec -l` and the `-` precommand modifier. The search still
// looks for the command by its own name.
template <class Attempt>
struct renamed_attempt {
	Attempt& inner;
	char* name;

	[[nodiscard]] bool may_lack_interpreter() const noexcept { return inner.may_lack_interpreter(); }
	bool start(const char* file, char** args) const { return inner.start(file, args); }
	bool no_shebang_in_place(std::string_view self, const char* file, char** args) const {
		return inner.no_shebang_in_place(self, file, args);
	}
	bool operator()(const char* file, char** args) const {
		char* const was = args[0];
		args[0] = name;
		const bool ran = inner(file, args);
		const int saved = errno;
		args[0] = was;
		errno = saved;
		return ran;
	}
};

template <class Attempt>
int search_and_run_as(Attempt& attempt, char** argv, std::string_view path_value,
                      std::string_view self_path, const char* remembered, char* argv0) {
	if (argv0 == nullptr) [[likely]]
		return search_and_run(attempt, argv, path_value, self_path, remembered);
	renamed_attempt<Attempt> renamed{attempt, argv0};
	return search_and_run(renamed, argv, path_value, self_path, remembered);
}

int search_and_exec(char** argv, char** env, std::string_view path_value,
                    std::string_view self_path, const char* remembered = nullptr,
                    const shell_state* in_place = nullptr, char* argv0 = nullptr) {
	exec_attempt exec{env, in_place != nullptr && in_place->fresh_shell_host() != nullptr
	                           ? in_place
	                           : nullptr};
	return search_and_run_as(exec, argv, path_value, self_path, remembered, argv0);
}

// THE TWO STREAMS A COMMAND RUN IN THIS PROCESS CAN WRITE, flushed before its
// redirections are applied and again before they are put back (#324).
//
// Not `fflush(NULL)`. On macOS that walks every FILE the process has, taking
// each one's lock, ~1k instructions a call - four calls an iteration of a loop
// that does nothing. And it reached no stream these call sites need: a builtin
// writes through stdout and stderr only - there is no `print -u`, and the FILEs
// the shell opens itself (`.`'s script, the file `fc` edited) are read-only. stdout
// first, then stderr, which is the order `fflush(NULL)` walked them in.
//
// THE FORK SITES KEEP `fflush(NULL)`, deliberately. A FILE the shell never
// names - a file Lua opened with `io.open` - is copied into a child with its
// unwritten bytes, and the child's own `fflush(NULL)` before `_exit` writes them
// a second time unless the parent emptied them first.
void flush_command_streams() {
	std::fflush(stdout);
	std::fflush(stderr);
}

// How a command that could not be run is reported - by the forked child whose
// exec failed, or by the shell whose `posix_spawn` did (#290). One function so
// the two lanes give the same words and the same status.
//
// `not found`, dash's wording, rather than strerror's `No such file or
// directory`. The search looked in every directory on $PATH; naming the errno
// of the last attempt describes one of them and reads as a complaint about a
// file the user never mentioned. Every other failure - a permission, a
// directory, an unreadable format - IS about the one file that was found, so
// there strerror is exactly right.
//
// POSIX: 127 when the command was not found, 126 when it was found but could
// not be executed.
//
// zsh's words under zshdiagnostics: `command not found: x` for a name the
// search did not find, and the lowered strerror before the name for anything
// else, `no such file or directory: ./x` and `permission denied: ./x` among them.
// A command not found that came through aliases gets #61's chain after zsh's
// words (owner, 2026-12-23): `command not found: x (via alias a → b)`. zsh has
// no chain, so without an alias the line is zsh's to the byte.
// A script whose `#!` names a program that will not run is there, and says so:
// `./x: bad interpreter: /nosuch: no such file or directory`. The search passes
// one over, so a name it did not find is looked for again.
bool report_bad_interpreter(const shell_state& state, const char* name, int failure) {
	const auto refuses = [failure, &state](const char* file) {
		const int fd = ::open(file, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return false;
		char head[256];
		const ssize_t n = ::access(file, X_OK) == 0 ? ::read(fd, head, sizeof head) : 0;
		::close(fd);
		std::string_view text{head, n > 0 ? static_cast<size_t>(n) : 0};
		if (!text.starts_with("#!"))
			return false;
		text = text.substr(2, text.find('\n') - 2);
		text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
		text = text.substr(0, text.find_first_of(" \t"));
		if (text.empty())
			return false;
		// The usual unseen byte is a file's `\r`.
		const bool cr = text.ends_with('\r');
		text.remove_suffix(cr ? 1 : 0);
		const char* const reason = std::strerror(failure);
		if (state.current_emulation().shell == emulation::bash)
			report("%s: %.*s%s: bad interpreter: %s", file, static_cast<int>(text.size()),
			       text.data(), cr ? "^M" : "", reason);
		else
			report_zsh({}, "%s: bad interpreter: %.*s%s: %c%s", file, static_cast<int>(text.size()),
		           text.data(), cr ? "^M" : "", reason[0] | 0x20, reason + 1);
		return true;
	};
	if (failure != ENOENT && failure != ENOEXEC)
		return false;
	if (std::strchr(name, '/') != nullptr)
		return refuses(name);
	std::string_view path;
	if (!state.lookup("PATH", path))
		return false;
	while (!path.empty()) {
		const std::string_view dir = path.substr(0, path.find(':'));
		path.remove_prefix(std::min(dir.size() + 1, path.size()));
		tl::string file{dir.empty() ? std::string_view{"."} : dir};
		file += '/';
		file.append(name);
		if (refuses(file.c_str()))
			return true;
	}
	return false;
}

int report_exec_failure(const char* name, int failure) {
	const shell_state* state = g_diagnostic_state;
	// A name too long for the system is no command there is; bash says so only
	// of one it had to search for.
	const bool absent =
	    failure == ENOENT || (failure == ENAMETOOLONG && state != nullptr &&
	                          (state->current_emulation().shell != emulation::bash ||
	                           std::strchr(name, '/') == nullptr));
	if (state != nullptr && state->opts().on(zsh_opt::opt::zshdiagnostics)) {
		if (report_bad_interpreter(*state, name, failure))
			return failure == ENOENT ? 127 : 126;
		if (failure == ENOENT && std::strchr(name, '/') == nullptr) {
			write_zsh_prefix(stderr, {});
			std::fputs("command not found: ", stderr);
			write_visible(stderr, name);
			write_alias_chain(stderr);
			std::fputc('\n', stderr);
		} else
			report_zsh_errno({}, failure, name);
		return absent ? 127 : 126;
	}
	// bash looks for a command with an empty name and finds none.
	if (name[0] == '\0' && state != nullptr &&
	    state->current_emulation().shell == emulation::bash)
		failure = ENOENT;
	if (state != nullptr && state->current_emulation().shell == emulation::bash &&
	    report_bad_interpreter(*state, name, failure))
		return 126;
	report("%s: %s", name, failure == ENOENT ? "not found" : std::strerror(failure));
	return failure == ENOENT || absent ? 127 : 126;
}

[[noreturn]] void exec_or_die(char** argv, char** env, std::string_view path_value,
                              std::string_view self_path, const char* remembered,
                              const shell_state* in_place, char* argv0) {
	const int failure =
		search_and_exec(argv, env, path_value, self_path, remembered, in_place, argv0);
	// _exit, not exit: never flush buffers inherited from the parent.
	_exit(report_exec_failure(argv[0], failure));
}

// What a capture holds takes `more` bytes: false past the memory limit (#493),
// and then nobody reads on. `into` is an arena array or a string.
template <class Text>
[[nodiscard]] bool capture_takes(Text& into, const char* bytes, size_t more) {
	if (into.size() + more > into.capacity() &&
	    !tl::memory_limit::has_room(std::max(into.capacity() * 2, into.size() + more))) [[unlikely]] {
		tl::memory_limit::pass();
		return false;
	}
	if constexpr (std::is_same_v<Text, tl::string>)
		into.append(std::string_view{bytes, more});
	else
		std::memcpy(into.extend(more), bytes, more);
	return true;
}

// The text of a sink into the word. A sink that met the limit has lost some of
// it, and its substitution fails (runner_adapter).
void take_text(tl::string& text, tl::arena_array<char>& out) {
	if (text.size() - 1 < tl::memory_limit::kCounted - 1) [[likely]]
		copy_bytes(out.extend(text.size()), text.data(), text.size());
	else if (!text.empty() && !tl::memory_limit::passed())
		(void)capture_takes(out, text.data(), text.size());
	// The sinks keep their storage between substitutions, but not that of a
	// large one.
	if (text.capacity() >= size_t{1} << 20) [[unlikely]]
		text = tl::string{};
}

// Nobody reads what these write any more: they end as at a closed pipe, also
// one that would not write again for a while. What they inherited as ignored
// would not end them, so then it is the next signal.
void end_writers(const signal_state& signals, const pid_t* pids, size_t count) noexcept {
	if (!tl::memory_limit::passed()) [[likely]]
		return;
	const int signo = !signals.ignore_reaches_command(SIGPIPE)   ? SIGPIPE
	                  : !signals.ignore_reaches_command(SIGTERM) ? SIGTERM
	                                                             : SIGKILL;
	for (size_t i = 0; i < count; ++i)
		if (pids[i] > 0)
			(void)::kill(pids[i], signo);
}

// The status a command reports when one of its redirections failed.
//
// POSIX only requires "greater than zero", so this follows dash, which answers 2
// for every shape and every position: a missing file, a never-opened fd, a fd
// that `>&-` closed; on a regular builtin, an external command, a compound
// command, a function and a pipeline stage. lesh answered 1, which is also what a
// command that RAN and failed reports - and a redirection error means the command
// never ran at all, so the two deserve different numbers.
// redirection_error_status() answers it, or 1 after a nomatch failure (#338).
[[maybe_unused]] constexpr int kRedirectionError = 2;
// The status dash reports for `set -u` on an unset parameter and for `${x?}`.
constexpr int kExpansionError = 2;
// The status `.` reports when the script cannot be found or read. dash answers 2,
// and the operand of `.` is not a command name - so 127, which lesh answered
// before, was the status of a command search that never happened. dot-p.tst only
// requires non-zero, so this follows the reference shell.
constexpr int kDotNotFound = 2;

// What run_redirections_only's forked child reports back about the ONE thing its
// exit status cannot carry alone (#70): whether it performed a command
// substitution while expanding a redirection operand, and if so, what that
// substitution's status was. The exit status already means "did the redirection
// itself succeed" (0 or kRedirectionError), and a substitution can legitimately
// report the very same 2 - `>file$(exit 2)` - so the two questions need separate
// channels, and this is the one a pipe carries.
struct redirection_substitution {
	bool happened;
	int status;
};

// How a both-descriptor operator opens its file: `&>` as `>`, `&>>` as `>>`,
// and zsh's `&>|` and `&>>|` (#379) as `>|` and `>>|`.
token_kind both_as(token_kind op) noexcept {
	switch (op) {
		case token_kind::amp_dgreat: return token_kind::dgreat;
		case token_kind::amp_clobber: return token_kind::clobber;
		case token_kind::amp_dgreat_clobber: return token_kind::dgreat_clobber;
		default: return token_kind::great;
	}
}

// bash's `M-` after `>&` or `<&`: a descriptor to move.
bool moves_descriptor(std::string_view target) noexcept {
	if (target.size() < 2 || target.back() != '-')
		return false;
	for (const char c : target.substr(0, target.size() - 1))
		if (c < '0' || c > '9')
			return false;
	return true;
}

// A redirection's default fd when none was written: `>` means 1, `<` means 0.
int default_fd_for(token_kind op) noexcept {
	switch (op) {
		case token_kind::less: case token_kind::dless: case token_kind::dless_dash:
		case token_kind::tless: case token_kind::less_and: case token_kind::less_great:
			return STDIN_FILENO;
		default:
			return STDOUT_FILENO;
	}
}

} // namespace

// Remembers what fd `fd` holds, so restore_fds can put it back.
//
// The copy is made at fd 10 or above, not at the lowest free fd. dup(2) hands
// back the lowest, which a LATER redirection on the same command then targets:
// with fd 3 open, `{ ...; } 3>&2 4>&3` saved fd 3 into fd 4 and the second
// redirection overwrote the copy, so the restore put back the wrong file. dash
// saves from 10 for the same reason.
//
// CLOEXEC because the saved copy is the shell's bookkeeping: an external command
// run inside the construct - `{ ls; } 3>&2` - must not inherit it.
bool tree_walking_executor::save_fd(int fd, tl::arena_array<saved_fd>* restore) {
	// A standard stream is about to move, for this command or for good (`exec
	// >f`): the builtin context reads it anew at the next call (#433).
	if (fd <= STDERR_FILENO)
		_state.note_context_change();
	if (restore == nullptr)
		return true;
	// fd 1 inside a layered `$( )` (#331 phase 3): the capture's sink stands
	// aside while the redirection holds, so `echo x >&2` and `{ ...; } >f`
	// write where they say. Pushed BEFORE the fd's own entry, so the restore,
	// which runs backwards, puts the fd back first and the sink after it.
	bool stood_aside = false;
	if (fd == STDOUT_FILENO && _capture_layers != 0) [[unlikely]] {
		if (tl::string* const sink = _state.captured_output(); sink != nullptr) {
			_suspended_sinks.push_back({sink, -1});
			_state.set_captured_output(nullptr);
			restore->push({saved_fd::sink, 0});
			stood_aside = true;
		}
	}
	// EBADF is not a failure: it is the answer. The fd was CLOSED, so putting
	// it back means closing it, and that is what the sentinel records. Pushing
	// nothing here is what leaked fds past their construct (#34).
	const int flags = fcntl(fd, F_GETFD);
	const uint32_t mark =
		in_layer() ? static_cast<uint32_t>(_layer_fds.size()) : saved_fd::kNoLayer;
	if (flags == -1 && errno == EBADF) {
		restore->push({fd, saved_fd::closed, false, mark});
		return true;
	}
	const int copy = flags == -1 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 10);
	if (copy == -1) {
		report("%d: %s", fd, std::strerror(errno));
		return false;
	}
	// The copy a lazy fork's child points at its pipe (become_layer_child).
	if (stood_aside) [[unlikely]]
		_suspended_sinks.back().copy = copy;
	note_copy(copy);
	restore->push({fd, copy, (flags & FD_CLOEXEC) != 0, mark});
	return true;
}

// Applies one redirection. Returns false on failure, having reported why.
//
// Called after fork and before exec for external commands, and around the call
// for builtins - which run in this process and therefore need their fds put back.
bool tree_walking_executor::apply_redirection(const tree& t, node_index n,
                                              tl::arena_array<saved_fd>* restore,
                                              redirect_walk& walk) {
	const node& self = t[n];

	// The operator sits immediately before the target word. `aux` holds the
	// explicit fd, or the sentinel when none was written.
	const token& op_token = syntax::redirect_operator(t, self);
	if (op_token.kind == token_kind::pipe_amp) [[unlikely]]
		return join_stderr_to_pipe(restore, walk);
	const std::string_view target_text =
		t.text_of_token(t.token_at(self.last_token));

	// The target is a word and gets expanded: `> $out` has to work. Field
	// splitting must not apply - POSIX makes a redirection target expanding to
	// more than one field an error, and treating it as one word is the behaviour
	// dash has.
	expander ex = make_expander();
	tl::arena_array<std::string_view> fields{_pool, 2};
	// zsh's `: >glob.tmp/{a,b}` (#347, D02glob's %prep): a target with a brace
	// group, on a file operator, is brace-expanded into one target per word -
	// and `cat <{a,b}` into one source per word (#353).
	const bool braced = (t.token_at(self.last_token).flags & syntax::flag_brace) != 0 &&
	                    self.children_count == 1 &&
	                    (op_token.kind == token_kind::great || op_token.kind == token_kind::dgreat ||
	                     op_token.kind == token_kind::clobber || op_token.kind == token_kind::less) &&
	                    !_state.opts().on(zsh_opt::opt::ignorebraces);
	// Most targets are one word that can be read without the expander.
	std::string_view simple;
	tl::arena_array<char> joined{_pool, 0};  // `simple` may view it
	const bool is_simple = self.children_count == 1 && read_simple_target(target_text, joined, simple);
	// zsh globs a file operator's target too; under nomatch (#338) one that
	// matches nothing is an error, and one that matches is the file it names.
	// And bash's `>"$@"` is as many targets as it has fields.
	const bool globbed = !braced && !is_simple && self.children_count == 1 &&
	                     (may_glob_target(target_text, word_splits::any) ||
	                      (_state.opts().on(zsh_opt::opt::basharrays) &&
	                       target_text.find('@') != std::string_view::npos &&
	                       target_text.find('$') != std::string_view::npos)) &&
	                     (op_token.kind == token_kind::great || op_token.kind == token_kind::dgreat ||
	                      op_token.kind == token_kind::clobber || op_token.kind == token_kind::less ||
	                      op_token.kind == token_kind::great_and || op_token.kind == token_kind::amp_great ||
	                      op_token.kind == token_kind::amp_dgreat || _state.opts().on(zsh_opt::opt::basharrays));
	// `cat < <(ls)` (#400): the target node's expansion, which reads the token's
	// flag, rather than its text through expand_value.
	const bool process_sub =
		(t.token_at(self.last_token).flags & syntax::flag_process_sub) != 0 && self.children_count == 1;
	if (process_sub && !_started_operands.empty()) [[unlikely]] {
		for (const started_operand& started : _started_operands)
			if (started.redirect == &self)
				fields.push(started.text.view());
	}
	if (!fields.empty()) [[unlikely]] {
		// Started before the fork: the operand as the shell expanded it.
	} else if (is_simple) {
		fields.push(simple);
	} else if (braced || process_sub) [[unlikely]] {
		(void)ex.expand_word(t, t.child_of(self, 0), fields);
	} else if (globbed) [[unlikely]] {
		(void)ex.expand_globbed_target(target_text, fields);
	} else {
		// Reparse the target as a standalone word so the expander sees it whole.
		const std::string_view expanded =
			ex.expand_value(target_text, value_context::redirection_operand);
		fields.push(expanded);
	}
	// `set -u` in a redirection target is as fatal as anywhere else: dash exits 2
	// for `dash -u -c '> $x'` rather than creating a file called the empty string.
	if (expansion_failed(ex))
		return false;
	// Several targets are bash's ambiguous redirect. Under multios each is a
	// target of its own, in order, exactly as `>a >b` writes them.
	// None is too, in bash.
	if (fields.size() != 1 && (fields.empty() ? _state.opts().on(zsh_opt::opt::basharrays)
	                                          : !walk.multios)) [[unlikely]] {
		report("%.*s: ambiguous redirect", static_cast<int>(target_text.size()),
		       target_text.data());
		return false;
	}
	if (fields.empty())
		fields.push(std::string_view{});
	// A file target that opens fd 1 under another name reached the capture
	// pipe from a forked body; in a layer it would reach the shell's own
	// stdout (#440). Decided on the expanded word, before this redirection
	// touches anything: the child goes on and opens it onto its pipe.
	if (lazy_layer() && _state.captured_output() != nullptr && !process_sub) [[unlikely]] {
		const bool dup = (op_token.kind == token_kind::great_and ||
		                  op_token.kind == token_kind::less_and) &&
		                 !(op_token.kind == token_kind::great_and && self.aux == 0xFFFFFFFFu &&
		                   names_a_file(fields[0]));
		if (!dup)
			for (const std::string_view target : fields)
				if (target_reaches_stdout(target)) {
					if (fork_out_of_layer(shell_state::unscoped::output))
						return false;
					break;
				}
	}
	// zsh's `>&p` and `<&p`: the coprocess's input and output.
	if (fields[0] == "p" && (op_token.kind == token_kind::great_and ||
	                         op_token.kind == token_kind::less_and)) [[unlikely]]
		if (!coprocess_target(op_token.kind == token_kind::great_and, fields[0]))
			return false;

	// zsh's and bash's `>&file` also spelled with the 1 it stands for, and zsh's
	// with any descriptor: `N>&file` is `N>file 2>&N`.
	const emulation shell = _state.current_emulation().shell;
	const bool both = op_token.kind == token_kind::great_and && self.aux != syntax::kVariableFd &&
	                  (self.aux == 0xFFFFFFFFu ||
	                   (shell != emulation::sh &&
	                    (self.aux == STDOUT_FILENO || shell != emulation::bash))) &&
	                  names_a_file(fields[0]) &&
	                  (shell != emulation::bash || !moves_descriptor(fields[0]));
	// `&>file`, `&>>file`, and zsh's and bash's `>&file` naming no descriptor:
	// standard output to the file, and standard error with it.
	if (op_token.kind == token_kind::amp_great || op_token.kind == token_kind::amp_dgreat ||
	    op_token.kind == token_kind::amp_clobber ||
	    op_token.kind == token_kind::amp_dgreat_clobber ||
	    both) [[unlikely]] {
		for (const std::string_view field : fields)
			if (!redirect_both(both_as(op_token.kind),
			                   both && self.aux != 0xFFFFFFFFu ? static_cast<int>(self.aux)
			                                                   : STDOUT_FILENO,
			                   field, restore, walk))
				return false;
		return true;
	}

	if (self.aux == syntax::kVariableFd) [[unlikely]] {
		if ((op_token.kind == token_kind::great_and || op_token.kind == token_kind::less_and) &&
		    fields[0] == "-")
			return close_variable_fd(t, self, restore, walk);
		const int fd = variable_fd(t, self);
		if (fd < 0)
			return false;
		if (!open_onto(op_token.kind, fd, fields[0]))
			return false;
		return variable_fd_opened(t, self, fd, restore);
	}
	const int fd = self.aux == 0xFFFFFFFFu ? default_fd_for(op_token.kind)
	                                       : static_cast<int>(self.aux);
	if (fd > walk.highest)
		walk.highest = fd;
	// bash's `N>&M-`: a copy of M, and M closed.
	if ((op_token.kind == token_kind::great_and || op_token.kind == token_kind::less_and) &&
	    shell == emulation::bash && moves_descriptor(fields[0])) [[unlikely]] {
		const std::string_view source = fields[0].substr(0, fields[0].size() - 1);
		const numeric_result from = parse_integer(source, numeric_site::redirection_target_fd);
		if (!save_once(fd, restore, walk) || !open_onto(op_token.kind, fd, source))
			return false;
		const int moved = static_cast<int>(from.value);
		if (moved == fd)
			return true;
		if (moved > walk.highest)
			walk.highest = moved;
		if (!save_once(moved, restore, walk))
			return false;
		close(moved);
		return true;
	}

	// Saved BEFORE anything is opened, because open(2) hands back the LOWEST free
	// descriptor - which is `fd` itself whenever `fd` is closed. Saving afterwards
	// therefore recorded a copy of the file the redirection had just opened as if
	// it were the fd's previous contents, and the restore reinstated that instead
	// of closing: `{ :; } 3>/dev/null` left fd 3 pointing at /dev/null forever.
	//
	// ONCE PER FD PER COMMAND: the restore wants what the fd held before the
	// command, and a later redirection of the same fd has nothing to add to that.
	// Under multios a second copy would be worse than redundant - a copy of the
	// multio's own pipe keeps its writer from ever seeing the end of it (#353).
	if (!save_once(fd, restore, walk))
		return false;

	const target_kind kind = kind_of(op_token.kind, fields[0]);
	for (const std::string_view target : fields) {
		bool joining = false;
		if (!before_target(walk, fd, kind, joining))
			return false;
		if (!open_onto(op_token.kind, fd, target))
			return false;
		if (!after_target(walk, fd, kind, joining))
			return false;
	}
	return true;
}

// FD 1 BY ANOTHER NAME (#440). In a layered `$( )` fd 1 is the shell's, where
// a forked body had the capture pipe, so a target that opens fd 1 must fork
// the body first. What differs between the lanes is the NAME /dev/fd/1 (or
// /proc/.../fd/1): every other fd, and every file under its own name, is the
// same file in both. So the question is whether the path passes through that
// name, and neither realpath nor stat can answer it on macOS - realpath of
// /dev/fd/1 with fd 1 a file is the file's own path, and fdesc's stat of a
// pipe is an inode of its own. The walk resolves the directory with realpath
// and follows the last component's symlinks itself, so /dev/stdout becomes
// /dev/fd/1 and is caught before fdesc turns it into anything else.
//
// The spelling settles nearly every target first, and for free: an absolute
// path that never mentions dev or proc, or a relative one that does not with
// $PWD not mentioning them either, is left alone - `>/dev/null`, `>file` and
// `>/tmp/out` cost a substring scan. A symlink elsewhere that leads to
// /dev/stdout is the price: it writes to the shell's stdout, as before.
bool tree_walking_executor::target_reaches_stdout(std::string_view target) const {
	const auto mentions = [](std::string_view s) {
		return s.find("dev") != std::string_view::npos || s.find("proc") != std::string_view::npos;
	};
	if (target.empty() || target == "/dev/null" || target.size() >= PATH_MAX)
		return false;
	if (!mentions(target)) {
		if (target[0] == '/')
			return false;
		std::string_view pwd;
		if (_state.lookup("PWD", pwd) && !pwd.empty() && !mentions(pwd))
			return false;
	}
	// Directly in /dev or /dev/fd, read by its words with the empty and `.`
	// ones dropped: only root makes a symlink there, so `/dev/stderr` and
	// `//dev/./fd/2` are answered without a call (a walk costs ~10us on macOS).
	if (target[0] == '/') {
		std::string_view words[4];
		size_t count = 0;
		bool settled = true;
		for (size_t at = 0; at < target.size() && settled;) {
			const size_t end = std::min(target.find('/', at), target.size());
			const std::string_view word = target.substr(at, end - at);
			at = end + 1;
			if (word.empty() || word == ".")
				continue;
			if (word == ".." || count == 3)
				settled = false;
			else
				words[count++] = word;
		}
		if (settled && count >= 2 && words[0] == "dev") {
			if (count == 2 && words[1] != "fd")
				return words[1] == "stdout";
			if (count == 3 && words[1] == "fd" && !words[2].empty() &&
			    words[2].find_first_not_of("0123456789") == std::string_view::npos)
				return words[2].find_first_not_of('0') != std::string_view::npos &&
				       words[2].substr(words[2].find_first_not_of('0')) == "1";
		}
	}
	char path[PATH_MAX];
	std::memcpy(path, target.data(), target.size());
	path[target.size()] = '\0';
	for (int hops = 0; hops < 8; ++hops) {
		char* const slash = std::strrchr(path, '/');
		const char* const base = slash != nullptr ? slash + 1 : path;
		if (*base == '\0' || std::strcmp(base, ".") == 0 || std::strcmp(base, "..") == 0)
			return false;
		char dir[PATH_MAX];
		if (slash == nullptr) {
			std::memcpy(dir, ".", 2);
		} else if (slash == path) {
			std::memcpy(dir, "/", 2);
		} else {
			std::memcpy(dir, path, static_cast<size_t>(slash - path));
			dir[slash - path] = '\0';
		}
		char full[PATH_MAX];
		if (::realpath(dir, full) == nullptr)
			return false;
		const size_t at = std::strlen(full);
		const size_t base_size = std::strlen(base);
		const size_t sep = full[at - 1] == '/' ? 0 : 1;
		if (at + sep + base_size >= PATH_MAX)
			return false;
		const size_t dir_size = at + sep;
		if (sep != 0)
			full[at] = '/';
		std::memcpy(full + dir_size, base, base_size + 1);
		const std::string_view name{full};
		if (name == "/dev/fd/1" || (name.starts_with("/proc/") && name.ends_with("/fd/1")))
			return true;
		struct stat st {};
		if (::lstat(full, &st) != 0 || !S_ISLNK(st.st_mode))
			return false;
		char link[PATH_MAX];
		const ssize_t n = ::readlink(full, link, sizeof(link) - 1);
		if (n <= 0)
			return false;
		link[n] = '\0';
		if (link[0] == '/') {
			std::memcpy(path, link, static_cast<size_t>(n) + 1);
		} else {
			if (dir_size + static_cast<size_t>(n) >= PATH_MAX)
				return false;
			std::memcpy(path, full, dir_size);
			std::memcpy(path + dir_size, link, static_cast<size_t>(n) + 1);
		}
	}
	return false;
}

namespace {
// The name in a `{name}` prefix token.
std::string_view variable_fd_name(const tree& t, const node& r) noexcept {
	const std::string_view text = t.text_of_token(t.token_at(r.first_token));
	return text.size() >= 2 ? text.substr(1, text.size() - 2) : text;
}
// A descriptor a `{name}` prefix recorded, when `value` is exactly one.
int recorded_fd(std::string_view value) noexcept {
	if (value.empty() || value[0] < '0' || value[0] > '9')
		return -1;
	const numeric_result n = parse_integer(value, numeric_site::redirection_target_fd);
	return n.status == numeric_parse::ok ? static_cast<int>(n.value) : -1;
}
} // namespace

// zsh's words where zsh words them, the shell's own prefix otherwise.
#define VFD_REPORT(...)                                        \
	do {                                                       \
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))    \
			report_zsh({}, __VA_ARGS__);                       \
		else                                                   \
			report(__VA_ARGS__);                               \
	} while (false)

int tree_walking_executor::variable_fd(const tree& t, const node& r) {
	const std::string_view name = variable_fd_name(t, r);
	if (_state.is_readonly(name)) {
		VFD_REPORT("can't allocate file descriptor to readonly parameter %.*s",
		       static_cast<int>(name.size()), name.data());
		return -1;
	}
	// zsh's noclobber: a name still holding a descriptor a `{name}` opened
	// is not overwritten - the descriptor would be lost, and stay open.
	std::string_view held;
	if (_state.opts().no_clobber &&
	    _state.current_emulation().shell != emulation::bash && _state.lookup(name, held)) {
		const int fd = recorded_fd(held);
		if (fd >= 10 && fd < 74 && (_variable_fds & (uint64_t{1} << (fd - 10))) != 0 &&
		    fcntl(fd, F_GETFD) != -1) {
			VFD_REPORT("can't clobber parameter %.*s containing file descriptor %d",
			       static_cast<int>(name.size()), name.data(), fd);
			return -1;
		}
	}
	for (int fd = 10;; ++fd) {
		if (fcntl(fd, F_GETFD) == -1 && errno == EBADF)
			return fd;
		if (fd >= 65535) {
			report("%.*s: %s", static_cast<int>(name.size()), name.data(), std::strerror(EMFILE));
			return -1;
		}
	}
}

bool tree_walking_executor::variable_fd_opened(const tree& t, const node& r, int fd,
                                               tl::arena_array<saved_fd>* restore) {
	char digits[12];
	const int n = std::snprintf(digits, sizeof digits, "%d", fd);
	if (fd >= 10 && fd < 74)
		_variable_fds |= uint64_t{1} << (fd - 10);
	// Opened inside a layer, it is closed at its boundary, as a child's would
	// be at its exit (#331).
	if (in_layer()) [[unlikely]]
		_layer_fds.push_back({fd, saved_fd::closed});
	if (!_state.assign_parameter(variable_fd_name(t, r), {digits, static_cast<size_t>(n)})) {
		close(fd);
		return false;
	}
	// `shopt -s varredir_close`: closed with the command's other redirections.
	if (restore != nullptr && (_state.opts().shopts & shopt::kCloseVariableFds) != 0) [[unlikely]]
		restore->push({fd, saved_fd::closed});
	return true;
}

bool tree_walking_executor::close_variable_fd(const tree& t, const node& r,
                                              tl::arena_array<saved_fd>* restore,
                                              redirect_walk& walk) {
	const std::string_view name = variable_fd_name(t, r);
	if (_state.is_readonly(name)) {
		VFD_REPORT("can't close file descriptor from readonly parameter %.*s",
		       static_cast<int>(name.size()), name.data());
		return false;
	}
	std::string_view held;
	bool has = false;
	if (name[0] >= '0' && name[0] <= '9') {
		const numeric_result nth = parse_integer(name, numeric_site::redirection_target_fd);
		has = nth.status == numeric_parse::ok && nth.value > 0 &&
		      _state.positional_at(static_cast<size_t>(nth.value), held);
	} else {
		has = _state.lookup(name, held);
	}
	const int fd = has ? recorded_fd(held) : -1;
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (fd < 0 && bash) {
		report("%.*s: ambiguous redirect", static_cast<int>(name.size()), name.data());
		return false;
	}
	if (fd < 0) {
		VFD_REPORT("parameter %.*s does not contain a file descriptor",
		       static_cast<int>(name.size()), name.data());
		return false;
	}
	if (fd >= 10 && fd < 74)
		_variable_fds &= ~(uint64_t{1} << (fd - 10));
	// The parent's descriptor comes back at the layer's boundary (#331).
	if (in_layer()) [[unlikely]]
		(void)save_fd_for_layer(fd);
	// bash puts it back after any command but `exec`, and minds no closed one.
	if (bash && !save_once(fd, restore, walk))
		return false;
	if (close(fd) == -1 && !bash) {
		const int error = errno;
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics)) {
			char what[48];
			std::snprintf(what, sizeof what, "failed to close file descriptor %d", fd);
			report_zsh_reason({}, what, error);
		} else {
			report("%d: %s", fd, std::strerror(error));
		}
		return false;
	}
	return true;
}

#undef VFD_REPORT

// zsh's `p` after `>&` or `<&`, replaced by the coprocess's descriptor,
// written where the view outlives this call. bash and sh name a file `p`.
[[gnu::noinline]] bool tree_walking_executor::coprocess_target(bool output, std::string_view& target) {
	const emulation shell = _state.current_emulation().shell;
	if (shell == emulation::sh || shell == emulation::bash)
		return true;
	const int fd = output ? _state.coprocess().write : _state.coprocess().read;
	if (fd < 0) {
		report("p: bad file descriptor");
		return false;
	}
	const int n = std::snprintf(_coprocess_digits, sizeof _coprocess_digits, "%d", fd);
	target = std::string_view{_coprocess_digits, static_cast<size_t>(n)};
	return true;
}

// `|&`'s `2>&1`, which has no target word to expand: standard error onto
// whatever standard output is once the command's own redirections are done.
[[gnu::noinline]] bool tree_walking_executor::join_stderr_to_pipe(
	tl::arena_array<saved_fd>* restore, redirect_walk& walk) {
	if (walk.highest < STDERR_FILENO)
		walk.highest = STDERR_FILENO;
	if (!save_once(STDERR_FILENO, restore, walk))
		return false;
	bool joining = false;
	if (!before_target(walk, STDERR_FILENO, target_kind::output, joining))
		return false;
	if (!open_onto(token_kind::great_and, STDERR_FILENO, "1"))
		return false;
	return after_target(walk, STDERR_FILENO, target_kind::output, joining);
}

// Whether `>&target` names a file rather than a descriptor: zsh's and bash's
// reading, not the sh preset's, of a target that is not `-` and not digits.
[[gnu::noinline]] bool tree_walking_executor::names_a_file(std::string_view target) const noexcept {
	if (_state.current_emulation().shell == emulation::sh || target == "-" ||
	    target.empty())
		return false;
	for (const char c : target)
		if (c < '0' || c > '9')
			return true;
	return false;
}

// `fd`, standard output most often, onto `target` as `op` opens it, and
// standard error a copy.
[[gnu::noinline]] bool tree_walking_executor::redirect_both(token_kind op, int fd, std::string_view target,
                                          tl::arena_array<saved_fd>* restore,
                                          redirect_walk& walk) {
	if (!save_once(fd, restore, walk) ||
	    (fd != STDERR_FILENO && !save_once(STDERR_FILENO, restore, walk)))
		return false;
	if (walk.highest < std::max(fd, STDERR_FILENO))
		walk.highest = std::max(fd, STDERR_FILENO);
	if (!open_onto(op, fd, target))
		return false;
	if (fd != STDERR_FILENO && dup2(fd, STDERR_FILENO) == -1) {
		report("%d: %s", STDERR_FILENO, std::strerror(errno));
		return false;
	}
	return true;
}

namespace {
// open_target's answer for an open that a signal ended with nothing to report.
constexpr int kOpenGivenUp = -2;

bool is_fifo(const char* path) noexcept {
	struct stat st{};
	return ::stat(path, &st) == 0 && S_ISFIFO(st.st_mode);
}
} // namespace

// The signal, new since the last command boundary, that ends the wait for a
// fifo's other end, or 0. SIGCHLD ends none. In a layered `$( )` a SIGINT is the
// body's end and any other is the shell's, which waits for the body. Where the
// shell opens in the place of a command, only what would have ended the command.
int tree_walking_executor::open_ends_for() {
	if (g_stage_news != 0) [[unlikely]]
		look_while_waiting();
	const signal_state& signals = _state.signals();
	if (!signals.any_pending()) [[likely]]
		return 0;
	const bool layered = _state.layer_depth() != 0;
	for (int s = 1; s < kMaxSignal; ++s) {
		if (s == SIGCHLD || !signals.fresh(s))
			continue;
		if (s == hung_up_by())
			return s;
		if (_opens_for != opener::shell ? ends_a_utility(s)
		    : layered ? s == SIGINT
		              : signals.interrupts_command(s) ||
		                    signals.disposition_of(s) == disposition::handler)
			return s;
	}
	return 0;
}

// `open(2)` for a redirection. Only a fifo's waits, for its other end, and a
// caught signal ends that wait (#472) as each shell has it, measured:
//
//   zsh    says nothing, the command does not run, status 1;
//   bash   runs the trap and waits again;
//   dash   reports EINTR, status 2.
//
// A keyboard interrupt with no trap abandons the line in all three. A command
// that runs in a process of its own opens there and dies of the signal, so where
// the shell opens in its place the status is 128 + the signal; not in dash,
// which opens in the shell.
//
// Any other signal, a child's exit above all, and any other file: open again.
int tree_walking_executor::open_target(char* path, int flags) {
	if (g_caught == 0) [[likely]]
		return ::open(path, flags, 0666);
	return open_unless_signalled(path, flags);
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::open_unless_signalled(char* path, int flags) {
	const emulation shell = _state.current_emulation().shell;
	for (;;) {
		int signo = 0;
		const int fd = open_unless(path, flags, 0666, [&] {
			signo = open_ends_for();
			return signo != 0 && is_fifo(path);
		});
		if (fd >= 0 || errno != EINTR) [[likely]]
			return fd;
		signo = open_ends_for();
		if (signo == 0 || !is_fifo(path))
			continue;
		const bool layered = _state.layer_depth() != 0;
		if (shell == emulation::sh && !layered && !hung_up() && _opens_for != opener::subshell) {
			errno = EINTR;
			return -1;
		}
		if (_opens_for != opener::shell) {
			_open_ended_by = signo;
			return kOpenGivenUp;
		}
		if (shell != emulation::bash || layered || hung_up() ||
		    _state.signals().interrupts_command(signo))
			return kOpenGivenUp;
		run_pending_traps();
		if (_exit_requested || _flow != control_flow::normal)
			return kOpenGivenUp;
	}
}

// `>&17` with no 17 open, in zsh's words where they are asked for.
[[gnu::cold, gnu::noinline]] static void report_descriptor(const shell_state& state,
                                                           const char* target, int error) {
	if (state.opts().on(zsh_opt::opt::zshdiagnostics))
		report_zsh_reason({}, target, error);
	else
		report("%s: %s", target, std::strerror(error));
}

// Opens one redirection target onto `fd`. Returns false on failure, having
// reported why.
bool tree_walking_executor::open_onto(token_kind op, int fd, std::string_view target) {
	// NUL-terminate for open(2). Owned to the end of this function, which is as
	// long as `path` is read: every open(2) and every error message below takes it
	// (#226).
	tl::arena_blocks blocks{_pool};
	char* path = blocks.take(target.size() + 1, 1);
	std::memcpy(path, target.data(), target.size());
	path[target.size()] = '\0';

	int opened = -1;
	switch (op) {
		case token_kind::less:
			opened = open_target(path, O_RDONLY);
			break;
		case token_kind::great:
			// `set -C`: `>` refuses to truncate a file that already exists. O_EXCL is
			// how that is done without a window between the test and the open.
			//
			// An existing file that is NOT REGULAR is still fair game - `>/dev/null`
			// has to keep working, and redir-p.tst checks exactly that - and so is
			// an empty one under zsh's clobberempty. The file is opened and the
			// DESCRIPTOR asked, as zsh does: on macOS a stat of `/dev/fd/N` fails
			// with EBADF, N open, while another process looks the same name up, and
			// `2> >(cmd)` was refused at random (#497).
			if (_state.opts().no_clobber) {
				opened = open_target(path, O_WRONLY | O_CREAT | O_EXCL);
				if (opened == -1 && errno == EEXIST) {
					struct stat st{};
					opened = open_target(path, O_WRONLY);
					if (opened >= 0) {
						if (::fstat(opened, &st) != 0 ||
						    (S_ISREG(st.st_mode) &&
						     (st.st_size != 0 ||
						      !_state.opts().on(zsh_opt::opt::clobberempty)))) {
							::close(opened);
							opened = -1;
							errno = EEXIST;
						}
					} else if (opened == -1) {
						// A directory or a device says why; a file is one that exists.
						const int why = errno;
						errno = ::stat(path, &st) == 0 && !S_ISREG(st.st_mode) ? why : EEXIST;
					}
				}
				break;
			}
			[[fallthrough]];
		case token_kind::clobber:
			// `>|` overrides noclobber, which is the whole reason the operator exists.
			opened = open_target(path, O_WRONLY | O_CREAT | O_TRUNC);
			break;
		case token_kind::dgreat:
			// zsh's noclobber covers `>>` too: it appends to a file that exists
			// and creates none, unless appendcreate - which sh and ksh have on.
			opened = open_target(path,
			              _state.opts().no_clobber && !_state.opts().on(zsh_opt::opt::appendcreate)
			                  ? O_WRONLY | O_APPEND
			                  : O_WRONLY | O_CREAT | O_APPEND);
			break;
		case token_kind::dgreat_clobber:
			// zsh's `>>|` and `>>!`: append, creating the file whatever
			// noclobber and appendcreate say.
			opened = open_target(path, O_WRONLY | O_CREAT | O_APPEND);
			break;
		case token_kind::less_great:
			opened = open_target(path, O_RDWR | O_CREAT);
			break;
		case token_kind::great_and:
		case token_kind::less_and: {
			// `2>&1` duplicates a descriptor rather than opening a file, and
			// `2>&-` closes one.
			if (target == "-") {
				close(fd);
				return true;
			}
			// A FILE DESCRIPTOR IS AN `int`, so a number too large to be one is not
			// invalid in some new way - it is invalid in the way `>&99` already is,
			// and it takes the SAME diagnostic and the same status rather than a
			// second one invented here (#62). The accumulator used to overflow on the
			// way to that answer, which is undefined behaviour.
			//
			// Saturating, which is what #59 chose for an over-large arithmetic
			// literal, would be meaningless at this site: a literal that will not fit
			// still has a nearest representable value to stand in for it, whereas
			// there is no "largest file descriptor" for a clamp to land on - every
			// candidate is either a descriptor the script never wrote or one it did
			// not mean. So the number is refused, and the diagnostic names the
			// descriptor the script actually asked for.
			//
			// THE TWO FAILURES KEEP THEIR OWN WORDINGS because they are different
			// complaints: `>&x` names no descriptor at all, and `>&<huge>` names one
			// the system cannot have. Both end the redirection at 2.
			const numeric_result parsed =
				parse_integer(target, numeric_site::redirection_target_fd);
			if (parsed.status == numeric_parse::not_a_number) {
				report("%s: bad file descriptor", path);
				return false;
			}
			if (parsed.status == numeric_parse::out_of_range) {
				report_descriptor(_state, path, EBADF);
				return false;
			}
			const int source = static_cast<int>(parsed.value);
			// `3>&3` copies nothing, so sh and bash do not mind 3 being closed.
			if (source == fd && !_state.like_zsh())
				return true;
			// `>&n` on an n not open for output is refused before anything is
			// displaced: redir-p.tst's 'output duplication, failure (unreadable
			// file descriptor)'. `<&n` is the same copy and no shell looks at the
			// mode there, so `1<&2` works and a reader finds out by itself (#471).
			// `>&10` with 10 closed: a copy the shell keeps under that number is
			// no descriptor the script opened.
			const bool own = source >= 10 && source < 74 &&
			                 (_saved_copies & (uint64_t{1} << (source - 10))) != 0 &&
			                 (fcntl(source, F_GETFD) & FD_CLOEXEC) != 0;
			const int flags = own ? -1 : fcntl(source, F_GETFL);
			if (flags == -1) {
				report_descriptor(_state, path, own ? EBADF : errno);
				return false;
			}
			const int access = flags & O_ACCMODE;
			const bool writable = access == O_WRONLY || access == O_RDWR;
			if (op == token_kind::great_and && !writable) {
				report("%d: not open for output", source);
				return false;
			}
			if (dup2(source, fd) == -1) {
				report("%d: %s", source, std::strerror(errno));
				return false;
			}
			return true;
		}
		default:
			return true;
	}

	if (opened == kOpenGivenUp)
		return false;
	if (opened == -1) {
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh_errno({}, errno, target);
		else
			report("%s: %s", path, std::strerror(errno));
		return false;
	}
	if (opened != fd) {
		// dup2 can still refuse `fd` - one past what the system allows - and the
		// redirection has not happened then: carrying on would run the command
		// with its output going wherever the fd already pointed.
		const bool moved = dup2(opened, fd) != -1;
		const int error = errno;
		close(opened);
		if (!moved) {
			report("%d: %s", fd, std::strerror(error));
			return false;
		}
	}
	return true;
}

// A token's text with its LINE CONTINUATIONS removed, in arena storage.
//
// POSIX 2.2.1 removes `\<newline>` before the input is tokenised, but the lexer
// records the extent a token SPANS rather than the text it means - it owns no
// memory and cannot rewrite the input (#9) - so every reader of a token's text as
// a NAME has to do the removal itself. Returns the original view when there is
// nothing to remove, which is almost always, and costs nothing then - and takes
// no block from `blocks` then either.
std::string_view tree_walking_executor::joined_text(std::string_view text,
                                                    tl::arena_blocks& blocks) {
	size_t at = text.find('\\');
	if (at == std::string_view::npos)
		return text;
	char* block = blocks.take(text.size() == 0 ? 1 : text.size(), 1);
	size_t written = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
			++i;
			continue;
		}
		block[written++] = text[i];
	}
	return {block, written};
}

// Feeds a here-document body to its fd - stdin unless one was written. See
// input_holding for how the body gets there.
bool tree_walking_executor::apply_here_doc(const tree& t, node_index n,
                                           tl::arena_array<saved_fd>* restore,
                                           redirect_walk& walk) {
	const syntax::here_doc_body& body = t.here_doc_at(t[n].aux);
	std::string_view text = t.here_doc_text(t[n].aux);

	// `<<-` strips leading tabs from every LINE of the body. In an expanding body
	// a backslash-newline joins two physical lines into one, so the tabs after it
	// are mid-line and stay, as in dash, bash and zsh; an escaped backslash
	// before the newline joins nothing.
	// Both rewrites below land in the arena, owned for this call by `blocks`
	// (#350): a here-document in a loop body costs no heap per iteration.
	tl::arena_blocks blocks{_pool};
	if (body.strip_tabs) {
		char* const stripped = blocks.take(text.size(), 1);
		size_t kept = 0;
		bool at_line_start = true;
		bool escaped = false;
		for (const char c : text) {
			if (at_line_start && c == '\t')
				continue;
			stripped[kept++] = c;
			at_line_start = c == '\n' && !(escaped && body.expand);
			escaped = c == '\\' && !escaped;
		}
		text = std::string_view{stripped, kept};
	}

	// An unquoted delimiter means the body is expanded: parameters, command
	// substitution and arithmetic, but NOT field splitting or pathname expansion
	// - the body is one blob of text, not a word list.
	if (body.expand) {
		// make_expander, not a hand-built one: `set -u` was recorded and inert here
		// while every other expansion site honoured it, which is exactly the reason
		// there is one factory (see the comment on it).
		expander ex = make_expander();
		const std::string_view result =
			ex.expand_value(text, value_context::here_document_body);
		// A fatal expansion error in the BODY fails the redirection rather than the
		// shell. `${a?}` in a body was reported and then ignored, so
		// `echo not printed <<END` printed it (redir-p.tst:436) - the site #35 left
		// out of the fatal-error wiring. Deliberately not expansion_failed(), which
		// also arranges for a non-interactive shell to exit: dash prints the
		// diagnostic, skips the command, and carries on to the next one, and it is a
		// REDIRECTION error, which POSIX 2.8.1 does not make fatal for a command
		// other than a special builtin.
		if (ex.fatal_error())
			return false;
		// The expander's blocks outlive it in `blocks`, so the result is read
		// where it was written.
		ex.hand_blocks_to(blocks);
		text = result;
	}

	// `3<<END` feeds the body to fd 3, not to stdin. Hardcoding STDIN_FILENO here
	// made `cat 3<<END <&3` read the terminal, and made
	// `{ cat <&5; ...; } <<A 3<<B 4<<C 5<<D` see only the last body - redir-p.tst's
	// 'here-document with non-default file descriptor' and 'multiple
	// here-documents on single command'.
	if (body.fd == syntax::kVariableFd) [[unlikely]] {
		const int fd = variable_fd(t, t[n]);
		return fd >= 0 && feed_input(fd, text, nullptr, walk) && variable_fd_opened(t, t[n], fd, restore);
	}
	const int fd = body.fd == 0 ? STDIN_FILENO : static_cast<int>(body.fd);

	return feed_input(fd, text, restore, walk);
}

// Feeds `cmd <<< word` (#352): the word expanded as a redirection operand is,
// with no field splitting, no globbing and no brace expansion, and one newline
// appended. zsh, bash and ksh agree on all of it; an array is its elements
// joined by spaces, as in zsh, and an empty word is the newline alone.
bool tree_walking_executor::apply_here_string(const tree& t, node_index n,
                                              tl::arena_array<saved_fd>* restore,
                                              redirect_walk& walk) {
	const node& self = t[n];
	const std::string_view word = t.text_of_token(t.token_at(self.last_token));
	expander ex = make_expander();
	const std::string_view value = ex.expand_value(word, value_context::redirection_operand);
	if (expansion_failed(ex))
		return false;
	tl::arena_blocks blocks{_pool};
	char* const line = blocks.take(value.size() + 1, 1);
	std::memcpy(line, value.data(), value.size());
	line[value.size()] = '\n';
	if (self.aux == syntax::kVariableFd) [[unlikely]] {
		const int fd = variable_fd(t, self);
		return fd >= 0 && feed_input(fd, {line, value.size() + 1}, nullptr, walk) &&
		       variable_fd_opened(t, self, fd, restore);
	}
	const int fd = self.aux == 0xFFFFFFFFu ? STDIN_FILENO : static_cast<int>(self.aux);
	return feed_input(fd, {line, value.size() + 1}, restore, walk);
}

// Puts `text` on `fd` for the command to read: a here-document's body or a
// here-string's line. THE SHELL WRITES IT, AND NOTHING IS FORKED (#352, #331).
//
// Saved before anything is made, for the same reason apply_redirection saves
// before it opens: pipe(2) returns the lowest free descriptors, so with `fd`
// closed the pipe lands ON it and a save taken afterwards would record the
// pipe as the fd's previous contents.
bool tree_walking_executor::feed_input(int fd, std::string_view text,
                                       tl::arena_array<saved_fd>* restore,
                                       redirect_walk& walk) {
	if (fd > walk.highest)
		walk.highest = fd;
	if (!save_once(fd, restore, walk))
		return false;
	// Under multios the text is one more input, read in its place: `cat <a <<END`
	// and `cat <a <<< x` read a and then the text, as zsh does.
	bool joining = false;
	if (!before_target(walk, fd, target_kind::input, joining))
		return false;
	const int source = input_holding(text);
	if (source == -1)
		return false;
	// The source may already BE `fd` - pipe(2) and mkstemp(3) hand back the
	// lowest free descriptor, and `fd` is free whenever it was closed. Closing it
	// then would throw away the text.
	if (source != fd) {
		const bool moved = dup2(source, fd) != -1;
		const int error = errno;
		close(source);
		if (!moved) {
			report("%d: %s", fd, std::strerror(error));
			return false;
		}
	}
	return after_target(walk, fd, target_kind::input, joining);
}

// A descriptor that reads back `text` and then end of file, or -1 having
// reported why.
//
// A PIPE, FILLED BEFORE THE COMMAND RUNS, when the text fits its buffer: no
// filesystem and nothing to clean up. The write end is made non-blocking and
// the write is simply tried. macOS takes 64 KiB into an empty pipe and Linux's
// default is the same (F_GETPIPE_SZ), but neither promises it - a short write
// is the answer, and the pipe is thrown away unread. Beyond that, or after a
// short write, AN UNLINKED TEMPORARY FILE in $TMPDIR, written whole and read
// from its start, which is what bash does for a large body and zsh for every
// one. The pipe used to take only _PC_PIPE_BUF (512 bytes on macOS) and fork a
// writer process for anything larger; a fork per here-document of a page of
// text is what this replaces.
int tree_walking_executor::input_holding(std::string_view text) {
	constexpr size_t kPipeFill = 64 * 1024;
	if (text.size() <= kPipeFill) {
		int pipe_fds[2];
		if (pipe(pipe_fds) == -1) {
			report("pipe: %s", std::strerror(errno));
			return -1;
		}
		ssize_t written = 0;
		if (!text.empty()) {
			// The write end's file description only: the command's read end is a
			// description of its own and stays blocking. Up to PIPE_BUF bytes
			// into an empty pipe cannot block, so the common short text skips
			// the call.
			if (text.size() > PIPE_BUF)
				(void)fcntl(pipe_fds[1], F_SETFL, O_NONBLOCK);
			written = write(pipe_fds[1], text.data(), text.size());
		}
		const int error = errno;
		close(pipe_fds[1]);
		if (written == static_cast<ssize_t>(text.size()))
			return pipe_fds[0];
		close(pipe_fds[0]);
		if (written == -1 && error != EAGAIN) {
			report("here-document: %s", std::strerror(error));
			return -1;
		}
	}

	std::string_view dir;
	if (!_state.lookup("TMPDIR", dir) || dir.empty())
		dir = "/tmp";
	constexpr std::string_view kName = "/lesh-here.XXXXXX";
	tl::arena_blocks blocks{_pool};
	char* const path = blocks.take(dir.size() + kName.size() + 1, 1);
	std::memcpy(path, dir.data(), dir.size());
	std::memcpy(path + dir.size(), kName.data(), kName.size());
	path[dir.size() + kName.size()] = '\0';
	const int file = mkstemp(path);
	if (file == -1) {
		report("here-document: %s: %s", path, std::strerror(errno));
		return -1;
	}
	// Unlinked at once: the open descriptor is the file's only name, so no exit,
	// signal or exec can leave it behind.
	(void)unlink(path);
	size_t done = 0;
	while (done < text.size()) {
		const ssize_t put = write(file, text.data() + done, text.size() - done);
		if (put < 0 && errno == EINTR)
			continue;
		if (put <= 0) {
			report("here-document: %s", std::strerror(put < 0 ? errno : ENOSPC));
			close(file);
			return -1;
		}
		done += static_cast<size_t>(put);
	}
	if (lseek(file, 0, SEEK_SET) == -1) {
		report("here-document: %s", std::strerror(errno));
		close(file);
		return -1;
	}
	return file;
}

// Applies every redirection on a command, LEFT TO RIGHT. The order is
// observable: `>a 2>&1 >b` sends stderr to a and stdout to b.
//
// MULTIOS (#353, ADR-0020). Under the lesh and zsh presets a second target for
// one fd in the same direction does not replace the first: `echo hi >a >b` puts
// hi in both, and `cat <a <b` reads a and then b. The fd becomes a pipe, and a
// WRITER process copies between it and the targets in the order they were
// written - see start_writers. Without the option the last target wins, as
// POSIX says, and none of this runs.
bool tree_walking_executor::apply_redirections(const tree& t, node_index command,
                                               tl::arena_array<saved_fd>* restore) {
	const node& self = t[command];
	// Most commands have no redirection at all, and pay for nothing below.
	uint32_t first = 0;
	while (first < self.children_count) {
		const node_kind kind = t[t.child_of(self, first)].kind;
		if (kind == node_kind::redirect || kind == node_kind::here_doc)
			break;
		++first;
	}
	if (first == self.children_count)
		return true;
	// Applied before the operands were expanded (run_redirected_declaration).
	if (_early != nullptr && _early->applied && _early->command == command && _early->tree == &t) [[unlikely]]
		return true;
	// A copy of fd 1, or a path to it, reached the capture pipe from a forked
	// body; in a layer it would reach the shell's own stdout (#331 phase 4).
	if (lazy_layer() && _state.captured_output() != nullptr &&
	    redirections_reach_stdout(t, command) && fork_out_of_layer(shell_state::unscoped::output))
		[[unlikely]]
		return false;
	redirect_walk walk{_pool, _state.opts().on(zsh_opt::opt::multios)};
	walk.process_subs = static_cast<uint32_t>(_process_subs.size());
	// zsh starts every process substitution of the redirections before it
	// applies the first of them, so `cmd >log 2> >(sed ...)`'s sed writes where
	// the shell does; bash takes them in turn, and there it writes to log.
	bool started_here = false;
	if (t.has_process_subs() && _started_operands.empty() &&
	    _state.current_emulation().shell != emulation::bash) [[unlikely]] {
		if (!expand_operand_process_subs(t, command)) {
			_started_operands.clear();
			return false;
		}
		started_here = !_started_operands.empty();
	}
	const auto started_done = [&] {
		if (started_here) [[unlikely]]
			_started_operands.clear();
	};
	// A pipeline stage's own pipes are targets of its own redirections.
	if (walk.multios && command == _stage_command && &t == _stage_tree) [[unlikely]] {
		if ((_stage_pipes & 1u) != 0)
			walk.set(STDIN_FILENO, redirect_walk::input);
		if ((_stage_pipes & 2u) != 0)
			walk.set(STDOUT_FILENO, redirect_walk::output);
	}
	for (uint32_t i = first; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		const node_kind kind = t[child].kind;
		bool ok = true;
		if (kind == node_kind::here_doc)
			ok = apply_here_doc(t, child, restore, walk);
		else if (kind == node_kind::redirect)
			ok = syntax::redirect_operator(t, t[child]).kind == token_kind::tless
			         ? apply_here_string(t, child, restore, walk)
			         : apply_redirection(t, child, restore, walk);
		if (!ok) {
			started_done();
			discard_multios(walk);
			return false;
		}
	}
	started_done();
	if (walk.list.empty()) [[likely]]
		return true;
	return start_writers(walk, restore);
}

// What a redirection does to its fd: sends output to a target, takes input
// from a source, or neither - `>&-` closes, and `<>` is both at once.
tree_walking_executor::target_kind tree_walking_executor::kind_of(token_kind op,
                                                                  std::string_view target) noexcept {
	switch (op) {
		case token_kind::great: case token_kind::dgreat: case token_kind::clobber:
		case token_kind::dgreat_clobber:
			return target_kind::output;
		case token_kind::great_and:
			return target == "-" ? target_kind::other : target_kind::output;
		case token_kind::less: case token_kind::tless:
			return target_kind::input;
		case token_kind::less_and:
			return target == "-" ? target_kind::other : target_kind::input;
		default:
			return target_kind::other;
	}
}

bool tree_walking_executor::save_once(int fd, tl::arena_array<saved_fd>* restore,
                                      redirect_walk& walk) {
	const uint8_t was = walk.flags(fd);
	if ((was & redirect_walk::saved) != 0)
		return true;
	walk.set(fd, was | redirect_walk::saved);
	return save_fd(fd, restore);
}

uint8_t tree_walking_executor::redirect_walk::flags(int fd) const noexcept {
	if (fd < 64) [[likely]] {
		const uint64_t bit = uint64_t{1} << fd;
		return static_cast<uint8_t>(((_saved & bit) != 0 ? saved : 0) |
		                            ((_outputs & bit) != 0 ? output : 0) |
		                            ((_inputs & bit) != 0 ? input : 0));
	}
	for (const high_fd& high : _high) {
		if (high.fd == fd)
			return high.flags;
	}
	return 0;
}

void tree_walking_executor::redirect_walk::set(int fd, uint8_t flags) noexcept {
	if (fd < 64) [[likely]] {
		const uint64_t bit = uint64_t{1} << fd;
		_saved = (flags & saved) != 0 ? _saved | bit : _saved & ~bit;
		_outputs = (flags & output) != 0 ? _outputs | bit : _outputs & ~bit;
		_inputs = (flags & input) != 0 ? _inputs | bit : _inputs & ~bit;
		return;
	}
	for (high_fd& high : _high) {
		if (high.fd == fd) {
			high.flags = flags;
			return;
		}
	}
	_high.push({fd, flags});
}

tree_walking_executor::multio* tree_walking_executor::find_multio(redirect_walk& walk,
                                                                  int fd) noexcept {
	for (multio& m : walk.list) {
		if (m.fd == fd)
			return &m;
	}
	return nullptr;
}

// Before a target is opened onto `fd`: whether it JOINS the fd's earlier ones,
// which under multios is a second target in the same direction. The first join
// turns the fd into a multio; a redirection that does not join drops the multio
// the fd had, since it replaces everything on it.
bool tree_walking_executor::before_target(redirect_walk& walk, int fd, target_kind kind,
                                          bool& joining) {
	joining = false;
	multio* const existing = walk.list.empty() ? nullptr : find_multio(walk, fd);
	if (walk.multios && kind != target_kind::other &&
	    (walk.flags(fd) & redirect_walk::flag_for(kind)) != 0) {
		joining = true;
		return existing != nullptr || begin_multio(walk, fd, kind == target_kind::input);
	}
	if (existing != nullptr)
		drop_multio(walk, *existing);
	return true;
}

// After a target is opened onto `fd`. A joining target is taken aside as one more
// member and the fd goes back to the pipe; any other is remembered as the fd's
// target in its direction.
bool tree_walking_executor::after_target(redirect_walk& walk, int fd, target_kind kind,
                                         bool joining) {
	if (!joining) {
		walk.set(fd, (walk.flags(fd) & redirect_walk::saved) | redirect_walk::flag_for(kind));
		return true;
	}
	const multio& m = *find_multio(walk, fd);
	// A target that IS the multio's own pipe - `>a >b >&1`, or a copy of it taken
	// on another fd - would never end: the writer would hold the pipe it waits to
	// see closed. zsh writes every earlier target a second time, and so does this.
	struct stat now{};
	struct stat own{};
	const bool itself = fstat(fd, &now) == 0 && fstat(m.command_end, &own) == 0 &&
	                    now.st_dev == own.st_dev && now.st_ino == own.st_ino;
	if (itself) {
		const size_t count = walk.members.size();
		for (size_t i = 0; i < count; ++i) {
			if (walk.members[i].fd == fd && !add_member(walk, fd, walk.members[i].copy))
				return false;
		}
	} else if (!add_member(walk, fd, fd)) {
		return false;
	}
	if (dup2(m.command_end, fd) == -1) {
		report("%d: %s", fd, std::strerror(errno));
		return false;
	}
	return true;
}

// A spare copy of `fd` at 10 or above, close-on-exec: the same place save_fd
// keeps its copies and for the same reasons - a later redirection may name any
// low fd, and nothing but the command's own fds may carry a pipe into an exec.
static int spare_copy(int fd) noexcept {
	return fcntl(fd, F_DUPFD_CLOEXEC, 10);
}

bool tree_walking_executor::add_member(redirect_walk& walk, int fd, int source) {
	const int copy = spare_copy(source);
	if (copy == -1) {
		report("%d: %s", fd, std::strerror(errno));
		return false;
	}
	walk.members.push({fd, copy});
	return true;
}

// The first join: a pipe for the fd, and what the fd held so far - its first
// target, or a stage's pipe - as the first member.
bool tree_walking_executor::begin_multio(redirect_walk& walk, int fd, bool input) {
	int ends[2];
	if (pipe(ends) == -1) {
		report("pipe: %s", std::strerror(errno));
		return false;
	}
	const int read_end = spare_copy(ends[0]);
	const int write_end = spare_copy(ends[1]);
	const int error = errno;
	close(ends[0]);
	close(ends[1]);
	if (read_end == -1 || write_end == -1) {
		if (read_end != -1)
			close(read_end);
		if (write_end != -1)
			close(write_end);
		report("pipe: %s", std::strerror(error));
		return false;
	}
	walk.list.push({fd, input, input ? read_end : write_end, input ? write_end : read_end});
	return add_member(walk, fd, fd);
}

// Closes this process's copies for one multio and forgets it. What sits on the
// fd itself is the caller's: a restore puts it back, or the next open replaces it.
void tree_walking_executor::drop_multio(redirect_walk& walk, multio& m) noexcept {
	for (multio_member& member : walk.members) {
		if (member.fd == m.fd && member.copy >= 0) {
			close(member.copy);
			member.copy = -1;
		}
	}
	close(m.command_end);
	close(m.writer_end);
	m.fd = -1;
}

void tree_walking_executor::discard_multios(redirect_walk& walk) noexcept {
	for (multio& m : walk.list) {
		if (m.fd >= 0)
			drop_multio(walk, m);
	}
}

// ONE WRITER PROCESS PER MULTIO, FORKED, and the reasons it is not the shell.
//
// The command may run in the shell itself - `echo`, a function, `{ ...; }` -
// and write more than a pipe holds before it returns, so whoever copies must run
// beside it. The shell has no thread to spare for that (ADR-0011), and a fiber
// is not one: a builtin's write(2) blocks the whole process. So it is a process,
// as in zsh. What the writer must never do is outlive the status: the shell
// reaps it after the command, once nothing but the writer holds the pipe -
// restore_fds for a command run here, fork_command_from_writers and
// finish_orphan_writers for one run in a child the shell forked.
bool tree_walking_executor::start_writers(redirect_walk& walk,
                                          tl::arena_array<saved_fd>* restore) {
	// The shell waits for the writers when the command is over, and a stopped
	// job would hold their pipe (#484).
	withdraw_stop();
	bool ok = true;
	for (multio& m : walk.list) {
		if (m.fd < 0)
			continue;
		if (restore == nullptr && _orphan_count == kMaxOrphanWriters) {
			report("%d: too many multios", m.fd);
			ok = false;
			break;
		}
		const pid_t pid = m.input ? fork_feeder() : fork_child();
		if (pid == -1) {
			report_no_process(errno);
			ok = false;
			break;
		}
		if (pid == 0)
			run_writer(walk, m, restore != nullptr && hands_over_terminal());
		if (restore != nullptr)
			restore->push({m.input ? saved_fd::feeder : saved_fd::writer, pid, false,
			               walk.process_subs});
		else
			_orphan_writers[_orphan_count++] = {pid, m.input};
	}
	if (restore == nullptr && walk.highest > _orphan_highest)
		_orphan_highest = walk.highest;
	discard_multios(walk);
	return ok;
}

namespace {

bool write_all(int fd, const char* data, size_t size) noexcept {
	while (size > 0) {
		const ssize_t n = write(fd, data, size);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		data += n;
		size -= static_cast<size_t>(n);
	}
	return true;
}

ssize_t read_some(int fd, char* buffer, size_t size) noexcept {
	ssize_t n = 0;
	do {
		n = read(fd, buffer, size);
	} while (n < 0 && errno == EINTR);
	return n;
}

// THE FEEDER, the writer of a multio's inputs (#524). What it reads is for the
// command alone, so it ends with the command: a line typed at the next prompt is
// not its to take, and nothing waits for a source nobody reads. It has two ways
// to know. The pipe says when its last reader is gone, and the feeder waits for
// that together with its source. And whoever ran the command says that the
// command is over (dismiss_feeder), which reaches it in a read(2) too: another
// reader of the same terminal or fifo may have taken what select(2) saw.
//
// SIGURG, because no one sends it to a job, and on anyone else it is lost.
constexpr int kCommandOver = SIGURG;
volatile sig_atomic_t feeder_dismissed = 0;
volatile sig_atomic_t feeder_on_terminal = 0;

// The feeder's own fds: the source it reads, the pipe it fills, and one more
// that has nothing to read until the command is over.
constexpr int kFeederSource = STDIN_FILENO;
constexpr int kFeederPipe = STDOUT_FILENO;
constexpr int kFeederNews = STDERR_FILENO;

// Waits until the source has something, with `source`, or only looks. True when
// the pipe has no reader left: its write end selects as readable then, on macOS
// and Linux alike, and never before. poll(2) does not know /dev/tty on macOS.
bool feeder_unread(bool source) noexcept {
	fd_set ready;
	FD_ZERO(&ready);
	FD_SET(kFeederPipe, &ready);
	if (source) {
		FD_SET(kFeederSource, &ready);
		FD_SET(kFeederNews, &ready);
	}
	struct timeval now{};
	return select(kFeederNews + 1, &ready, nullptr, nullptr, source ? nullptr : &now) > 0 &&
	       FD_ISSET(kFeederPipe, &ready);
}

// Between any two instructions of feed(). With a reader left, whatever feed()
// was about to wait in must return at once: the select finds something to read,
// the write a pipe that does not block. The terminal is the prompt's again, so
// as a source it ends here.
void on_command_over(int, siginfo_t* info, void*) noexcept {
	const int error = errno;
	// Darwin names no sender for a signal that was held (si_pid 0).
	if ((info->si_pid == 0 || info->si_pid == getppid()) && feeder_dismissed == 0) {
		const int null_fd = feeder_unread(false) ? -1 : open("/dev/null", O_RDONLY);
		if (null_fd == -1)
			_exit(0);
		feeder_dismissed = 1;
		dup2(null_fd, kFeederNews);
		if (feeder_on_terminal != 0)
			dup2(null_fd, kFeederSource);
		close(null_fd);
		(void)fcntl(kFeederPipe, F_SETFL, O_WRONLY | O_NONBLOCK);
	}
	errno = error;
}

// A reader the command left behind - `{ cat <&3 & } <a <b 3<&0` - still gets the
// rest, but from a child that nobody waits for. Not in the handler: Darwin kills
// a child that returns from a handler its parent entered.
void feed_on_unwaited() noexcept {
	if (fork() > 0)
		_exit(0);
	feeder_dismissed = 2;
	dup2(kFeederPipe, kFeederNews);
	(void)fcntl(kFeederPipe, F_SETFL, O_WRONLY);
}

// The feeder of a command the interactive shell runs itself, `{ cat; } <a
// </dev/tty`, starts in the shell's group, and the terminal goes to cat's: only
// a member of the group that has it may read. Whoever that is, the shell started
// it for this command. False for a group that has just ended: the shell is about
// to take the terminal back.
bool follow_terminal() noexcept {
	const pid_t reading = tcgetpgrp(kFeederSource);
	return reading == getpgrp() || setpgid(0, reading) == 0;
}

// One source to its end. `follows`: see follow_terminal.
void feed(int source, char* buffer, size_t size, bool follows) noexcept {
	feeder_on_terminal = 0;
	dup2(source, kFeederSource);
	close(source);
	feeder_on_terminal = isatty(kFeederSource);
	if (feeder_on_terminal != 0 && feeder_dismissed != 0)
		return;
	// A regular file never keeps anyone waiting, and a full pipe without a
	// reader fails the write.
	struct stat info{};
	const bool may_wait = fstat(kFeederSource, &info) != 0 || !S_ISREG(info.st_mode);
	follows = follows && feeder_on_terminal != 0;
	for (;;) {
		if (may_wait && feeder_unread(true))
			_exit(0);
		if (feeder_dismissed == 1) {
			feed_on_unwaited();
			continue;
		}
		if (follows && feeder_dismissed == 0 && !follow_terminal()) {
			struct timeval moment{0, 1000};
			(void)select(0, nullptr, nullptr, nullptr, &moment);
			continue;
		}
		if (const ssize_t n = read(kFeederSource, buffer, size); n > 0) {
			for (ssize_t done = 0; done < n;) {
				const ssize_t wrote =
					write(kFeederPipe, buffer + done, static_cast<size_t>(n - done));
				if (wrote > 0)
					done += wrote;
				else if (wrote < 0 && feeder_dismissed == 1 && (errno == EINTR || errno == EAGAIN))
					feed_on_unwaited();
				else if (wrote == 0 || errno != EINTR)
					_exit(0);
			}
		} else if (n == 0 || (errno != EINTR && errno != EAGAIN &&
		                      // The terminal went to another group meanwhile.
		                      !(follows && errno == EIO && tcgetpgrp(kFeederSource) > 0 &&
		                        tcgetpgrp(kFeederSource) != getpgrp()))) {
			return;
		}
	}
}

// The command is over and this process has let go of the pipe: the feeder ends,
// or leaves a child behind for a reader that is still there. Either way the
// reap that follows is short.
void dismiss_feeder(pid_t pid) noexcept {
	(void)kill(pid, kCommandOver);
}

} // namespace

// Handler first, then the fork, with the signal held until the feeder is ready
// for it: a command may be over before its feeder has run at all.
pid_t tree_walking_executor::fork_feeder() noexcept {
	sigset_t only{};
	sigset_t mask{};
	sigemptyset(&only);
	sigaddset(&only, kCommandOver);
	(void)sigprocmask(SIG_BLOCK, &only, &mask);
	struct sigaction over{};
	struct sigaction was{};
	over.sa_sigaction = on_command_over;
	over.sa_flags = SA_SIGINFO;
	sigfillset(&over.sa_mask);
	(void)sigaction(kCommandOver, &over, &was);
	const pid_t pid = fork_child();
	if (pid == 0)
		return 0;  // run_writer lets the signal in
	const int error = errno;
	(void)sigaction(kCommandOver, &was, nullptr);
	(void)sigprocmask(SIG_SETMASK, &mask, nullptr);
	errno = error;
	return pid;
}

// The writer, in its own process. It holds nothing but its own ends: every fd
// the command's redirections named may hold one of this command's pipes, its
// own included, and a writer holding its own pipe's write end never sees the
// end of it. A keyboard signal is the command's; the writer ends with its pipe.
[[noreturn]] void tree_walking_executor::run_writer(redirect_walk& walk, const multio& own,
                                                    bool follows) {
	// sigaction, not signal(): signal() would be one more libSystem import (#357).
	struct sigaction ignore{};
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	for (const int signo : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE}) {
		// A feeder in a job stops with it, by Ctrl-Z or as a background reader of
		// the terminal, and `fg` brings back both (#524). In the shell's own group
		// these are not the default: nothing would continue it there.
		struct sigaction was{};
		if (own.input && (signo == SIGTSTP || signo == SIGTTIN) &&
		    sigaction(signo, nullptr, &was) == 0 && was.sa_handler == SIG_DFL)
			continue;
		(void)sigaction(signo, &ignore, nullptr);
	}
	const auto mine = [&](int fd) {
		if (fd == own.writer_end)
			return true;
		for (const multio_member& member : walk.members) {
			if (member.fd == own.fd && member.copy == fd)
				return true;
		}
		return false;
	};
	for (int fd = 0; fd <= walk.highest; ++fd) {
		if (!mine(fd))
			close(fd);
	}
	// Nor the shell's end of a `>(...)`, whose reader waits to see every
	// writer gone while the shell waits for that reader (#466).
	for (const process_sub& sub : _process_subs) {
		if (sub.fd >= 0 && !mine(sub.fd))
			close(sub.fd);
	}
	for (const multio& m : walk.list) {
		if (m.fd < 0)
			continue;
		close(m.command_end);
		if (&m != &own)
			close(m.writer_end);
	}
	for (multio_member& member : walk.members) {
		if (member.fd != own.fd && member.copy >= 0)
			close(member.copy);
	}

	char buffer[8192];
	if (own.input) {
		// Every source in turn, each to its end. The copies are at 10 or above,
		// so the three fds feed() works on are free.
		dup2(own.writer_end, kFeederPipe);
		close(own.writer_end);
		dup2(kFeederPipe, kFeederNews);
		sigset_t only{};
		sigemptyset(&only);
		sigaddset(&only, kCommandOver);
		(void)sigprocmask(SIG_UNBLOCK, &only, nullptr);
		for (const multio_member& member : walk.members) {
			if (member.fd == own.fd && member.copy >= 0)
				feed(member.copy, buffer, sizeof buffer, follows);
		}
		_exit(0);
	}
	// Every block to every target. A target that fails is dropped and the rest
	// carry on, so the command never sees a write error it did not cause.
	ssize_t n = 0;
	while ((n = read_some(own.writer_end, buffer, sizeof buffer)) > 0) {
		for (multio_member& member : walk.members) {
			if (member.fd != own.fd || member.copy < 0)
				continue;
			if (!write_all(member.copy, buffer, static_cast<size_t>(n))) {
				close(member.copy);
				member.copy = -1;
			}
		}
	}
	_exit(0);
}

// A forked child whose redirections started writers, on its way out: drops its
// own holds on their pipes - which are all on fds the redirections named - and
// waits for them.
void tree_walking_executor::finish_orphan_writers() noexcept {
	if (_orphan_count == 0)
		return;
	for (int fd = 0; fd <= _orphan_highest; ++fd)
		close(fd);
	close_process_sub_fds(0);  // as in restore_fd_entries
	for (uint8_t i = 0; i < _orphan_count; ++i) {
		if (_orphan_writers[i].input)
			dismiss_feeder(_orphan_writers[i].pid);
		int status = 0;
		while (reap(_orphan_writers[i].pid, 0, &status) == -1 && errno == EINTR) {
		}
	}
	_orphan_count = 0;
}

// Between two tries to start a process. What has ended and is still to be reaped
// counts against the limit, so the shell's own go first. A Ctrl-C or a hang-up
// ends it, with `error` EINTR; a trap waits, as it does for any command.
[[gnu::cold]] bool tree_walking_executor::await_process(process_room& room, int& error) noexcept {
	refresh_jobs();
	if (!_disowned.empty())
		reap_disowned();
	const auto ended = [&] {
		return hung_up() || interrupted_at_the_keyboard() || interrupt_key_held();
	};
	const bool again = !ended() && room.wait();
	if (!ended())
		return again;
	error = EINTR;
	return false;
}

[[gnu::cold]] pid_t tree_walking_executor::fork_once_there_is_room(
	pid_t (*fork)() noexcept) noexcept {
	int error = errno;
	process_room room;
	while (error == EAGAIN && await_process(room, error)) {
		if (const pid_t pid = fork(); pid != -1)
			return pid;
		error = errno;
	}
	errno = error;
	return -1;
}

// The one message for it. An interrupt says enough by itself.
[[gnu::cold]] void tree_walking_executor::report_no_process(int error) {
	if (error != EINTR)
		report("fork: %s", std::strerror(error));
}

// A child about to exec, whose redirections started writers. The exec would
// leave nobody to wait for them, and the shell would report the command's status
// with its output still on the way: `/bin/echo hi >a >b; cat a` could print
// nothing. So the command is forked once more; this process waits for it and for
// the writers, and then leaves exactly as the command did, which is what the
// shell's wait sees.
void tree_walking_executor::fork_command_from_writers() {
	if (_orphan_count == 0) [[likely]]
		return;
	const pid_t command = fork_child();
	if (command <= 0) {
		// The command itself, or no second process to be had: then the writers
		// finish on their own, and only the wait for them is lost.
		_orphan_count = 0;
		return;
	}
	int status = 0;
	while (reap(command, 0, &status) == -1 && errno == EINTR) {
	}
	finish_orphan_writers();
	if (WIFSIGNALED(status)) {
		const int signo = WTERMSIG(status);
		// The command's death, again, without a second core file.
		const struct rlimit no_core{0, 0};
		(void)setrlimit(RLIMIT_CORE, &no_core);
		struct sigaction dfl{};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		(void)sigaction(signo, &dfl, nullptr);
		sigset_t only{};
		sigemptyset(&only);
		sigaddset(&only, signo);
		(void)sigprocmask(SIG_UNBLOCK, &only, nullptr);
		(void)raise(signo);
		_exit(128 + signo);
	}
	_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

tree_walking_executor::spawned tree_walking_executor::spawn_with_process_subs(
	tl::arena_array<char*>& argv, const spawn_context& ctx,
	const tl::arena_array<std::string_view>* assignments, const tree* t, node_index command,
	bool standard_path) {
	const size_t first = first_unhanded_process_sub();
	if (t != nullptr && t->has_process_subs() && !start_operand_process_subs(*t, command)) {
		_started_operands.clear();
		return {.pid = 0, .status = 1};
	}
	inherit_process_subs(first);
	const spawned child = spawn_command(argv, ctx, assignments, t, command, standard_path);
	// The command has its fds; the shell's copies go now, so a reader of
	// `>(...)` sees the end when the command closes its own.
	close_process_sub_fds(first);
	_started_operands.clear();
	return child;
}

bool tree_walking_executor::start_operand_process_subs(const tree& t, node_index command) {
	const size_t mark = _process_subs.size();
	if (!expand_operand_process_subs(t, command))
		return false;
	// zsh expands an external command's operand in the forked child, so it
	// never waits for that `>(...)`: `/bin/echo x > >(sleep 1; cat); echo y`
	// prints y first. Its `=(...)` file is the shell's to remove, which zsh's
	// child, replaced by the command, never does.
	for (size_t i = mark; i < _process_subs.size(); ++i)
		_process_subs[i].waited = false;
	return true;
}

bool tree_walking_executor::expand_operand_process_subs(const tree& t, node_index command) {
	const node& self = t[command];
	_started_operands.clear();
	if (!has_redirections(t, command))
		return true;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& r = t[t.child_of(self, i)];
		if (r.kind != node_kind::redirect || r.children_count != 1 ||
		    (t.token_at(r.last_token).flags & syntax::flag_process_sub) == 0)
			continue;
		expander ex = make_expander();
		tl::arena_array<std::string_view> fields{_pool, 2};
		(void)ex.expand_word(t, t.child_of(r, 0), fields);
		if (expansion_failed(ex))
			return false;
		started_operand started{&r, {}};
		if (!fields.empty())
			started.text.append(fields[0]);
		_started_operands.push_back(std::move(started));
	}
	return true;
}

bool tree_walking_executor::has_redirections(const tree& t, node_index command) noexcept {
	const node& self = t[command];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_kind kind = t[t.child_of(self, i)].kind;
		if (kind == node_kind::redirect || kind == node_kind::here_doc)
			return true;
	}
	return false;
}

static bool has_assignment_child(const tree& t, node_index command) noexcept {
	const node& self = t[command];
	for (uint32_t i = 0; i < self.children_count; ++i)
		if (t[t.child_of(self, i)].kind == node_kind::assignment)
			return true;
	return false;
}

// Whether a redirection gives the command an input that is no terminal: not
// `<&0` or `</dev/tty`, which may be one, and count beside a file too: under
// multios both are read (#524).
bool tree_walking_executor::redirects_input(const tree& t, node_index command) noexcept {
	const node& self = t[command];
	bool redirects = false;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& r = t[t.child_of(self, i)];
		if (r.kind == node_kind::here_doc)
			redirects = true;
		if (r.kind != node_kind::redirect)
			continue;
		const std::string_view op = t.text_of_token(syntax::redirect_operator(t, r));
		if (!op.starts_with('<'))
			continue;
		if (op == "<&" || t.text_of(r).find("/dev/") != std::string_view::npos)
			return false;
		redirects = true;
	}
	return redirects;
}

// zsh's null command: in the zsh and lesh presets, without shnullcmd, a
// command of nothing but redirections - no word, no assignment - runs
// $NULLCMD (`cat`) on them, or $READNULLCMD (`more`) when its one
// redirection is a `<`.
namespace {
constexpr auto kCshNullCmd = static_cast<size_t>(zsh_opt::row("cshnullcmd"));
}

[[gnu::noinline]] bool tree_walking_executor::wants_null_command(const tree& t,
                                                                node_index n) const noexcept {
	const emulation shell = _state.current_emulation().shell;
	if ((shell != emulation::zsh && shell != emulation::lesh) ||
	    (_state.opts().on(zsh_opt::opt::shnullcmd) && !_state.recorded_option_flipped(kCshNullCmd)))
		return false;
	const node& self = t[n];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_kind kind = t[t.child_of(self, i)].kind;
		if (kind != node_kind::redirect && kind != node_kind::here_doc)
			return false;
	}
	return true;
}

// Puts the null command's name in argv, or reports zsh's error when there is
// none to run.
bool tree_walking_executor::push_null_command(const tree& t, node_index n,
                                              tl::arena_array<char*>& argv,
                                              tl::arena_blocks& blocks) {
	const node& self = t[n];
	std::string_view name;
	const bool has = _state.lookup("NULLCMD", name) && !name.empty() &&
	                 !_state.recorded_option_flipped(kCshNullCmd);
	if (!has) {
		report_zsh({}, "redirection with no command");
		return false;
	}
	if (self.children_count == 1) {
		const node& r = t[t.child_of(self, 0)];
		std::string_view reader;
		if (r.kind == node_kind::redirect &&
		    syntax::redirect_operator(t, r).kind == token_kind::less &&
		    _state.lookup("READNULLCMD", reader) && !reader.empty())
			name = reader;
	}
	char* const word = blocks.take(name.size() + 1, 1);
	std::memcpy(word, name.data(), name.size());
	word[name.size()] = '\0';
	argv.push(word);
	argv.push(nullptr);
	return true;
}

// A command that is nothing but redirections - `>file`, `<&3`, `<<END`.
//
// POSIX 2.9.1: with no command name the redirections are still performed, and
// they are performed in a SUBSHELL environment. That is why this forks rather
// than applying and restoring in place: the redirection OPERANDS are expanded
// too, and `< ${x=no/such/file}` must not leave x set in the shell afterwards.
// dash performs them in the current environment and is the only assertion it
// fails in redir-p.tst ('redirection without command name runs in subshell'), so
// the divergence from dash here is deliberate and POSIX is followed instead.
//
// Doing nothing at all - which is what lesh did - meant `>file` never created the
// file, `<missing` never failed, and `1>&- 2>&1` never closed anything.
//
// POSIX 2.9.1 also makes this command's exit status the LAST command
// substitution it performed (#39, for the assignment prefix; #50, for the same
// case on a pipeline stage) - and a substitution in the redirection OPERAND runs
// inside the fork above, so `_substitutions` and `_state.last_status()` are
// updated in a process whose memory never rejoins the caller's. The child reports
// what it saw over `result_pipe`, and the caller folds it into ITS OWN
// `_substitutions`/`_state` exactly as if the substitution had run here - which
// is what lets the existing `_substitutions != substitutions_before` check in
// run_simple_command see it, and what lets a LATER assignment's substitution
// still win over it, the way #50 already lets a later one win inside a stage.
int tree_walking_executor::run_redirections_only(const tree& t, node_index n) {
	// Its helper is a child of the shell (#331 phase 4).
	if (lazy_layer() && fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]]
		return 0;
	int result_pipe[2];
	if (pipe(result_pipe) == -1) {
		report("pipe: %s", std::strerror(errno));
		return redirection_error_status();
	}
	// Moved to 10 or above, same as save_fd and for the same reason: pipe(2)
	// hands back the LOWEST free descriptors, and the command's OWN redirections
	// - applied below, in the child - can name any fd explicitly. `4>&2
	// >/dev/null$(exit 7)` landed the write end on fd 4 here and `>&2` duped
	// stdout onto it, so the result never reached this function and `>&2`
	// silently wrote binary noise to stderr instead.
	for (int* end : {&result_pipe[0], &result_pipe[1]}) {
		const int moved = fcntl(*end, F_DUPFD_CLOEXEC, 10);
		if (moved != -1) {
			close(*end);
			*end = moved;
		}
	}
	const uint64_t substitutions_before = _substitutions;
	std::fflush(nullptr);
	const pid_t pid = fork_child();
	if (pid == -1) {
		report_no_process(errno);
		close(result_pipe[0]);
		close(result_pipe[1]);
		return redirection_error_status();
	}
	if (pid == 0) {
		close(result_pipe[0]);
		place_in_group(0, 0);
		const bool ok = apply_redirections(t, n, nullptr);
		if (ok) {
			// A struct this small is far under PIPE_BUF, so POSIX makes the write
			// atomic and it cannot short-write; a failed write only means the parent
			// falls back to "no substitution", the same default it starts from.
			const redirection_substitution result{
				_substitutions != substitutions_before, _state.last_status()};
			(void)write(result_pipe[1], &result, sizeof(result));
		}
		close(result_pipe[1]);
		std::fflush(nullptr);
		finish_orphan_writers();
		// _exit, not exit: no EXIT trap and no buffers, because this subshell is
		// implicit and never ran a command of its own.
		_exit(ok ? 0 : redirection_error_status());
	}
	close(result_pipe[1]);
	place_in_group(pid, pid);
	redirection_substitution result{false, 0};
	const ssize_t got = read(result_pipe[0], &result, sizeof(result));
	close(result_pipe[0]);
	int wait_status = 0;
	// NO WUNTRACED, deliberately (#161). This helper child is not a job: it opens
	// the redirections, writes one struct back and `_exit`s without ever running a
	// command or reaching an exec, so nothing the user typed is in it to stop and
	// there is no job they could have named.
	(void)reap(pid, 0, &wait_status);
	const int status = status_from_wait(wait_status);
	if (status != 0)
		return status;
	if (got == static_cast<ssize_t>(sizeof(result)) && result.happened) {
		_state.set_last_status(result.status);
		++_substitutions;
	}
	return 0;
}

// A builtin runs in this process and writes through stdio, so a fd that a
// redirection closed is not noticed until the flush - and dash turns that into
// `echo: I/O error` and status 1, which is redir-p.tst's 'effect of output
// closing'.
//
// Reporting is only half of it. On a failed flush stdio KEEPS the bytes it could
// not write, so the next flush - by then after restore_fds has put the shell's
// own fd 1 back - printed them on the terminal: `echo a >&-` printed `a` and
// reported success. Draining into /dev/null is the portable way to throw the
// buffer away, since fpurge is BSD-only. fd 1 is put back afterwards so that
// `{ echo x; echo y; } >&-` fails twice, the way dash does, rather than quietly
// succeeding once fd 1 has become /dev/null.
int tree_walking_executor::drop_unwritable_output(const char* name, const tree& t,
                                                  node_index n) {
	if (std::ferror(stdout) == 0)
		return 0;
	const int error = errno == 0 ? EBADF : errno;
	// zsh keeps the builtin's status and says nothing when the command closed
	// its own output with `>&-`; output an earlier `exec >&-` closed is a
	// `write error`.
	const emulation shell = _state.current_emulation().shell;
	if (shell != emulation::sh && shell != emulation::bash) {
		bool closed_here = false;
		const node& self = t[n];
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const node& r = t[t.child_of(self, i)];
			if (r.kind != node_kind::redirect ||
			    syntax::redirect_operator(t, r).kind != token_kind::great_and)
				continue;
			const int fd = r.aux == 0xFFFFFFFFu ? STDOUT_FILENO : static_cast<int>(r.aux);
			if (fd == STDOUT_FILENO)
				closed_here = t.text_of_token(t.token_at(r.last_token)) == "-";
		}
		if (!closed_here)
			report_zsh_reason({}, "write error", error);
	} else if (hung_up_by() != SIGPIPE) {  // which bash dies of instead (#536)
		report("%s: I/O error", name);
	}
	std::clearerr(stdout);
	tl::arena_array<saved_fd> displaced{_pool, 1};
	if (!save_fd(STDOUT_FILENO, &displaced))
		return error;
	const int null_fd = open("/dev/null", O_WRONLY);
	if (null_fd != -1) {
		// open(2) hands back the lowest free descriptor, which IS fd 1 when the
		// redirection closed it - closing the copy would then close the drain and
		// the buffered bytes would survive to reach the restored fd anyway.
		if (null_fd != STDOUT_FILENO) {
			dup2(null_fd, STDOUT_FILENO);
			close(null_fd);
		}
		std::fflush(stdout);
		std::clearerr(stdout);
	}
	restore_fds(displaced);
	return error;
}

void tree_walking_executor::restore_fds(tl::arena_array<saved_fd>& saved) {
	// AN `exec` INSIDE THIS COMMAND, IN A LAYER (#331): `( { exec 9>&1; } 9<&- )`.
	// The exec recorded fd 9 as the command had it - closed - for the layer's
	// boundary; the restore below puts back what fd 9 was before the command,
	// and the exec's change is gone with it, as it is in a forked child. The
	// record would close fd 9 again at the boundary, so it goes now.
	if (_layer_fds.size() > 0) [[unlikely]]
		drop_layer_fds_under(saved);
	restore_fd_entries({saved.data(), saved.size()});
	// Emptied because this is now the only thing that CLOSES fds: a second call on
	// the same array would close descriptors that have since been handed out to
	// something else.
	saved.truncate(0);
}

void tree_walking_executor::drop_layer_fds_under(const tl::arena_array<saved_fd>& saved) noexcept {
	for (const saved_fd& entry : saved) {
		if (entry.original < 0 || entry.layer_mark == saved_fd::kNoLayer)
			continue;
		size_t kept = std::min<size_t>(entry.layer_mark, _layer_fds.size());
		for (size_t i = kept; i < _layer_fds.size(); ++i) {
			const saved_fd& held = _layer_fds[i];
			if (held.original != entry.original) {
				_layer_fds[kept++] = held;
				continue;
			}
			if (held.saved >= 0)
				close_copy(held.saved);
		}
		_layer_fds.resize(kept);
	}
}

void tree_walking_executor::restore_fd_entries(std::span<const saved_fd> saved) {
	bool writers = false;
	// In reverse, so nested saves of the same fd unwind correctly.
	for (size_t i = saved.size(); i > 0; --i) {
		const saved_fd& entry = saved[i - 1];
		if (entry.original == saved_fd::writer || entry.original == saved_fd::feeder) {
			writers = true;
			continue;
		}
		if (entry.original == saved_fd::sink) [[unlikely]] {
			_state.set_captured_output(_suspended_sinks.back().sink);
			_suspended_sinks.pop_back();
			continue;
		}
		// A standard stream moves back: the builtin context reads it anew (#433).
		if (entry.original <= STDERR_FILENO)
			_state.note_context_change();
		if (entry.saved == saved_fd::closed) {
			// Putting back "not open" means closing. Without this the fd a
			// redirection opened survived the construct that opened it (#34).
			close(entry.original);
			continue;
		}
		dup2(entry.saved, entry.original);
		if (entry.cloexec) [[unlikely]]
			(void)fcntl(entry.original, F_SETFD, FD_CLOEXEC);
		close_copy(entry.saved);
	}
	// A multio's writer (#353) ends when the last holder of its pipe lets go, and
	// the restores above were the shell's holds - so it is reaped only now, and
	// the command's output is in every target before its status is reported.
	if (writers) [[unlikely]] {
		for (const saved_fd& entry : saved) {
			if (entry.original != saved_fd::writer && entry.original != saved_fd::feeder)
				continue;
			// `echo x >f >g 2> >(cat)` (#466): cat started with the multio's
			// pipe on its fd 1, so the writer ends after cat, and cat after
			// this process lets go of the pipe it reads.
			close_process_sub_fds(entry.layer_mark);
			if (entry.original == saved_fd::feeder)
				dismiss_feeder(entry.saved);
			int status = 0;
			while (reap(entry.saved, 0, &status) == -1 && errno == EINTR) {
			}
		}
	}
}

// --- the layer's executor half (#331 phase 2) --------------------------------

int tree_walking_executor::run_in_layer(std::string_view source) {
	layer_entry entry;
	if (!enter_layer(entry))
		return kLayerRefused;
	const int status = run_source(source);
	return leave_layer(entry, status);
}

bool tree_walking_executor::enter_layer(layer_entry& entry) {
	if (!_state.enter_layer())
		return false;
	entry.fds = _layer_fds.size();
	// The body has no jobs yet: `wait` waits for its own, `jobs` lists these.
	entry.outer_jobs = _outer_jobs;
	if ((entry.jobs = _jobs.release()) != nullptr) [[unlikely]]
		_outer_jobs = entry.jobs;
	entry.variable_fds = _variable_fds;
	entry.input_ended = _input_ended;
	entry.expansion_error = _expansion_error;
	entry.saw_extended_assignment = _saw_extended_assignment;
	entry.errexit_depth = _errexit_depth;
	// A forked child clears it for its own EXIT trap; so does the layer, and
	// puts the parent's back at the boundary.
	entry.exit_trap_ran = std::exchange(_exit_trap_ran, false);
	entry.suspended = _suspended_sinks.size();
	entry.statuses = _state.save_statuses();
	_layer_stack.push_back(&entry);
	return true;
}

int tree_walking_executor::leave_layer(const layer_entry& entry, int status) {
	// THE BOUNDARY A CHILD'S `_exit` WAS. Every unwind that reached it ends
	// here: the child would have exited with it and the parent only seen the
	// status. A line abandoned by an interrupt is not the layer's to stop.
	_last_command_spawned = false;
	const auto contain = [this] {
		_exit_requested = false;
		_exit_called = false;
		_skips_exit_trap = false;
		_aborting = false;
		_exit_from_math = -1;
		_no_match = false;
		if (_flow != control_flow::interrupted) {
			_flow = control_flow::normal;
			_flow_level = 0;
		}
	};
	// zsh's abort skips the trap, as run_exit_trap says of a forked child.
	const bool aborted = (_aborting && _state.like_zsh()) || _skips_exit_trap;
	const bool called_exit = _exit_called;  // run_exit_trap asks
	contain();
	_exit_called = called_exit;
	// The EXIT trap the BODY set: the table was reset at entry, so a handler
	// on EXIT now is the layer's own. A body a lazy fork abandoned has its
	// trap run by the child.
	int from_trap = 0;
	if (!_layer_forked && !aborted && run_exit_trap(from_trap))
		status = from_trap;
	contain();
	// THE LAZY FORK'S CHILD ENDS HERE (#331 phase 4): this boundary is the
	// `_exit` it stands for, with the status the layer would have had - its
	// EXIT trap run just above, even when the fork happened inside it.
	if (&entry == _layer_child) [[unlikely]] {
		std::fflush(nullptr);
		finish_orphan_writers();
		// Tell the parent this is the end, so it does not wait on the pipe
		// for jobs the body left running (fork_out_of_layer).
		if (_layer_lifeline >= 0) {
			const char leaving = 'x';
			(void)::write(_layer_lifeline, &leaving, 1);
		}
		_exit(status & 0xFF);
	}
	// Its parent takes the child's status, whatever the abandoned body said.
	if (_layer_forked) [[unlikely]] {
		_layer_forked = false;
		status = _layer_fork_status;
	}
	LESH_ASSERT(!_layer_stack.empty() && _layer_stack.back() == &entry);
	_layer_stack.pop_back();
	_exit_trap_ran = entry.exit_trap_ran;
	_input_ended = entry.input_ended;
	_expansion_error = entry.expansion_error;
	_saw_extended_assignment = entry.saw_extended_assignment;
	_errexit_depth = entry.errexit_depth;
	// `exec`'s descriptors, newest first.
	if (_layer_fds.size() > entry.fds) {
		restore_fd_entries({_layer_fds.data() + entry.fds, _layer_fds.size() - entry.fds});
		_layer_fds.resize(entry.fds);
	}
	_variable_fds = entry.variable_fds;
	// A job started inside is the layer's, as it would be a child's: the
	// parent's `wait` does not see it, and it is reaped as a disowned one is.
	if (_jobs != nullptr) [[unlikely]] {
		for (const tl::unique<job>& one : _jobs->all())
			for (const job_process& p : one->processes)
				if (p.now != job_phase::ended)
					_disowned.push_back(p.pid);
	}
	_jobs.reset(entry.jobs);
	_outer_jobs = entry.outer_jobs;
	_state.restore_statuses(entry.statuses);
	if (_state.leave_layer() == shell_state::layer_exit::cwd_lost) [[unlikely]] {
		// ksh93u+m's rule (NEWS L3747): a shell that cannot get back to its
		// directory must not go on running commands somewhere else.
		report("cannot return to the working directory: %s", std::strerror(errno));
		std::fflush(nullptr);
		_exit(1);
	}
	// A subshell is a command in its own right (see run_subshell), and its
	// status is what a child's exit status could carry.
	_status_tested = false;
	_state.set_last_status(status & 0xFF);
	return status & 0xFF;
}

// THE LAZY FORK (#331 phase 4; ksh93's sh_subfork, the idea and not the code).
// The body met something the layer cannot undo or carry - an external command,
// a pipeline, a job, `ulimit`, a trap on a real signal, a builtin that writes
// fd 1 itself, a directory it cannot hold - and the
// shell forks right here, from whatever depth of calls, loops and `eval`s the
// body is at.
//
// THE CHILD goes on from this point as the subshell the layer stood for: every
// layer's records are dropped without being put back (the state it holds IS
// the subshell's), the kernel's signals are made what the trap table says, and
// what the layer's string was collecting now goes down a pipe on fd 1 - the
// live sink, and every sink a redirection stood aside, whose saved copy of fd 1
// becomes the pipe. It runs to the layer's boundary and `_exit`s there
// (leave_layer). Fork from the execution fiber is what every fork site already
// does: the child carries the calling stack and never returns to the
// scheduler, which enter_subshell's noop cooperation already makes so.
//
// THE PARENT reads the child's output to the end, into the same string the
// body was writing - so what the body printed before the fork comes first -
// reaps it, and then abandons the body: `_exit_requested` carries it out of
// every list, loop, function and `eval` up to the boundary, and
// `_layer_forked` stops what would otherwise run on the way (an always block,
// a function's EXIT trap, ZERR, the layer's own EXIT trap). The boundary then
// leaves the layer as always, putting every piece of state back, and reports
// the child's status.
bool tree_walking_executor::fork_out_of_layer(shell_state::unscoped why) {
	(void)why;
	// The word that left is still being given up.
	if (_layer_forked)
		return true;
	if (!lazy_layer())
		return false;
	layer_entry& entry = *_layer_stack.back();
	// `ends` carries the output; `life` only says when the child is gone. Its
	// write end is the child's alone: close-on-exec, and closed in every
	// subshell the child forks (hold_parent_fd), so a background job the body
	// started keeps `ends` open, as it kept a forked `$( )`'s pipe, but not
	// `life`. Without it the parent would wait for that job before going on.
	int ends[2] = {-1, -1};
	int life[2] = {-1, -1};
	const auto close_all = [&] {
		for (int* fd : {&ends[0], &ends[1], &life[0], &life[1]})
			if (*fd >= 0) {
				::close(*fd);
				*fd = -1;
			}
	};
	if (entry.sink != nullptr && (::pipe(ends) == -1 || ::pipe(life) == -1)) {
		report("pipe: %s", std::strerror(errno));
		close_all();
		_layer_fork_status = 1;
		_layer_forked = _exit_requested = true;
		return true;
	}
	// None of them is anything a command run later should inherit, and all sit
	// at 10 or above, where a script's own `2>&6` cannot name them: the read
	// end can outlive the fork in the parent, the lifeline lives in the child.
	for (int* fd : {&ends[0], &ends[1], &life[0], &life[1]}) {
		if (*fd < 0)
			continue;
		const int high = ::fcntl(*fd, F_DUPFD_CLOEXEC, 10);
		if (high >= 0) {
			::close(*fd);
			*fd = high;
		} else {
			(void)::fcntl(*fd, F_SETFD, FD_CLOEXEC);
		}
	}
	flush_command_streams();
	std::fflush(nullptr);
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		close_all();
		_layer_fork_status = 1;
		_layer_forked = _exit_requested = true;
		return true;
	}
	if (pid == 0) {
		if (ends[0] >= 0) {
			::close(ends[0]);
			::close(life[0]);
		}
		become_layer_child(entry, ends[1]);
		if (life[1] >= 0)
			_state.hold_parent_fd(life[1]);
		_layer_lifeline = life[1];
		return false;
	}
	++_forked_out_of_layer;
	join_capture(pid);
	pass_missed_interrupt(&pid, 1);
	int wait_status = 0;
	if (ends[0] < 0) {
		(void)reap(pid, 0, &wait_status);
	} else {
		::close(ends[1]);
		::close(life[1]);
		// Read until the output ends, or until the child is gone and only its
		// jobs hold the pipe. `life` closes at the child's exit - or at its
		// exec, when its last command replaced it, and then the output's end
		// or the reap says when.
		bool reaped = false;
		char buffer[4096];
		pollfd watched[2] = {{ends[0], POLLIN, 0}, {life[0], POLLIN, 0}};
		for (;;) {
			if (g_stage_news != 0) [[unlikely]]
				look_while_waiting();
			{
				interruptible_wait wait{ends[0]};
				if (hung_up())
					break;
				if (g_stage_news != 0) [[unlikely]]
					continue;
				const int ready = ::poll(watched, watched[1].fd >= 0 ? 2 : 1, -1);
				if (ready < 0 && errno != EINTR)
					break;
				if (ready <= 0 || wait.cut())
					continue;
			}
			// What the child wrote before it said it was leaving comes first.
			if (watched[0].revents != 0) {
				const ssize_t got = ::read(ends[0], buffer, sizeof(buffer));
				if (got < 0 && errno == EINTR)
					continue;
				if (got <= 0 || !capture_takes(*entry.sink, buffer, static_cast<size_t>(got)))
					break;
				continue;
			}
			if (watched[1].fd >= 0 && watched[1].revents != 0) {
				char said = 0;
				const ssize_t got = ::read(life[0], &said, 1);
				if (got < 0 && errno == EINTR)
					continue;
				::close(life[0]);
				life[0] = -1;
				watched[1].fd = -1;
				// The child reached its boundary and is about to `_exit`: what
				// still comes down the pipe is its jobs', read when the `$( )`
				// ends. A lifeline closed with nothing said is an exec, or a
				// death: the output's end says when.
				if (got == 1) {
					(void)reap(pid, 0, &wait_status);
					reaped = true;
					break;
				}
			}
		}
		if (life[0] >= 0)
			::close(life[0]);
		if (reaped)
			_pending_captures.push_back({ends[0], entry.sink});
		else
			::close(ends[0]);
		end_writers(_state.signals(), &pid, reaped ? 0 : 1);
		if (!reaped)
			(void)reap(pid, 0, &wait_status);
	}
	await_reaped_sigchld();
	_layer_fork_status = status_from_wait(wait_status);
	// A keyboard SIGINT reaches the whole group, the child in it too, whose
	// INT the trap reset made the default: one the shell has while the child
	// lived through it was sent to the shell itself - `kill -INT $$` from the
	// body, as yash's macOS `kill() ( ... )` wrapper does it. The parent of a
	// forked subshell ran its trap after the wait, and so does the layer.
	if (_state.signals().pending(SIGINT) &&
	    !(WIFSIGNALED(wait_status) && WTERMSIG(wait_status) == SIGINT))
		_sigint_sent_to_shell = true;
	_layer_forked = _exit_requested = true;
	_state.set_last_status(_layer_fork_status);
	return true;
}

void tree_walking_executor::become_layer_child(layer_entry& entry, int write_end) noexcept {
	_state.become_layer_child();
	// In the shell's own process group, as a forked `$( )` is (#237).
	_state.set_forms_process_groups(false);
	drop_unhanded_process_subs();
	if (write_end >= 0) {
		tl::string* const sink = entry.sink;
		if (_state.captured_output() == sink) {
			(void)::dup2(write_end, STDOUT_FILENO);
			_state.set_captured_output(nullptr);
		}
		// A redirection the body is inside stood the sink aside; its restore
		// puts its copy back on fd 1 and the sink after it. The copy becomes
		// the pipe, and the sink "fd 1".
		for (size_t i = entry.suspended; i < _suspended_sinks.size(); ++i) {
			suspended_sink& aside = _suspended_sinks[i];
			if (aside.sink != sink)
				continue;
			if (aside.copy >= 0) {
				(void)::dup2(write_end, aside.copy);
				(void)::fcntl(aside.copy, F_SETFD, FD_CLOEXEC);
			}
			aside.sink = nullptr;
		}
		if (write_end != STDOUT_FILENO)
			::close(write_end);
	}
	forget_layers_in_child();
	_layer_child = &entry;
}

void tree_walking_executor::drain_pending_captures(const tl::string* sink) noexcept {
	size_t kept = 0;
	for (const pending_capture& pending : _pending_captures) {
		if (pending.sink != sink) {
			_pending_captures[kept++] = pending;
			continue;
		}
		char buffer[4096];
		for (;;) {
			const ssize_t got = read_capture(pending.fd, buffer, sizeof(buffer));
			if (got < 0 && errno == EINTR && !hung_up())
				continue;
			if (got <= 0 || !capture_takes(*pending.sink, buffer, static_cast<size_t>(got)))
				break;
		}
		::close(pending.fd);
	}
	_pending_captures.resize(kept);
}

void tree_walking_executor::forget_layers_in_child() noexcept {
	_state.forget_layers();
	// The parent's reads of earlier children's pipes.
	for (const pending_capture& pending : _pending_captures)
		::close(pending.fd);
	_pending_captures.clear();
	_layer_lifeline = -1;
	_sigint_sent_to_shell = false;
	// `exec`'s saved descriptors are put back by nobody now.
	for (const saved_fd& held : _layer_fds)
		if (held.original >= 0 && held.saved >= 0)
			close_copy(held.saved);
	_layer_fds.clear();
	_layer_stack.clear();
	_capture_layers = 0;
	_layer_forked = false;
}

bool tree_walking_executor::save_fd_for_layer(int fd) {
	const int flags = fcntl(fd, F_GETFD);
	if (flags == -1 && errno == EBADF) {
		_layer_fds.push_back({fd, saved_fd::closed});
		return true;
	}
	const int copy = flags == -1 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 10);
	if (copy == -1) {
		report("%d: %s", fd, std::strerror(errno));
		return false;
	}
	note_copy(copy);
	_layer_fds.push_back({fd, copy, (flags & FD_CLOEXEC) != 0});
	return true;
}

int tree_walking_executor::run(const tree& t) {
	// The caller parsed `t`, so it may view alias bodies: no sweep while it runs
	// (#359, shell_state::alias_hold).
	int status = 0;
	{
		const shell_state::alias_hold hold{_state};
		status = run_parsed(t);
	}
	// The caller owns the tree and may drop it the moment this returns (#234).
	_state.forget_origin(t);
	// The EXIT trap runs on the way out, whether that is the end of input or an
	// explicit `exit` - which is why it cannot live at the `exit` builtin. An
	// `exit` INSIDE the body replaces the status the shell was leaving with.
	//
	// An interactive session defers it: for that caller "the way out" is the end
	// of the SESSION and not the end of this line (#134, see defer_exit_trap).
	if (_defer_exit_trap)
		return status;
	int from_trap = 0;
	if (run_exit_trap(from_trap))
		status = from_trap;
	run_zshexit(status);
	return status;
}

int tree_walking_executor::finish(int status) {
	_defer_exit_trap = false;
	// `trap 'cmd' HUP` and a closed terminal: the read's end came before the
	// next command boundary.
	if (_state.signals().any_pending()) [[unlikely]]
		run_pending_traps();
	int from_trap = 0;
	if (run_exit_trap(from_trap))
		status = from_trap;
	run_zshexit(status);
	return status;
}

// zsh's callhookfunc (#368). The function first, then the Array's functions
// in order - a copy of it, as zsh's arrdup, since one of them may rewrite it.
// A name that is not a function is passed over in silence, a duplicate runs
// twice, and a function's status changes nothing: each one sees the `$?` the
// hook began with, and so does what runs after the hook.
// A scalar under the Array's name is not an Array, and zsh reads none.
bool tree_walking_executor::substitute_prompt(std::string_view text, lesh::tl::string& out) {
	// A here-document body's rules, which are zsh's for a prompt (parsestr):
	// `$`, a backquote and a backslash are special, quotes are bytes. No
	// splitting and no globbing. The `$( )` it runs must not move `$?`, or
	// `%?` after it would report the substitution rather than the command.
	const int status = _state.last_status();
	expander ex = make_expander(false);
	const std::string_view result = ex.expand_value(text, value_context::here_document_body);
	const bool ok = !ex.fatal_error();
	if (ok)
		out.assign(result);
	_state.set_last_status(status);
	return ok;
}

bool tree_walking_executor::expand_subscript(std::string_view text, lesh::tl::string& out) {
	expander ex = make_expander(false);
	const std::string_view result = ex.expand_value(text, value_context::redirection_operand);
	if (ex.fatal_error())
		return false;
	out.assign(result);
	return true;
}

bool tree_walking_executor::find_subscript(std::string_view name, std::string_view text,
                                           int64_t& first, int64_t& last, bool& range) {
	expander ex = make_expander(false);
	return ex.flagged_write_subscript(name, text, first, last, range) == expansion_status::ok;
}

bool tree_walking_executor::read_searched(std::string_view name, std::string_view subscript,
                                          tl::string& found) {
	expander ex = make_expander(false);
	return ex.selected_text(name, subscript, found) == expansion_status::ok;
}

// Parsed as the assignment it stands for; `(a); (b)` is a syntax error, as in bash.
shell_state::list_text tree_walking_executor::assign_list_text(std::string_view name,
                                                               std::string_view text, bool append) {
	using list_text = shell_state::list_text;
	tl::string source{name};
	source.append(append ? "+=" : "=");
	source.append(text);
	tl::buffer_pool nested{BUFFER_POOL_SIZE};
	const source_forgetter forget{_state, source.view()};
	const origin_guard origin{_state};
	const tree parsed = syntax::parse(nested, source, nullptr);
	node_index at = parsed.root();
	while (!parsed.has_errors() && parsed[at].kind != node_kind::simple_command &&
	       parsed[at].children_count == 1)
		at = parsed.child_of(parsed[at], 0);
	if (parsed.has_errors() || parsed[at].kind != node_kind::simple_command ||
	    parsed[at].children_count != 1 ||
	    parsed[parsed.child_of(parsed[at], 0)].kind != node_kind::extended_assignment) {
		report("syntax error in the list %.*s", static_cast<int>(text.size()), text.data());
		return list_text::failed;
	}
	tl::arena_blocks blocks{_pool};
	tl::arena_array<std::string_view> traced{_pool, 1};
	const bool ok = apply_extended_assignment(parsed, parsed.child_of(parsed[at], 0), blocks, traced);
	return ok && !_expansion_error ? list_text::assigned : list_text::failed;
}

bool still_running(pid_t pid, int until) noexcept {
	// WNOWAIT, so asking reaps nothing: `wait` still gets the status.
	siginfo_t info{};
	return ::waitid(P_PID, static_cast<id_t>(pid), &info, until | WNOHANG | WNOWAIT) == 0 &&
	       info.si_pid == 0;
}

bool tree_walking_executor::run_hook(shell_state::hook_function which,
                                     std::span<const std::string_view> args) {
	const callback_scope callback{*this};
	const std::string_view name = shell_state::hook_name(which);
	const int status_before = _state.last_status();
	// A hook leaves $pipestatus as it found it, as zsh's doshfunc does with
	// noreturnval: a prompt that shows it shows the command line's (#421).
	const shell_state::status_hold statuses{_state};
	if (_state.has_hook_function(which))
		call_hook_function(name, args);
	if (_state.has_hook_array(which)) {
		tl::string array_name{name};
		array_name.append("_functions");
		parameter_value v;
		if (!_state.lookup_value(array_name, v) || !v.is_array || v.elements.count == 0) {
			// Nothing to run, and at the top level nothing a `local` hides can
			// come back on its own: the next Array write sets the bit again.
			if (_function_depth == 0)
				_state.forget_hook_array(which);
		} else {
			tl::vector<tl::string> names;
			names.reserve(v.elements.count);
			for (uint32_t i = 0; i < v.elements.count; ++i)
				names.emplace_back(v.elements[i]);
			for (const tl::string& each : names) {
				if (_exit_requested)
					break;
				if (_state.lookup_function(each) != nullptr) {
					// Each sees the `$?` the hook was entered with, as in zsh.
					_state.set_last_status(status_before);
					call_hook_function(each, args);
				}
			}
		}
	}
	// Unless the shell is leaving from inside one - `exit`, or errexit on a
	// failure in it - when the status is the one it leaves with.
	if (_exit_requested)
		return true;
	_state.set_last_status(status_before);
	return false;
}

// A user math function's call (#444): the shell function with the arguments the
// evaluator made, in this process, under the expansion that asked for it. Its
// status is nobody's, and what its commands leave in the executor and in `$?`
// and $pipestatus is put back, as a hook's is: the command being expanded has
// its own.
[[gnu::cold, gnu::noinline]] math_call_end tree_walking_executor::run_math_function(
	const math_function& f, std::span<const tl::small_string> args) {
	const shell_state::function_definition* const found =
		_state.lookup_function(f.shell_function.empty() ? f.name.view() : f.shell_function.view());
	if (found == nullptr)
		return math_call_end::no_shell_function;
	const shell_state::function_definition target = *found;
	// The call copies its positional parameters, so nothing writes to these.
	tl::arena_array<char*> argv{_pool, args.size() + 2};
	argv.push(const_cast<char*>(f.name.c_str()));
	for (const tl::small_string& arg : args)
		argv.push(const_cast<char*>(arg.c_str()));
	argv.push(nullptr);

	const int status_before = _state.last_status();
	const shell_state::status_hold statuses{_state};
	const shell_state::command_origin caller = _state.command_origin_now();
	const auto tested = _status_tested;
	const auto substitutions = _substitutions;
	const bool expansion_error = _expansion_error;
	const bool no_match = _no_match;
	const bool saw_extended = _saw_extended_assignment;
	int status = 0;
	(void)try_run_function(*target.tree, argv, status, &target);
	_status_tested = tested;
	_substitutions = substitutions;
	_expansion_error = expansion_error;
	_no_match = no_match;
	_saw_extended_assignment = saw_extended;
	if (target.last_reference())
		_state.forget_source(target.tree->source());
	_state.restore_command_origin(caller);
	if (_exit_requested || _flow == control_flow::interrupted) {
		if (_exit_requested && !_aborting)
			_exit_from_math = _state.last_status();
		return math_call_end::left;
	}
	_state.set_last_status(status_before);
	return math_call_end::ok;
}

// The code of a glob qualifier (#347), run in this shell for one pathname. What
// it writes to REPLY and `reply` is the call's own, as zsh has it, and the
// executor is put back as for a math function.
[[gnu::cold, gnu::noinline]] glob_reply tree_walking_executor::run_glob_code(
	std::string_view code, std::string_view name, std::string_view context,
	tl::vector<tl::small_string>& replies) {
	const int status_before = _state.last_status();
	const shell_state::status_hold statuses{_state};
	const shell_state::command_origin caller = _state.command_origin_now();
	const auto tested = _status_tested;
	const auto substitutions = _substitutions;
	const bool expansion_error = _expansion_error;
	const bool no_match = _no_match;
	const bool saw_extended = _saw_extended_assignment;
	_state.enter_code_scope();
	(void)_state.make_local("reply");
	(void)_state.unset("reply");
	(void)_state.make_local("REPLY");
	(void)_state.set("REPLY", name);
	replies.clear();
	int status = 0;
	{
		const call_frame_guard frame{_state, context == "globqual"
		                                        ? shell_state::call_frame::kind::glob_qualifier
		                                        : shell_state::call_frame::kind::glob_sort};
		status = run_source(code);
	}
	parameter_value v;
	if (_state.lookup_value("reply", v)) {
		if (v.is_array && v.elements.count == 0 && status == 0)
			status = 1;  // no name at all
		if (v.is_array)
			for (uint32_t i = 0; i < v.elements.count; ++i)
				replies.emplace_back(v.elements[i]);
		else
			replies.emplace_back(v.scalar);
	} else if (std::string_view one; _state.lookup("REPLY", one)) {
		replies.emplace_back(one);
	}
	(void)_state.leave_function_scope();
	_status_tested = tested;
	_substitutions = substitutions;
	_expansion_error = expansion_error;
	_no_match = no_match;
	_saw_extended_assignment = saw_extended;
	_state.restore_command_origin(caller);
	if (_exit_requested || _flow == control_flow::interrupted) {
		if (_exit_requested && !_aborting)
			_exit_from_math = _state.last_status();
		return glob_reply::leaving;
	}
	_state.set_last_status(status_before);
	return status == 0 ? glob_reply::keep : glob_reply::drop;
}

void tree_walking_executor::name_of_directory(std::string_view path,
                                              tl::vector<tl::small_string>& answer) {
	const int status_before = _state.last_status();
	const shell_state::status_hold statuses{_state};
	tl::vector<tl::string> functions;
	functions.emplace_back("zsh_directory_name");
	if (parameter_value more; _state.lookup_value("zsh_directory_name_functions", more) && more.is_array)
		for (uint32_t i = 0; i < more.elements.count; ++i)
			functions.emplace_back(more.elements[i]);
	_state.enter_code_scope();
	(void)_state.make_local("reply");
	(void)_state.unset("reply");
	const std::string_view args[] = {"d", path};
	for (const tl::string& function : functions) {
		int status = 1;
		if (!call_function(function.view(), args, status))
			break;  // `exit`, or Ctrl-C
		parameter_value v;
		if (status != 0 || !_state.lookup_value("reply", v))
			continue;
		if (v.is_array)
			for (uint32_t i = 0; i < v.elements.count; ++i)
				answer.emplace_back(v.elements[i]);
		break;
	}
	(void)_state.leave_function_scope();
	if (!_exit_requested && _flow != control_flow::interrupted)
		_state.set_last_status(status_before);
}

// What a builtin runs as part of its own work, a style's code (#372): in this
// shell, `$?` as it was after.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::run_in_builtin(std::string_view code,
                                                                     int* status) {
	const int status_before = _state.last_status();
	const shell_state::status_hold statuses{_state};
	const shell_state::command_origin caller = _state.command_origin_now();
	const auto tested = _status_tested;
	const auto substitutions = _substitutions;
	const bool expansion_error = _expansion_error;
	const bool no_match = _no_match;
	const bool saw_extended = _saw_extended_assignment;
	{
		const call_frame_guard frame{_state, shell_state::call_frame::kind::style};
		const lineno_pin_guard line{_state, true};
		const int passes = std::exchange(_abort_passes, _source_depth + 1);
		const int own = run_source(code);
		_abort_passes = passes;
		if (status != nullptr)
			*status = own;
	}
	_status_tested = tested;
	_substitutions = substitutions;
	_expansion_error = expansion_error;
	_no_match = no_match;
	_saw_extended_assignment = saw_extended;
	_state.restore_command_origin(caller);
	if (_exit_requested || _flow == control_flow::interrupted)
		return false;
	_state.set_last_status(status_before);
	return true;
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::call_function(
	std::string_view name, std::span<const std::string_view> args, int& status) {
	const shell_state::function_definition* const found = _state.lookup_function(name);
	if (found == nullptr)
		return true;
	const shell_state::function_definition target = *found;
	tl::vector<tl::small_string> words;
	words.reserve(args.size() + 1);
	words.emplace_back(name);
	for (const std::string_view arg : args)
		words.emplace_back(arg);
	tl::arena_array<char*> argv{_pool, words.size() + 1};
	for (tl::small_string& word : words)
		argv.push(const_cast<char*>(word.c_str()));
	argv.push(nullptr);

	const shell_state::command_origin caller = _state.command_origin_now();
	const auto tested = _status_tested;
	const auto substitutions = _substitutions;
	const bool expansion_error = _expansion_error;
	const bool no_match = _no_match;
	const bool saw_extended = _saw_extended_assignment;
	(void)try_run_function(*target.tree, argv, status, &target);
	_status_tested = tested;
	_substitutions = substitutions;
	_expansion_error = expansion_error;
	_no_match = no_match;
	_saw_extended_assignment = saw_extended;
	if (target.last_reference())
		_state.forget_source(target.tree->source());
	_state.restore_command_origin(caller);
	return !_exit_requested && _flow != control_flow::interrupted;
}

int tree_walking_executor::call_hook_function(std::string_view name,
                                              std::span<const std::string_view> args) {
	// BY NAME, QUOTED, so nothing in the line is expanded twice and no alias
	// stands in for the function.
	tl::string line;
	const auto quoted = [&line](std::string_view word) {
		line += '\'';
		for (const char c : word) {
			if (c == '\'')
				line.append("'\\''");
			else
				line += c;
		}
		line += '\'';
	};
	quoted(name);
	for (const std::string_view arg : args) {
		line += ' ';
		quoted(arg);
	}
	return run_source(line);
}

void tree_walking_executor::run_zshexit(int status) {
	// The main shell's exit only: zsh runs it neither in a subshell nor when a
	// function returns. After the EXIT trap, with `$?` the status the shell
	// leaves with, which it does not change.
	if (_state.in_subshell() || !_state.has_hook(shell_state::hook_function::zshexit))
		return;
	const bool already_exiting = std::exchange(_exit_requested, false);
	const bool aborting = std::exchange(_aborting, false);
	_state.set_last_status(status);
	_state.run_hook(shell_state::hook_function::zshexit);
	_exit_requested = already_exiting || _exit_requested;
	_aborting = aborting || _aborting;
}

// ABANDONS THE LINE an interactive shell is running, the way SIGINT does (#52)
// - out of every loop, function, `eval` and `.` back to run_input - but leaving
// `status` as `$?` rather than 130. One unwind rather than two: every construct
// that lets an interrupt out already lets this out.
void tree_walking_executor::abandon_line(int status) {
	_flow = control_flow::interrupted;
	_abandoned_with = status;
}

int tree_walking_executor::run_traps_of_the_line() {
	run_pending_traps();
	if (_flow == control_flow::interrupted && _interrupter < 0)
		return _trap_interrupts;
	// `trap '...; return N'`, whose N may be 0: the line goes all the same.
	if (_flow == control_flow::return_from && _state.like_zsh())
		return _trap_returned != 0 ? _trap_returned : 1;
	return 0;
}

int tree_walking_executor::traps_at_prompt() {
	const int status = _state.last_status();
	const int given_up = run_traps_of_the_line();
	if (!_exit_requested) {
		_flow = control_flow::normal;
		_state.set_last_status(status);
	}
	_abandoned_with.reset();
	return given_up;
}

void tree_walking_executor::complete_at_prompt(const completion_question& asked,
                                               completion_reply& into) {
	run_completion(_state, asked, into);
	if (!_exit_requested)
		_flow = control_flow::normal;
	_abandoned_with.reset();
}

void tree_walking_executor::interrupt_at_prompt() {
	// BEFORE the traps, so a trap body reads the 130 the cancel produced - and
	// after them too, because `run_pending_traps` restores `$?` around a body it
	// ran and the interactive default sets 130 only where no trap exists. Both
	// paths land on the same number, which is what #98 decision 3 asks for.
	_state.set_last_status(128 + SIGINT);
	const int given_up = run_traps_of_the_line();
	if (_flow == control_flow::interrupted || given_up != 0)
		_flow = control_flow::normal;
	_abandoned_with.reset();
	_state.set_last_status(given_up != 0 ? given_up : 128 + SIGINT);
	// A CANCELLED LINE IS A BOUNDARY TOO (#199): no command ran, but the shell is
	// between commands and about to read again, which is the whole of what the
	// host is told. LAST, not beside the `run_pending_traps` above, because the
	// two lines after it are what settle `$?` - a host that renders a prompt at a
	// boundary would otherwise read a status this function is still fixing up.
	_state.cooperation().on_command_boundary();
}

// A REGULAR file and nothing else. POSIX confines the rule to a seekable input,
// and a regular file is the only thing lseek can be trusted to put back: a
// character device may be seekable and un-rewindable at once, and a shell that
// tried would lose input rather than hand it back.
script_input::script_input(int fd) noexcept : _from(fd) {
	struct stat st;
	if (fstat(fd, &st) != 0)
		return;
	_device = st.st_dev;
	_inode = st.st_ino;
	if (!S_ISREG(st.st_mode))
		return;
	const off_t here = lseek(fd, 0, SEEK_CUR);
	if (here < 0)
		return;
	_fd = fd;
	_origin = here;
}

bool script_input::elsewhere() const noexcept {
	struct stat st;
	return _fd < 0 && (fstat(_from, &st) != 0 || st.st_dev != _device || st.st_ino != _inode);
}

bool script_input::still_the_script() noexcept {
	if (_fd < 0)
		return false;
	struct stat st;
	if (fstat(_fd, &st) == 0 && st.st_dev == _device && st.st_ino == _inode)
		return true;
	// `exec < other` displaced the script, or the descriptor was closed. Either
	// way there is no input file to hand anything back to; see elsewhere.
	_fd = -1;
	return false;
}

void script_input::drop_nul_bytes(tl::string& script) {
	size_t kept = script.view().find('\0');
	if (kept == std::string_view::npos) [[likely]]
		return;
	for (size_t i = kept; i < script.size(); ++i) {
		if (script[i] == '\0')
			_dropped.push_back(kept);
		else
			script.data()[kept++] = script[i];
	}
	script.resize(kept);
}

void script_input::hand_back(size_t consumed) noexcept {
	if (!still_the_script())
		return;
	size_t before = 0;
	while (before < _dropped.size() && _dropped[before] < consumed)
		++before;
	consumed += before;
	if (lseek(_fd, _origin + static_cast<off_t>(consumed), SEEK_SET) < 0)
		_fd = -1;
}

size_t script_input::resume_at(size_t fallback, size_t limit) noexcept {
	if (!still_the_script())
		return fallback;
	const off_t now = lseek(_fd, 0, SEEK_CUR);
	if (now < 0) {
		_fd = -1;
		return fallback;
	}
	// Before the origin means the command rewound past where the shell started
	// reading; the shell can only re-run what it holds, so it starts over. Past
	// the end means the file grew after it was read: the shell runs the script it
	// was GIVEN, so that is end of input either way.
	if (now < _origin)
		return 0;
	size_t moved = static_cast<size_t>(now - _origin);
	size_t before = 0;
	while (before < _dropped.size() && _dropped[before] + before < moved)
		++before;
	moved -= before;
	return moved > limit ? limit : moved;
}

script_feed::script_feed(int fd, bool zsh) noexcept : _fd(fd), _zsh(zsh) {
	struct stat st;
	if (fstat(fd, &st) != 0 ||
	    !(S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) || ::isatty(fd) != 0))
		return;
	reserve();
}

script_feed::script_feed(int fd, bool zsh, std::string_view read) noexcept : _fd(fd), _zsh(zsh) {
	reserve();
	_counted = (read.size() + kStep - 1) / kStep * kStep;
	if (_text == nullptr || _counted >= kLargest || !tl::memory_limit::has_room(_counted)) {
		tl::memory_limit::pass();
		_counted = 0;
		_ended = _too_large = true;
		return;
	}
	tl::memory_limit::count_mapping(static_cast<ptrdiff_t>(_counted));
	std::memcpy(_text, read.data(), read.size());
	_size = read.size();
}

void script_feed::reserve() noexcept {
	void* const room = ::mmap(nullptr, kLargest, PROT_READ | PROT_WRITE,
	                          MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	if (room != MAP_FAILED)
		_text = static_cast<char*>(room);
}

script_feed::~script_feed() {
	if (_text == nullptr)
		return;
	(void)::munmap(_text, kLargest);
	tl::memory_limit::count_mapping(-static_cast<ptrdiff_t>(_counted));
}

bool script_feed::more(std::string_view& source) noexcept {
	if (_ended)
		return false;
	const size_t from = _size;
	bool continued = true;
	while (continued && !_ended) {
		const size_t line = _size;
		for (;;) {
			// What the shell may hold (#493), and the room there is.
			if (_size == _counted) [[unlikely]] {
				if (_size + kStep >= kLargest || !tl::memory_limit::has_room(kStep)) {
					tl::memory_limit::pass();
					_ended = _too_large = true;
					return false;
				}
				_counted += kStep;
				tl::memory_limit::count_mapping(kStep);
			}
			char c;
			const ssize_t got = ::read(_fd, &c, 1);
			if (got < 0 && errno == EINTR)
				continue;
			if (got <= 0) {
				_ended = true;
				if (_size != line) {
					if (!_zsh && ends_escaped(text()))
						_text[_size++] = '\\';
					_text[_size++] = '\n';
				}
				break;
			}
			if (c == '\0') [[unlikely]] {
				if (!_zsh)
					continue;
				nul_in_values = true;
			}
			_text[_size++] = c;
			if (c == '\n')
				break;
		}
		// A line continued by the next one is read with it: a word may go on there.
		size_t slashes = 0;
		while (slashes + 1 < _size - line && _text[_size - 2 - slashes] == '\\')
			++slashes;
		continued = slashes % 2 != 0;
	}
	source = text();
	return _size != from;
}

// Whether nothing executable follows `at`: blanks, newlines and `#` comments.
// A comment can start here only where a word could, which is after a blank or
// a newline - and where the parser stopped, a command ended.
static bool only_comments_left(std::string_view source, size_t at) noexcept {
	while (at < source.size()) {
		const char c = source[at];
		if (c == ' ' || c == '\t' || c == '\n') {
			++at;
		} else if (c == '#') {
			const size_t eol = source.find('\n', at);
			if (eol == std::string_view::npos)
				return true;
			at = eol + 1;
		} else {
			return false;
		}
	}
	return true;
}

namespace {

// Whether `source` may read `$_`: a `_` that no ASCII name continues, after what
// can stand before a parameter's name.
bool names_last_argument(std::string_view source) noexcept {
	for (size_t at = source.find('_'); at != std::string_view::npos; at = source.find('_', at + 1)) {
		if (at == 0 || std::string_view{"${)#=~^+"}.find(source[at - 1]) == std::string_view::npos)
			continue;
		if (at + 1 == source.size() || !shell_name::is_ascii_rest(source[at + 1]))
			return true;
	}
	return false;
}

constexpr name_filter kSpecialBuiltinNames = [] {
	name_filter names;
	for (const builtin_descriptor& b : kBuiltinRegistry)
		if (b.kind == builtin_kind::special)
			names.add(b.name);
	return names;
}();

} // namespace

void tree_walking_executor::keep_last_argument(std::string_view source) {
	if (_keeps_last_argument || _state.current_emulation().shell == emulation::sh ||
	    !(_state.interactive() || names_last_argument(source)))
		return;
	_keeps_last_argument = true;
	// The one the environment brought is the caller's command, not a word here.
	_state.unmark_exported("_");
	std::ignore = _state.set("_", "");
}

[[gnu::cold]] void tree_walking_executor::note_last_argument(const tl::arena_array<char*>& argv) {
	const char* last = "";
	for (const char* const word : argv)
		if (word != nullptr)
			last = word;
	std::ignore = _state.set("_", last);
}

void tree_walking_executor::run_startup_file(std::string_view path) {
	if (::access(tl::string{path}.c_str(), R_OK) != 0)
		return;
	// A path without a slash is a file here, not one to look for on $PATH.
	const tl::string here = path.find('/') == std::string_view::npos ? tl::concat("./", path)
	                                                                  : tl::string{path};
	int status = 0;
	_state.set_reads_startup_file(true);
	(void)run_dot_script(here, status, nullptr);
	_state.set_reads_startup_file(false);
	_state.set_last_status(status);
}

bool tree_walking_executor::run_named_file(std::string_view path, int& status) {
	const callback_scope callback{*this};
	// `./` on a relative path, so neither $PATH nor pathdirs is asked.
	const bool rooted = path.starts_with('/') || path.starts_with("./") || path.starts_with("../");
	const tl::string here = rooted ? tl::string{path} : tl::concat("./", path);
	const bool found = run_dot_script(here, status, nullptr);
	_state.set_last_status(status);
	return found && !std::exchange(_dot_script_aborted, false);
}

// bash runs $PROMPT_COMMAND, or each element of the Array of that name, as
// commands of its own; an error in one is reported and the next line is read.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::run_prompt_command() {
	const int status = _state.last_status();
	// $PIPESTATUS is the command line's in the commands and after them.
	const shell_state::status_hold statuses{_state};
	tl::vector<tl::string> commands;
	if (parameter_value value; _state.lookup_value("PROMPT_COMMAND", value)) {
		if (value.is_array)
			for (uint32_t i = 0; i < value.elements.count; ++i)
				commands.emplace_back(value.elements[i]);
		else
			commands.emplace_back(value.scalar);
	}
	for (const tl::string& command : commands) {
		_in_prompt_command = true;
		(void)run_source(command);
		_in_prompt_command = false;
		if (_exit_requested)
			return;
		// An aborted one abandoned its own line, not the next one.
		if (_flow == control_flow::interrupted)
			_flow = control_flow::normal;
		_state.set_last_status(status);
	}
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::prompt_on_pipe() {
	run_prompt_command();
	std::string_view text;
	if (_exit_requested || !_state.lookup("PS1", text))
		return;
	tl::string shown;
	expand_prompt(_state, tl::string{text}, prompt_expansion::full, shown);
	flush_command_streams();
	std::fwrite(shown.data(), 1, shown.size(), stderr);
}

tree tree_walking_executor::next_typed(std::string_view source, size_t& at, tl::string& typed,
                                       script_feed* feed) {
	const size_t from = at;
	typed.clear();
	tree read = feed != nullptr
	                ? syntax::parse_next_command(_pool, source, at, &_state, *feed)
	                : syntax::parse_next_command(_pool, source, at, &_state);
	if (feed != nullptr)
		source = feed->text();
	std::string_view line = source.substr(from, at - from);
	while (line.starts_with('\n'))
		line.remove_prefix(1);
	history_answer answer = history_answer::unchanged;
	tl::string shown;
	history_console* const history = _state.history();
	if (history != nullptr)
		history->run_typed({});  // the last line runs no more
	if (_state.interactive() && expands_history(_state, line))
		answer = expand_history(_state, _runner, _pool, line, typed, shown);
	if (answer != history_answer::unchanged)
		line = shown.view();
	while (line.ends_with('\n'))
		line.remove_suffix(1);
	if (answer == history_answer::expanded || answer == history_answer::print_only)
		std::fprintf(stderr, "%.*s\n", static_cast<int>(line.size()), line.data());
	if (answer == history_answer::failed)
		_state.set_last_status(1);
	else if (history != nullptr && line.find_first_not_of(" \t\n") != std::string_view::npos) {
		history->run_typed(line);
		_state.set_history_event(_state.history_event() + 1);
	}
	if (answer != history_answer::expanded && answer != history_answer::quiet)
		typed.clear();
	if (answer == history_answer::unchanged)
		return read;
	return syntax::parse(_pool, typed.view(), &_state);
}

int tree_walking_executor::run_input(std::string_view source, bool echo_when_verbose,
                                     script_input* input, script_feed* feed) {
	// What is not read yet may name it.
	keep_last_argument(feed != nullptr ? std::string_view{"$_"} : source);
	int status = _state.last_status();
	size_t at = 0;
	// Where each command's tree and everything it ran begins, and where the pool
	// goes back to once the command is done (#323). Without it a script's commands
	// were parsed one after another into the same 32 KB, and every command past
	// that boundary parsed and ran on malloc.
	char* const mark = _pool.at();
	const tl::rewind_scope rewinds{_pool};
	if (_prompts_on_pipe) [[unlikely]] {
		load_bash_history(_state);
		prompt_on_pipe();
		if (_exit_requested)
			at = source.size();
	}
	tl::string typed;  // next_typed's, which the tree views
	// zsh reads the string of `-c` to its end before it runs any of it, as its
	// `eval` does: with a parse error in it nothing runs, and an alias it defines
	// is for a later `eval`. bash and dash read it a command at a time.
	const bool whole = _state.is_command_string() && _state.like_zsh() && feed == nullptr &&
	                   input == nullptr && !_typed_on_pipe;
	std::optional<script_feed> moved;  // where `exec <file` sent a script on standard input
	while (at < source.size() || (feed != nullptr && !feed->ended())) {
		const size_t from = at;
		// The tree dies with this command. A function it defines COPIES its body
		// into storage the function owns (#234, syntax::owned_subtree), so nothing
		// the next command can reach points back into this tree or this text.
		_pool.reset(mark);
		// The tree views the alias bodies it substituted until it dies here, at
		// the end of the pass; the last hold to go sweeps the bodies the command
		// retired (#359).
		const shell_state::alias_hold hold{_state};
		if (whole)
			at = source.size();
		const tree parsed =
			whole             ? syntax::parse(_pool, source, &_state)
			: _typed_on_pipe  ? next_typed(source, at, typed, feed)
			: feed != nullptr ? syntax::parse_next_command(_pool, source, at, &_state, *feed)
							  : syntax::parse_next_command(_pool, source, at, &_state);
		if (feed != nullptr) [[unlikely]] {
			source = feed->text();
			if (feed->too_large()) {
				if (moved)
					input->too_large = true;
				_state.forget_origin(parsed);
				break;
			}
			if (feed->ended() && at >= source.size() && parsed.holds_no_command() &&
			    !parsed.has_errors()) {
				echo_if_verbose(source.substr(from), echo_when_verbose);
				// zsh's EXIT trap is past the last line then.
				_state.set_command_origin(parsed, static_cast<uint32_t>(source.size()));
				if (_state.like_zsh() && !_defer_exit_trap &&
				    _state.signals().disposition_of(kExitTrap) == disposition::handler)
					_state.pin_lineno();
				_state.forget_origin(parsed);
				break;
			}
		}
		echo_if_verbose(source.substr(from, at - from), echo_when_verbose);
		// BEFORE the command runs, not after: the whole point is that a command
		// reading fd 0 finds it positioned at the byte after itself (#67).
		if (input != nullptr)
			input->hand_back(at);
		// The last command of `-c` may replace the shell (#420): nothing is read
		// after this tree, so its last command is the shell's last.
		if (_input_is_the_shell && only_comments_left(source, at)) [[unlikely]]
			claim_last_command(parsed, parsed.root(), /*shells_own=*/true);
		_line_tree = &parsed;
		const bool recorded = _state.history_recorded();
		if (recorded) [[unlikely]]
			record_bash_line(_state, parsed, source.substr(from, at - from));
		if (input != nullptr && parsed.has_errors()) [[unlikely]]
			status = refuse_line(parsed);
		else
			status = run_parsed(parsed);
		if (recorded) [[unlikely]]
			finish_bash_line(_state);
		// zsh's EXIT trap reads the line the shell ended on, and nothing knows it
		// once this tree is gone. run_exit_trap's pin takes it over.
		if ((_exit_requested || at >= source.size()) && !_defer_exit_trap &&
		    _state.signals().disposition_of(kExitTrap) == disposition::handler) [[unlikely]] {
			if (input != nullptr)
				std::ignore = input->resume_at(at, source.size());
			if (!_exit_requested && input != nullptr && input->elsewhere()) {
				// Not the last one: see below.
			} else if (_state.like_zsh()) {
				if (_exit_requested || feed == nullptr)
					_state.pin_lineno();
			} else if (_state.current_emulation().shell == emulation::bash)
				_state.running_command(_exit_command);
		}
		_state.forget_origin(parsed);
		if (!typed.empty()) [[unlikely]]
			_state.forget_source(typed.view());
		// THIS is the prompt an interrupted command returns to (#52). Clearing the
		// unwind here and not in run_parsed is what makes the interrupt travel out of
		// a function, an `eval` and a `.` script the same way it travels out of a
		// loop - and clearing it before the exit test below is what leaves the EXIT
		// trap free to run its whole body afterwards.
		//
		// AND `$?` IS 130 HERE, whichever frame noticed the interrupt (#241). The
		// unwind's own status is whatever the command it cut short last returned:
		// `while :; do :; done` interrupted between the condition and the body
		// returned the `:`'s 0, and the list above it set `$?` from that after
		// `run_pending_traps` had set 130. The cancel the loop used to replay at the
		// next prompt papered over it by setting 130 a second time.
		//
		// Unless the line was ABANDONED rather than interrupted, which unwinds the
		// same way and leaves its own status: see abandon_line.
		if (_flow == control_flow::interrupted) {
			_flow = control_flow::normal;
			status = _abandoned_with.value_or(128 + SIGINT);
			_abandoned_with.reset();
			_state.set_last_status(status);
		}
		// zsh's error abort abandons the LINE of an interactive shell, which
		// reads on; a script exits 1 below (abort_to_eval).
		// The string of `zsh -i -c` is one input, and ends whole (#471).
		if (_aborting &&
		    ((_state.interactive() && !(_state.is_command_string() && _state.like_zsh())) ||
		     abandons_line() || continues_on_error()) &&
		    contain_abort())
			status = _state.last_status();
		// `_input_ended` is a `return` outside any function or dot script, which
		// dash and zsh both answer by ending the input. Not folded into
		// `_exit_requested`: that flag is `exit`, and every construct that stops
		// early for it would then stop for a `return` too, whose whole point is that
		// the function or script it was in decides. Only THIS loop reads it.
		if (_exit_requested || _input_ended)
			break;
		// A line with a syntax error is over (#459), also the lines a paste put
		// below it. An interactive shell on a pipe reads on.
		if (input == nullptr && parsed.has_errors()) [[unlikely]]
			break;
		// And the command may have read some of what it was handed: `read a` takes
		// the next line, `cat` takes the rest of the file. Where it left the
		// descriptor is where the shell reads on from - which is how a pipeline is
		// fed its own following lines instead of executing them.
		if (input != nullptr)
			at = input->resume_at(at, source.size());
		// `exec <file`: the next command comes from there (#530), in dash once
		// what it holds has run. A byte at a time, so that those commands find
		// the rest; behind the text so far, so that the lines are counted on.
		if (input != nullptr && feed == nullptr &&
		    (at >= source.size() || _state.current_emulation().shell != emulation::sh) &&
		    input->elsewhere()) [[unlikely]] {
			keep_last_argument("$_");
			_pool.reset(mark);
			_state.forget_source(source);
			feed = &moved.emplace(STDIN_FILENO, _state.like_zsh(), source.substr(0, at));
			source = feed->text();
			input->too_large = feed->too_large();
		}
		if (_prompts_on_pipe) [[unlikely]] {
			prompt_on_pipe();
			if (_exit_requested)
				break;
		}
	}
	_line_tree = nullptr;
	if (_holds_rest) [[unlikely]]
		leave_rest(status);
	if (_prompts_on_pipe) [[unlikely]] {
		if (!_exit_requested)
			std::fputs("exit\n", stderr);
		save_bash_history(_state);
	}
	// And the last command's tree goes too, or an interactive session - one call
	// per line - would leave one tree behind per line.
	_pool.reset(mark);
	// The caller owns the text and may free it once this returns (#234).
	_state.forget_source(source);
	if (_defer_exit_trap)
		return status;
	int from_trap = 0;
	if (run_exit_trap(from_trap))
		status = from_trap;
	run_zshexit(status);
	return status;
}

// `set -v`: the shell writes its input to standard error AS IT READS IT.
//
// Per command rather than once for the whole input, which is both what dash does
// and what makes `set -v` partway through a script echo only the rest of it. The
// bytes are the input's own, comments and blank lines included, so the echo of a
// whole script is byte-identical to the script.
void tree_walking_executor::echo_if_verbose(std::string_view unit, bool enabled) {
	if (enabled && _state.opts().verbose)
		std::fwrite(unit.data(), 1, unit.size(), stderr);
}

// Says what is wrong with a tree that will not be run.
//
// Named rather than generic: dash prints `Syntax error: Unterminated quoted
// string`, and a bare `lesh: syntax error` for `echo it's` reads as a complaint
// about the script rather than about the apostrophe that caused it. Nothing in
// either test suite compares the text - the yash suite's `-d` only requires
// stderr to be non-empty, and the differential harness compares stderr for
// emptiness alone - so the wording is free to be useful.
//
// POSITIONED AT THE DEFECT, which it has to set for itself: a syntax error is
// reported before any node of this command has RUN, so run_node has not named a
// place and the origin still holds the previous command's. `echo one` then
// `echo ;;` reported line 1, which is the one line in the file that is fine.
//
// The offending TOKEN's error_offset when there is one - the lexer records where
// the quote was opened, not merely which node ended up defective - and the node's
// own start otherwise. Same scan error_detail does, and for the same reason: a
// redirect's first token is the operator and its unterminated target is the one
// worth pointing at.
// zsh's words for the same defect: `unmatched '` for a quote the input ran
// out inside, positioned where the input ended, and otherwise `parse error
// near `TOKEN'`, naming the last token the parser had read when it gave up,
// a newline as `\n`.
[[gnu::cold]] static void report_zsh_syntax_error(shell_state& state, const tree& t,
                                                   syntax::node_index at) {
	const syntax::node& n = t[at];
	if (n.error == syntax::parse_error::function_of_alias) {
		state.set_command_origin(t, t.token_at(n.first_token).offset);
		const syntax::tree::text_region* const from = t.region_of(t.token_at(n.aux).offset);
		report_zsh({}, "defining function based on alias `%.*s'",
		           static_cast<int>(from->name.size()), from->name.data());
		report_zsh({}, "parse error near `()'");
		return;
	}
	for (uint32_t i = n.first_token; i <= n.last_token && i < t.token_count(); ++i) {
		const syntax::token& tok = t.token_at(i);
		const char quote = tok.error == syntax::token_error::unterminated_single_quote ? '\''
			: tok.error == syntax::token_error::unterminated_double_quote             ? '"'
			: tok.error == syntax::token_error::unterminated_backquote                ? '`'
			                                                                          : '\0';
		if (quote != '\0') {
			state.set_command_origin(t, static_cast<uint32_t>(t.source().size()));
			report_zsh({}, "unmatched %c", quote);
			return;
		}
	}
	const bool stopped = n.kind == syntax::node_kind::conditional && (n.aux & syntax::cond_stopped_at) != 0;
	if (n.kind == syntax::node_kind::conditional && n.aux != 0 && !stopped) {
		const uint32_t at_word = n.aux & ~syntax::cond_after_whole;
		const std::string_view word = t.text_of_token(t.token_at(at_word));
		const syntax::token& next = t.token_at(at_word + 1);
		// A lone dash is not the parser's to refuse there, and says less.
		const bool alone = at_word != n.aux ||
			(word == "-" && (next.kind != syntax::token_kind::word || t.text_of_token(next) == "]]"));
		state.set_command_origin(t, t.token_at(at_word).offset);
		report_zsh({}, "%scondition expected: %.*s", alone ? "" : "parse error: ",
		           static_cast<int>(word.size()), word.data());
		return;
	}
	uint32_t near = stopped ? n.aux & ~syntax::cond_stopped_at : n.last_token;
	// A loop whose body is missing: the word that is not one.
	if (n.error == syntax::parse_error::missing_terminator && near + 1 < t.token_count() &&
	    (n.kind == syntax::node_kind::for_loop || n.kind == syntax::node_kind::for_arith ||
	     n.kind == syntax::node_kind::repeat_loop) &&
	    t.token_at(near + 1).kind == syntax::token_kind::word)
		++near;
	while (near > n.first_token && near < t.token_count() &&
	       (t.token_at(near).kind == syntax::token_kind::end || t.token_at(near).length == 0))
		--near;
	if (near >= t.token_count()) {
		report_zsh({}, "parse error");
		return;
	}
	const syntax::token& tok = t.token_at(near);
	const bool newline = tok.kind == syntax::token_kind::newline;
	state.set_command_origin(t, newline ? tok.end_offset() : tok.offset);
	const std::string_view text = newline ? std::string_view{"\\n"} : t.text_of_token(tok);
	report_zsh({}, "parse error near `%.*s'", static_cast<int>(text.size()), text.data());
}

constexpr char kOutOfStack[] = "nested too deeply: no stack left";

static void report_syntax_error(shell_state& state, const tree& t) {
	// Nothing is wrong with the text: see tree::out_of_stack.
	if (t.out_of_stack()) [[unlikely]] {
		report("%s", kOutOfStack);
		return;
	}
	const syntax::node_index at = t.first_error();
	if (at != syntax::no_node && state.opts().on(zsh_opt::opt::zshdiagnostics)) [[unlikely]] {
		report_zsh_syntax_error(state, t, at);
		return;
	}
	if (at != syntax::no_node) {
		const syntax::node& n = t[at];
		uint32_t where = t.span_of(n).offset;
		for (uint32_t i = n.first_token; i <= n.last_token && i < t.token_count(); ++i)
			if (t.token_at(i).is_error()) {
				where = t.token_at(i).error_offset;
				break;
			}
		state.set_command_origin(t, where);
	}
	const char* detail = at == syntax::no_node ? nullptr : t.error_detail(t[at]);
	if (detail != nullptr)
		report("syntax error: %s", detail);
	else
		report("syntax error");
}

int tree_walking_executor::run_parsed(const tree& t, source_kind kind) {
	if (t.root() == syntax::no_node)
		return _state.last_status();

	// POSIX: a syntax error in a non-interactive shell exits without executing
	// anything. The parser deliberately recovers and returns a tree - that is what
	// the line editor needs (#10) - but recovery is for INSPECTION, not execution.
	// Running the parts that parsed is what made `echo a;; echo b` print both.
	//
	// The shell EXITS, rather than this one command merely reporting: input read
	// one command at a time would otherwise carry on to the next line, where dash
	// stops. The EXIT trap still runs, as it does in dash.
	//
	// The test is has_errors() and never incomplete(): a caller holding the whole
	// input has nothing left to continue, so an unterminated construct is a defect
	// here even though an interactive reader would answer it with a prompt. See
	// tree::incomplete() for why the two are separate questions.
	if (t.has_errors()) {
		if (t.out_of_stack()) [[unlikely]]
			return out_of_stack();
		report_syntax_error(_state, t);
		// Contained as zsh contains it, with bash's status: 2 (#469).
		const bool bash = _state.current_emulation().shell == emulation::bash;
		// What an `eval`, a dot script or a `$( )` reads fails alone in bash, and
		// the command that ran it goes on.
		if (bash && kind == source_kind::nested) {
			_state.set_last_status(2);
			return 2;
		}
		// AT A PROMPT the shell stays and nothing else differs (#459). It ran
		// what the parser recovered: `echo x >` printed x with its redirection
		// dropped, `cat <<` read the terminal. The status is a script's: 1
		// as in zsh, 2 in the sh preset. An `eval` ends as below.
		if (_state.interactive() &&
		    (kind == source_kind::shell_input || !_state.opts().on(zsh_opt::opt::errorabort))) {
			const int status = _state.opts().on(zsh_opt::opt::errorabort) && !bash ? 1 : 2;
			_state.set_last_status(status);
			return status;
		}
		// zsh: status 1, and an `eval` or a dot script that holds the error
		// fails with the error abort's status instead of ending the shell.
		if (_state.opts().on(zsh_opt::opt::errorabort)) [[unlikely]] {
			const int status = abort_to_eval();
			if (!bash)
				return status;
			_state.set_last_status(2);
			return 2;
		}
		_exit_requested = true;
		_state.set_last_status(2);  // an EXIT trap reads it, as in dash
		return 2;
	}

	// Everything per command is run_command_list's, which every compound body
	// shares. The starting status is the one row the two cannot agree on: the
	// shell's own input answers a unit holding no command with `$?`, and a body
	// answers zero. See run_command_list.
	if (!t.holds_no_command())
		_ran_command = true;
	return run_command_list(t, t.root(), kind, _state.last_status());
}

// A line of a script on standard input that does not parse: zsh reports it and
// reads the next one, bash and dash end there. At a prompt all go on.
[[gnu::cold]] int tree_walking_executor::refuse_line(const tree& t) {
	const emulation shell = _state.current_emulation().shell;
	if (_state.interactive() || t.out_of_stack() || shell == emulation::sh)
		return run_parsed(t);
	report_syntax_error(_state, t);
	const bool bash = shell == emulation::bash;
	_exit_requested = bash;
	_state.set_last_status(bash ? 2 : 1);
	return bash ? 2 : 1;
}

// THE COMMAND LOOP, and after #77 the only one in the shell.
//
// Reached by the shell's own input, by an `eval`, a `.`, a trap body and a
// command substitution (through run_parsed), and by every compound body in the
// language (through run_compound_list) - a brace group, a function body, a loop
// body, an `if` branch, a `case` item and a subshell.
//
// It is one function because the two it replaced were near-copies that had both
// drifted. #74 merged run_source's copy after finding it had gone without
// `run_pending_traps` for its whole life, which cost fifteen signal files three
// assertions each the moment #67 routed a command substitution through it. This
// third copy, in run_compound_list, was missing `set -n` - so `{ eval "set -n";
// echo after; }` printed `after` - and was ALSO failing to re-read the status a
// trap body exited with, which nobody had noticed at all.
//
// `list` is the node whose children are the commands, `kind` says whether an
// escaping unwind is consumed here or travels outward, and `status` is what an
// EMPTY list answers with. Three parameters rather than three loops: a copy is
// how a guard added to one reader silently fails to reach the others.
int tree_walking_executor::run_command_list(const tree& t, node_index list,
                                            source_kind kind, int status) {
	// EVERY LEVEL OF A SCRIPT'S NESTING COMES THROUGH HERE: a function, an
	// `eval`, a dot script, a trap, a `$( )` run in the shell, a group, a loop.
	// Each count bounds one of them; this is what bounds a mix (#485).
	if (stack_room::low()) [[unlikely]]
		return out_of_stack();
	const node& self = t[list];
	// EACH COMMAND GIVES ITS ARENA BACK (#323). Taken once, ABOVE everything the
	// caller holds - the tree, a `for`'s words, a brace group's saved fds, a
	// function call's argv - and every command in the list rewinds to it, so a
	// loop body's commands reuse the same bytes on every iteration instead of
	// walking the 32 KB pool off its end and falling back to malloc for each
	// array of each command after about the twelfth turn.
	//
	// Sound because a command's only result is its status. What it leaves for
	// later is copied into shell_state - variables, positional parameters,
	// aliases, traps, a function's body - and no caller grows an array it took
	// before this mark while the command runs. A `$( )` capture is the one that
	// could have: its in-process lane runs a builtin and never this loop, its
	// forked lane runs this loop in the child, while the parent only drains,
	// and its layered lane (#331 phase 3) runs this loop here but writes into
	// a string, copied into the capture only once the body is over.
	char* const mark = _pool.at();
	// And says so, for the debug build's check of that last sentence (#326).
	const tl::rewind_scope rewinds{_pool};
	// PROCESS SUBSTITUTIONS (#400) end with the command of the list that
	// started them: closed, zsh's `>(...)` waited for, `=(...)` files removed.
	// Here rather than per simple command, whose function is the hottest in
	// the shell; a `for` finishes its list's, a redirected compound command
	// its redirections', and an outer command's - a function's arguments -
	// sit below the mark. Only a tree with one in it can start one: a
	// function body, an `eval` and a `.` script are trees of their own.
	const size_t process_subs_mark = _process_subs.size();
	const bool may_start_process_subs = t.has_process_subs();
	for (uint32_t i = 0; i < self.children_count; ++i) {
		// `set -n`: read and parse, execute nothing. POSIX says the option is
		// ignored by an INTERACTIVE shell, or a typo would end the session.
		// Checked per command rather than once, so `set -n` partway through a
		// script stops the rest of it as well as a `sh -n` invocation stopping
		// everything - and, since #77, a body it is set inside stops there too
		// rather than running on to the next command in that body.
		if (_state.opts().no_exec && !_state.interactive())
			break;
		// THE DEBUG TRAP (#428): one byte, and the rest out of line. The one
		// test a command of a list pays; a command elsewhere is run_operand's.
		if (_state.signals().debug_trap() != 0) [[unlikely]]
			status = run_list_item_debugged(t, t.child_of(self, i));
		else
			status = run_node(t, t.child_of(self, i));
		if (may_start_process_subs && process_subs_since(process_subs_mark)) [[unlikely]]
			finish_process_subs(process_subs_mark);
		_pool.reset(mark);
		_state.set_last_status(status);
		run_pending_traps();
		// THE COMMAND BOUNDARY (#199, step 1a of #145). One call per command, here
		// because this is THE command loop - the shell's own input, an `eval`, a
		// `.`, a trap body, a command substitution and every compound body in the
		// language all run their commands through it, so a loop body's iterations
		// and a `;` list's commands are boundaries by construction rather than by a
		// second call site somebody has to remember. AFTER the traps: a trap body
		// is itself commands, and what the host is told about is the state they
		// left behind.
		//
		// Before the `_exit_requested` and interrupt tests below, and deliberately:
		// the command finished, which is the fact being reported. What the shell
		// does next is the next statement's business.
		_state.cooperation().on_command_boundary();
		// The status is re-read rather than kept: when a TRAP BODY exited, the
		// status the shell leaves with is the body's and not this command's.
		if (_exit_requested) {
			if (_exit_from_math >= 0)
				_state.set_last_status(_exit_from_math);
			status = _state.last_status();
			break;
		}
		// Before the `set -e` test, and deliberately: an interrupt is not a command
		// that failed, and 130 must not exit the shell of someone who ran `set -e`.
		if (_flow == control_flow::interrupted) {
			status = _state.last_status();
			break;
		}
		// A `return` that reached the SHELL'S OWN INPUT was inside no function and no
		// dot script, and POSIX leaves that unspecified. dash and zsh both END THE
		// INPUT with the status the return asked for - `return; echo x` prints
		// nothing in either - and lesh went on to the next command, so `return 7` was
		// a no-op that reported 7. Ending the input is also the only reading that
		// keeps `.` consistent: a dot script's `return` ends the script, and the
		// shell's own input is the outermost script there is.
		//
		// The flow is CLEARED here rather than left for run_input, so a `return` at
		// the top of a script leaves the EXIT trap free to run its whole body.
		if (_flow == control_flow::return_from) {
			// EVERY OTHER READER lets it through, and that is the whole of what `kind`
			// decides. `eval return` inside a function returns from the FUNCTION
			// (return-p.tst's 'returning out of eval'), so the unwind has to survive
			// this loop and be consumed by whatever invoked the source - try_run_function
			// for a function, the `.` builtin for a dot script. Consuming it here would
			// end the eval and carry on with the line after it.
			//
			// A COMPOUND BODY is the same case and the reason #77 could share this loop
			// at all: `f() { { return 7; }; echo no; }` has to return from `f`, so the
			// unwind travels out of the brace group to the construct that owns it. A
			// body that consumed it would break every loop and every function in the
			// language, which is why it is this one row that keeps run_compound_list
			// from simply being run_parsed.
			if (kind == source_kind::nested) {
				status = _state.last_status();
				// zsh takes ZERR for a `return` with a failing status, in the
				// function, before its traps are put back.
				if (status != 0) [[unlikely]] {
					zerr_on_return(status);
					status = _state.last_status();
				}
				break;
			}
			_flow = control_flow::normal;
			_input_ended = true;
			status = _state.last_status();  // a trap's `return` decides it too
			break;
		}
		// A `break` or `continue` cannot reach here in the shell's own process: with
		// no loop around it the builtin does nothing, and the outermost loop consumes
		// whatever level is left. It reaches here in a SUBSHELL, whose enclosing loop
		// is in the parent - and then it unwinds out of the subshell, which is what
		// dash does: `for i in 1; do echo "[$(break; echo insub)]"; done` prints `[]`.
		if (_flow == control_flow::break_loop || _flow == control_flow::continue_loop) {
			// Nested, and for the same reason: `for i in 1 2; do eval break; done` has to
			// break the loop the eval is INSIDE, so the level travels out to run_loop -
			// as it does out of a loop's own body, which is the ordinary spelling of
			// `break` and the case run_loop's consume_loop_flow is waiting for.
			if (kind == source_kind::nested) {
				status = _state.last_status();
				break;
			}
			_flow = control_flow::normal;
			_input_ended = true;
			break;
		}
		// ZERR, errexit, printexitvalue and errreturn: one test of the status,
		// the rest out of line. By value, so `status` stays in a register: the
		// list ends with `$?`, which is this status unless a trap's `return` or
		// `exit` replaced it.
		if (status != 0) [[unlikely]] {
			if (command_failed(t, t.child_of(self, i), status)) {
				status = _state.last_status();
				break;
			}
		}
	}
	return status;
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::command_failed(
	const tree& t, node_index n, int status) {
	// A body a lazy fork abandoned fails nothing: its child decides (#331).
	if (_layer_forked) [[unlikely]]
		return true;
	// zsh's ZERR, bash's ERR: where errexit would look, whatever errexit says,
	// and before it. Not from inside its own body.
	uint8_t done = 0;
	if (!_status_tested && _errexit_suppressed == 0 &&
	    _state.signals().disposition_of(kZerrTrap) == disposition::handler &&
	    !zerr_trap_blocked()) {
		// A call left the shell in its body: bash's trap reads the call's line,
		// and the last command the body ran.
		tl::string failed;
		const bool bash = _state.signals().call_traps() != 0;
		if (bash) {
			// The last stage is the one that failed.
			if (t[n].kind == node_kind::pipeline && t[n].children_count != 0)
				_state.set_command_origin(
					t, t.span_of(t[t.child_of(t[n], t[n].children_count - 1)]).offset);
			_state.running_command(failed);
		}
		{
			const shell_state::command_origin left = _state.command_origin_now();
			if (bash && left.tree != &t)
				_state.set_command_origin(t, t.span_of(t[n]).offset);
			const command_pin_guard command{_state, bash ? &failed : nullptr};
			run_zerr_trap(status);
			if (bash)
				_state.restore_command_origin(left);
		}
		// What the body's commands left is theirs; this status is still this
		// command's. Marked done once errexit and errreturn have had it.
		_status_tested = 0;
		done = kZerrDone;
		if (_exit_requested || _flow != control_flow::normal) {
			_status_tested = done;
			return true;
		}
	}
	bool ends = false;
	if (errexit_fires(status)) {
		ends = _exit_requested = true;
		_errexit_depth = _function_depth;
	} else if ((_state.opts().flags & (zsh_opt::flag(zsh_opt::opt::printexitvalue) |
	                                 zsh_opt::flag(zsh_opt::opt::errreturn))) != 0)
		ends = zsh_command_failed(status);
	_status_tested |= done;
	return ends;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::zerr_on_return(int status) {
	// bash's ERR waits for the call to have failed.
	if (_status_tested != 0 || _errexit_suppressed != 0 || _state.signals().call_traps() != 0 ||
	    _state.signals().disposition_of(kZerrTrap) != disposition::handler ||
	    zerr_trap_blocked())
		return;
	// The trap body runs as commands do, not inside the unwind it interrupts.
	_flow = control_flow::normal;
	run_zerr_trap(status);
	_status_tested = 0;
	if (_flow == control_flow::normal) {
		_flow = control_flow::return_from;
		_state.set_last_status(status);
		// And errexit here too, as zsh's: the call site will not look again.
		if (errexit_fires(status)) {
			_exit_requested = true;
			_errexit_depth = _function_depth;
		}
	}
	_status_tested = kZerrDone;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::run_zerr_trap(int status) {
	const std::optional<int> outer = _state.trap_entry_status();
	_state.set_trap_entry_status(status);
	_zerr_running = true;
	const bool function = _state.signals().is_function_trap(kZerrTrap);
	const lineno_pin_guard line{_state, _state.current_emulation().shell != emulation::sh};
	const int in_trap = function ? call_trap_function(kZerrTrap)
	                             : run_source(tl::string{_state.signals().trap_command(kZerrTrap)});
	_zerr_running = false;
	_state.set_trap_entry_status(outer);
	if (_exit_requested || _flow == control_flow::interrupted)
		return;
	// `return` in a trap returns from the function the command failed in,
	// with the trap's status - and the call site does not fail again for it.
	if (_flow == control_flow::return_from)
		return;
	// A TRAPZERR that returns non-zero is an interrupt, with its status.
	if (function && _trap_interrupts != 0) {
		_state.set_last_status(in_trap);
		if (_state.interactive())
			abandon_line(in_trap);
		else
			_exit_requested = true;
		return;
	}
	_state.set_last_status(status);
}

// THE DEBUG TRAP (#428). Two readings, one runner.
//
// zsh (exec.c, execlist): before each command of a list - zsh's sublist, an
// and-or list here - of every list the shell runs: a function's body, a
// subshell's, a `$( )`'s, an `eval`'s. Not inside any trap. `$ZSH_DEBUG_CMD`
// is the command as `functions` would print it, for the trap only. ERR_EXIT
// is off while it runs; a trap that turns it on skips the command, and it is
// off again after. Under `unsetopt DEBUG_BEFORE_CMD` it runs AFTER each
// command instead, with that command's `$?`, and skips nothing.
//
// bash (execute_cmd.c): before each simple command, `for` iteration, `case`,
// `select`, `[[ ]]`, `(( ))` and `for (( ))` clause - not a function body, a
// `.` script or a subshell without `set -T` (they take it aside), and not
// inside itself. `$BASH_COMMAND` is the command.
//
// Both: `$?` is the command's before and after; `return` in it returns from
// the function the command is in, and the command does not run; `exit` exits.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::run_debug_trap(std::string_view text,
                                                                       bool before) {
	const bool bash = (_state.signals().debug_trap() & signal_state::kDebugNode) != 0;
	if (_debug_running || (!bash && _state.trap_entry_status().has_value()))
		return false;
	const bool function = _state.signals().is_function_trap(kDebugTrap);
	const tl::string command{_state.signals().trap_command(kDebugTrap)};
	const int saved = _state.last_status();
	static constexpr std::string_view name = "ZSH_DEBUG_CMD";
	if (!bash && before)
		(void)_state.set(name, text);
	// bash's stays the command a trap interrupted while that trap runs.
	tl::string own;
	if (bash && !_state.trap_entry_status().has_value())
		own.assign(text);
	const command_pin_guard pinned{_state, own.empty() ? nullptr : &own};
	const bool errexit = _state.opts().exit_on_error;
	if (!bash && errexit)
		_state.mutable_opts().exit_on_error = false;
	const std::optional<int> outer = _state.trap_entry_status();
	_state.set_trap_entry_status(saved);
	_debug_running = true;
	int in_trap = 0;
	{
		const lineno_pin_guard line{_state, true};
		in_trap = run_trap_action(kDebugTrap, function, command);
	}
	_debug_running = false;
	_state.set_trap_entry_status(outer);
	bool skip = false;
	if (!bash) {
		if (before)
			(void)_state.unset(name);
		skip = before && _state.opts().exit_on_error;
		if (_state.opts().exit_on_error != errexit)
			_state.mutable_opts().exit_on_error = errexit;
	}
	if (_exit_requested || _flow != control_flow::normal)
		return true;
	// A TRAPDEBUG that returns non-zero is an interrupt, with its status.
	if (function && _trap_interrupts != 0) {
		_state.set_last_status(in_trap);
		if (_state.interactive())
			abandon_line(in_trap);
		else
			_exit_requested = true;
		return true;
	}
	// Under `shopt -s extdebug` a trap that fails skips the command, as if it had
	// succeeded; with 2, in a function or a dot script, it returns from that.
	if (bash && in_trap != 0 && (_state.opts().shopts & shopt::kExtDebug) != 0) {
		const bool returns = in_trap == 2 && (_function_depth > 0 || _state.dot_depth() > 0);
		if (returns) {
			_state.status_before_return() = saved;
			_flow = control_flow::return_from;
		}
		_state.set_last_status(returns ? 2 : 0);
		return true;
	}
	_state.set_last_status(saved);
	return skip;
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_list_item_debugged(const tree& t,
                                                                              node_index n) {
	static constexpr auto kBeforeCmd = static_cast<size_t>(zsh_opt::row("debugbeforecmd"));
	if ((_state.signals().debug_trap() & signal_state::kDebugNode) != 0)
		return run_operand_debugged(t, n);
	// Not inside a trap, this one's or any other.
	if (_debug_running || _state.trap_entry_status().has_value())
		return run_node(t, n);
	if (_state.zsh_option_on(kBeforeCmd)) {
		// The trap reads the command's line, as zsh's does.
		_state.set_command_origin(t, t.span_of(t[n]).offset);
		tl::string text;
		syntax::deparse_command(text, t, n);
		if (run_debug_trap(text.view(), /*before=*/true))
			return _state.last_status();
		return run_node(t, n);
	}
	const int status = run_node(t, n);
	// Run here for a command that set it again, not again by run_pending_traps.
	(void)_state.signals().take_debug_set();
	// The command may have taken the trap away, or ended the list.
	if ((_state.signals().debug_trap() & signal_state::kDebugList) == 0 || _exit_requested ||
	    _flow != control_flow::normal)
		return status;
	_state.set_last_status(status);
	if (run_debug_trap({}, /*before=*/false))
		return _state.last_status();
	return status;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::debug_after_set() {
	static constexpr auto kBeforeCmd = static_cast<size_t>(zsh_opt::row("debugbeforecmd"));
	if ((_state.signals().debug_trap() & signal_state::kDebugList) == 0 ||
	    _state.zsh_option_on(kBeforeCmd) || _debug_running ||
	    _state.trap_entry_status().has_value() || _exit_requested ||
	    _flow != control_flow::normal)
		return;
	(void)run_debug_trap({}, /*before=*/false);
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::debug_before_node(const tree& t,
                                                                          node_index n) {
	if (_debug_quiet != 0 || _debug_running)
		return false;
	const node& self = t[n];
	switch (self.kind) {
		case node_kind::simple_command:
		case node_kind::case_clause:
		case node_kind::conditional:
		case node_kind::arith_command:
			break;
		// A `for` runs it per iteration (run_for), and `select` once here.
		case node_kind::for_loop:
			if ((self.aux & syntax::for_select) == 0)
				return false;
			break;
		default:
			return false;
	}
	tl::string text;
	bash_command_text(text, t, n);
	return run_debug_trap(text.view(), /*before=*/true);
}

[[gnu::cold, gnu::noinline]] uint8_t tree_walking_executor::hide_call_traps(uint8_t set,
                                                                           uint8_t kept) {
	kept |= _state.signals().inherited_call_traps();
	const auto hidden = static_cast<uint8_t>(set & ~(kept & ~signal_state::kCallArguments));
	for (const uint8_t bit :
	     {signal_state::kCallDebug, signal_state::kCallErr, signal_state::kCallReturn})
		if ((hidden & bit) != 0) {
			_hidden_traps.emplace_back();
			_state.hide_trap(signal_state::call_trap_condition(bit), _hidden_traps.back());
		}
	if ((set & kept & signal_state::kCallDebug) == 0)
		return hidden;
	// A stage of a pipeline, asked about already: its body is not.
	_outer_quiet.push_back(std::exchange(_debug_quiet, 0));
	return hidden | kDebugInBody;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::unhide_call_traps(uint8_t hidden) {
	if ((hidden & kDebugInBody) != 0) {
		_debug_quiet = _outer_quiet.back();
		_outer_quiet.pop_back();
	}
	if ((hidden & signal_state::kCallArguments) != 0)
		_state.pop_call_arguments();
	for (const uint8_t bit :
	     {signal_state::kCallReturn, signal_state::kCallErr, signal_state::kCallDebug})
		if ((hidden & bit) != 0) {
			_state.unhide_trap(signal_state::call_trap_condition(bit), _hidden_traps.back());
			_hidden_traps.pop_back();
		}
}

// bash's RETURN (#469): after the body of a function or a dot script, before
// the caller's traps are back. `$?` is the call's before it and after it.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::run_return_trap(int& status) {
	if (_return_running || _exit_requested || _aborting || _flow == control_flow::interrupted)
		return;
	const tl::string command{_state.signals().trap_command(kReturnTrap)};
	const control_flow flow = std::exchange(_flow, control_flow::normal);
	const std::optional<int> outer = _state.trap_entry_status();
	const uint8_t tested = _status_tested;
	// `return 3` leaves `$?` to the trap as the command before it did.
	const int seen = flow == control_flow::return_from ? _state.status_before_return() : status;
	_state.set_last_status(seen);
	_state.set_trap_entry_status(seen);
	tl::string last;
	_state.running_command(last);
	_return_running = true;
	{
		const command_pin_guard pinned{_state, &last};
		const lineno_pin_guard line{_state, true};
		(void)run_trap_action(kReturnTrap, false, command);
	}
	_return_running = false;
	_state.set_trap_entry_status(outer);
	_status_tested = tested;
	if (_exit_requested || _flow == control_flow::interrupted) {
		status = _state.last_status();
		return;
	}
	if (_flow == control_flow::return_from)
		status = _state.last_status();
	_flow = flow;
	_state.set_last_status(status);
}

// `set -T`: DEBUG once more before the body, with the call as the command.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::debug_before_body(const tree& t,
                                                                          node_index body) {
	if (_debug_quiet != 0 || _debug_running)
		return false;
	tl::string call;
	_state.running_command(call);
	_state.set_command_origin(t, t.span_of(t[body]).offset);
	return run_debug_trap(call.view(), /*before=*/true);
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_operand_debugged(const tree& t,
                                                                            node_index n) {
	// Where run_node will say the shell is, so the trap reads the line.
	_state.set_command_origin(t, t.span_of(t[n]).offset);
	if (debug_before_node(t, n))
		return _state.last_status();
	return run_node(t, n);
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::debug_before_text(std::string_view text) {
	return _debug_quiet == 0 && !_debug_running && run_debug_trap(text, /*before=*/true);
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::debug_before_iteration(const tree& t,
                                                                               node_index n) {
	if (_debug_quiet != 0 || _debug_running)
		return false;
	// The loop's own line, not the one its last body left.
	_state.set_command_origin(t, t.span_of(t[n]).offset);
	tl::string text;
	bash_command_text(text, t, n);
	return run_debug_trap(text.view(), /*before=*/true);
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::debug_before_fork(const tree& t,
                                                                          node_index n) {
	const node& self = t[n];
	if (self.kind != node_kind::pipeline)
		return debug_before_node(t, n);
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index stage = t.child_of(self, i);
		_state.set_command_origin(t, t.span_of(t[stage]).offset);
		if (debug_before_node(t, stage))
			return true;
	}
	return false;
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_pipeline_debugged(const tree& t,
                                                                             node_index n,
                                                                             bool background) {
	if (debug_before_fork(t, n))
		return _state.last_status();
	++_debug_quiet;
	const int status = run_pipeline(t, n, background);
	--_debug_quiet;
	return status;
}

// bash puts PIPESTATUS back after a trap; zsh only after a TRAPNAL function
// (doshfunc's noreturnval), not after a trap string (#421). Out of the line
// run_pending_traps runs per command, with the snapshot's frame.
[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_trap_action(int signo, bool function,
                                                                       const tl::string& command) {
	if (!function && _state.statuses_style() != shell_state::status_style::bash) {
		const lineno_pin_guard line{_state, _state.like_zsh()};
		const call_frame_guard frame{_state, shell_state::call_frame::kind::trap};
		return run_source(command);
	}
	const shell_state::status_hold statuses{_state};
	return function ? call_trap_function(signo) : run_source(command);
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::call_trap_function(int signo) {
	const tl::string name = _state.trap_function_name(signo);
	char digits[16];
	const auto end = std::to_chars(digits, digits + sizeof digits, signo).ptr;
	const std::string_view arg{digits, static_cast<size_t>(end - digits)};
	// Only a `return` gives a TRAPxxx a status; what its last command left is
	// none, so `TRAPUSR1() { [[ -n $x ]] && f }` interrupts nothing.
	const int outer = std::exchange(_returned_depth, -1);
	const int status = call_hook_function(name.view(), std::span<const std::string_view>{&arg, 1});
	const bool returned = _returned_depth == _function_depth;
	_trap_interrupts = returned ? status : 0;
	if (signo != kExitTrap)
		_returned_depth = outer;
	return _exit_requested || returned ? status : 0;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::run_function_exit_trap(int& status) {
	shell_state::taken_exit_trap taken;
	if (!_state.take_function_exit_trap(taken))
		return;
	// `exit` runs it on the way out of each call; errexit runs only the one of
	// the call it fired in, as zsh's does. A lazy fork's abandoned body runs
	// none: its child does (#331 phase 4).
	const int ended = _state.signals().ended_by();
	if (_layer_forked || (ended == 0 && _exit_requested && !_exit_called &&
	                      _errexit_depth != _function_depth + 1)) {
		if (taken.function && taken.definition.last_reference())
			_state.forget_source(taken.definition.tree->source());
		return;
	}
	const bool exiting = std::exchange(_exit_requested, false);
	const std::optional<int> outer = _state.trap_entry_status();
	// zsh leaves from where the hang-up finds it: this trap is the shell's.
	if (ended != 0) [[unlikely]] {
		(void)signal_state::hold_end();
		_exit_trap_ran = true;
		status = 1;
	}
	_state.set_last_status(status);
	_state.set_trap_entry_status(status);
	int in_trap = 0;
	bool returned = false;
	if (taken.function) {
		_returned_depth = -1;
		tl::arena_array<char*> argv{_pool, 3};
		char name[] = "TRAPEXIT";
		char zero[] = "0";
		argv.push(name);
		argv.push(zero);
		argv.push(nullptr);
		const shell_state::command_origin caller = _state.command_origin_now();
		(void)try_run_function(*taken.definition.tree, argv, in_trap, &taken.definition);
		returned = _returned_depth == _function_depth;
		// The table let go of TRAPEXIT when it was taken, so its body goes with
		// `taken`, and nothing may point into it after (#234).
		if (taken.definition.last_reference()) {
			_state.forget_source(taken.definition.tree->source());
			_state.restore_command_origin(caller);
		}
	} else {
		const lineno_pin_guard line{_state, _state.like_zsh()};
		const call_frame_guard frame{_state, shell_state::call_frame::kind::trap};
		in_trap = run_source(taken.command);
	}
	_state.set_trap_entry_status(outer);
	if (_exit_requested)
		status = in_trap;
	else if (_flow == control_flow::return_from)
		status = _state.last_status();
	else
		_state.set_last_status(returned && in_trap != 0 ? status = in_trap : status);
	_exit_requested = _exit_requested || exiting;
	if (ended != 0) [[unlikely]]
		_state.signals().resume_end(ended);
	// And, as any TRAPxxx's, it is an interrupt.
	if (returned && in_trap != 0 && !_exit_requested && _flow == control_flow::normal) {
		if (_state.interactive())
			abandon_line(in_trap);
		else
			_exit_requested = true;
	}
}

// zsh's printexitvalue, for the commands a shell reads from its standard
// input outside every function and subshell. PARTIAL: zsh says it of every
// pipeline, `false` in `false || true` too; this, of each command of a list.
// Then errreturn: an implicit `return` - which outside every function ends a
// script as errexit would, and leaves a prompt alone. True to end the list.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::zsh_command_failed(int status) {
	if (_state.opts().on(zsh_opt::opt::printexitvalue) && _function_depth == 0 &&
	    _state.reads_commands_from_stdin() && !_state.in_subshell())
		std::fprintf(stderr, "zsh: exit %d\n", status);
	if (!errreturn_fires(status))
		return false;
	if (_function_depth > 0) {
		_flow = control_flow::return_from;
		return true;
	}
	if (!_state.interactive()) {
		_exit_requested = true;
		return true;
	}
	return false;
}

// Runs any traps whose signals have arrived.
//
// This is the safe half of signal handling: the installed handler only sets a
// flag, and the body runs HERE, between commands, where allocating and forking
// are legal. POSIX requires the same timing, so the safety constraint and the
// specification agree.
void tree_walking_executor::run_pending_traps() {
	if (!_state.signals().any_pending())
		return;  // the common case, kept cheap
	if (tl::memory_limit::passed()) [[unlikely]]
		memory_limit_passed();
	if (g_stage_news != 0 || _stage_look_owed) [[unlikely]] {
		const control_flow before = _flow;
		look_at_stages();
		if (_flow != before)
			return;  // the stage is over, and the rest is for the next boundary
	}
	// zsh's DEBUG after the command that set it (#428): see take_debug_set.
	if (_state.signals().take_debug_set()) [[unlikely]]
		debug_after_set();

	int own_status = std::exchange(_status_of_read, -1);
	if (_state.signals().take_in_builtin()) [[unlikely]]
		own_status = _state.last_status();
	int signo = 0;
	int interrupted_by = 0;
	// Signals whose OWN trap body is running further up this stack. See below.
	std::bitset<kMaxSignal> deferred;
	while (_state.signals().take_pending(signo)) {
		// A hang-up (#460): a layered body ends, and so does the shell after it.
		// So does a signal under an EXIT trap (#536).
		if (signo == hung_up_by()) [[unlikely]] {
			end_by_signal(signo);
			if (_state.layer_depth() != 0)
				deferred.set(static_cast<size_t>(signo));
			continue;
		}
		// ISSUE #52. SIGINT with no trap, in an interactive shell. Recorded and acted
		// on AFTER the loop rather than here, so a trap on some other pending signal
		// still gets to run its body instead of unwinding out of it on the first
		// command.
		// A KEYBOARD INTERRUPT INSIDE A LAYER (#331 phase 3). A forked body
		// was in the terminal's group too, got the same SIGINT and died of it,
		// and the shell then acted on its own copy. So the layered body ends
		// here as that child did, with 130, through the boundary that stops an
		// `exit` (leave_layer), and the signal stays pending: at the outermost
		// boundary the shell's own INT trap takes it, or the interactive
		// default abandons the line. Ahead of the test below, which reads the
		// layer's trap table - reset, as a child's is - and would abandon the
		// line where the shell's trap should have run.
		// Not after the body's last command was spawned in the child's place
		// (spawn_in_layer): the forked child had become that command, so the
		// shell's copy is all there is, and the status is the command's.
		// Nor when a lazily forked child outlived it (#331 phase 6): the
		// SIGINT was sent to this shell, not to the group - see
		// fork_out_of_layer - so it waits for the boundary like any other.
		if (signo == SIGINT && _state.layer_depth() != 0) [[unlikely]] {
			deferred.set(static_cast<size_t>(signo));
			if (!_last_command_spawned && !_sigint_sent_to_shell) {
				_exit_requested = true;
				_state.set_last_status(128 + SIGINT);
			}
			continue;
		}
		if (signo == SIGINT)
			_sigint_sent_to_shell = false;
		if (signo == SIGINT && _state.signals().interrupt_ends_shell()) [[unlikely]] {
			// Not one that every program the shell waited for has survived.
			const interrupt_seen seen = std::exchange(_interrupt_seen, interrupt_seen::no);
			if (seen == interrupt_seen::survived) {
				_status_at_end.reset();
				continue;
			}
			_state.signals().end_by_interrupt();
			end_by_signal(signo);
			continue;
		}
		if (_state.signals().interrupts_command(signo)) {
			interrupted_by = signo;
			continue;
		}
		// A signal arriving inside a layer was sent to the PARENT - a child
		// would have had its own pid - so the parent's trap takes it, after the
		// boundary (#331; ksh93u+m's I19/I20). It stays pending until then.
		if (_state.layer_depth() != 0) [[unlikely]] {
			deferred.set(static_cast<size_t>(signo));
			continue;
		}
		if (_state.signals().disposition_of(signo) != disposition::handler)
			continue;
		const bool function = _state.signals().is_function_trap(signo);
		const tl::string command{_state.signals().trap_command(signo)};
		if (command.empty() && !function)
			continue;
		// A TRAP DOES NOT INTERRUPT ITSELF. A signal that arrives while its own trap
		// body runs waits until that body is done, and then the body runs again -
		// from the loop it was taken in, not from inside itself. Running it at the
		// body's next command boundary nested one body per delivery, so `trap 'kill
		// -USR1 $$' USR1; kill -USR1 $$` recursed until SIGSEGV; zsh and bash run it
		// in sequence instead (bash: `n=5` from a trap that re-raises until n is 5),
		// which is what a blocked signal does in C. Left pending for the caller.
		if (_trap_running[static_cast<size_t>(signo)]) {
			if (signo == SIGCHLD && _state.like_zsh() && drop_news_in_trap())
				continue;
			deferred.set(static_cast<size_t>(signo));
			continue;
		}
		const emulation shell = _state.current_emulation().shell;
		uint32_t runs = 1;
		// In sh for `wait`, which is to find no news in what this trap has told.
		if (signo == SIGCHLD)
			poll_jobs(own_jobs());
		if (signo == SIGCHLD && shell != emulation::sh) {
			if (shell == emulation::bash) {
				reap_disowned();
				if (int ended = 0;
				    _process_sub_bang != 0 && reap(_process_sub_bang, WNOHANG, &ended) > 0)
					jobs_to_add_to().remember(std::exchange(_process_sub_bang, 0),
					                          status_from_wait(ended));
			}
			runs = std::exchange(_trap_news, 0);
			if (runs == 0)
				continue;
		}
		// The status around a trap is preserved: a trap must not clobber `$?` for
		// the command that follows it.
		const int saved = _state.last_status();
		// The status the trap action was ENTERED with, which is what `exit` and
		// `return` with no operand report from inside it. See shell_state.
		const std::optional<int> outer = _state.trap_entry_status();
		_state.set_trap_entry_status(saved);
		_trap_running.set(static_cast<size_t>(signo));
		// A shell already on its way out - dash's `: <fifo` that a signal ended -
		// runs the whole body, and leaves with the status it had.
		const bool leaving = std::exchange(_exit_requested, false);
		tl::string last;
		const bool bash = shell == emulation::bash;
		if (bash)
			_state.running_command(last);
		const command_pin_guard pinned{_state, bash ? &last : nullptr};
		int in_trap = 0;
		for (;;) {
			if (signo == SIGCHLD)
				_trap_waited = false;
			{
				// A condition the signal came in is none of the action's, so errexit
				// holds in it (#536). In zsh the action is a part of the condition.
				const uint32_t tested = std::exchange(
					_errexit_suppressed, _state.like_zsh() ? _errexit_suppressed : 0);
				in_trap = run_trap_action(signo, function, command);
				_errexit_suppressed = tested;
			}
			if (signo == SIGCHLD && _state.like_zsh() && drop_news_in_trap())
				break;
			if (--runs == 0 || _exit_requested || _flow != control_flow::normal ||
			    (function && _trap_interrupts != 0))
				break;
			if (!bash) {
				if (_state.signals().disposition_of(signo) != disposition::handler)
					break;
				_state.set_last_status(saved);
			}
		}
		_trap_running.reset(static_cast<size_t>(signo));
		// The programs a CHLD trap ran are no reason to run it again: it would
		// never end. What ended while it ran none is.
		if (signo == SIGCHLD) {
			if (bash)
				_trap_news = 0;
			else if (_trap_waited)
				_state.signals().discard_pending(SIGCHLD);
		}
		_state.set_trap_entry_status(outer);
		// zsh: a TRAPxxx that returns non-zero is an interrupt.
		if (function && _trap_interrupts != 0 && !_exit_requested && _flow == control_flow::normal) {
			if (_state.interactive()) {
				abandon_line(saved);
				_interrupter = -signo;
			} else {
				_exit_requested = true;
				// Run inside a builtin, whose status comes after it (#535).
				if (own_status >= 0 && signo != SIGINT)
					in_trap = own_status;
			}
		}
		// An `exit` in the trap BODY decides the shell's status, and lesh threw that
		// status away: `trap '(exit 2); exit 3' INT; kill -INT $$` exited 0, the
		// status of the `kill` the trap interrupted (exit-p.tst:83). Only when the
		// body exited - otherwise the status around the trap is preserved, which is
		// what makes `trap '(exit 2)' EXIT; (exit 1); exit` still exit 1.
		// So does a `return` in it, but not a function's in zsh.
		if (_flow == control_flow::return_from)
			_trap_returned = in_trap;
		if (_exit_requested || (_flow == control_flow::return_from &&
		                        (!_state.like_zsh() || at_the_top()))) {
			_state.set_last_status(in_trap);
		} else {
			_state.set_last_status(saved);
			_exit_requested = leaving;
		}
	}
	// Put back AFTER the loop: noted inside it, take_pending would hand the same
	// signal straight back and this would spin.
	if (deferred.any())
		for (int s = 1; s < kMaxSignal; ++s)
			if (deferred.test(static_cast<size_t>(s)))
				_state.signals().defer_pending(s);
	if (_stage_stop_owed) [[unlikely]]
		pay_owed_stop();
	if (interrupted_by == 0)
		return;

	// POSIX XCU 2.11 has an interactive shell CATCH SIGINT, and catching it means
	// ABANDONING the command being run and going back to reading input - not merely
	// surviving. The difference is visible: an interrupted `while :; do :; done` has
	// to stop, and a shell that only stayed alive would spin in it forever. bash
	// abandons the loop and prints the command after it; dash dies instead, which is
	// why dash fails these cases too.
	//
	// "Back to reading input" is run_input's loop, which is where a prompt would be
	// written when there is a terminal to write it to (Phase 4) and which already
	// reads one complete command at a time. So the unwind stops there and the next
	// command runs, whether it comes from a terminal or from the script on stdin.
	_flow = control_flow::interrupted;
	_interrupter = interrupted_by;
	// `$?` afterwards. zsh reports 130 and dash exits 130; bash reports 1 and is the
	// odd one out. Nothing in the conformance suite asserts it - every case runs
	// `echo ok` next - so the two shells that agree win.
	_state.set_last_status(128 + interrupted_by);
}

// A trapped signal while `read` or `select` waits for input: the trap runs at
// once and the wait goes on, as in zsh and bash. What its body may do to the
// command, measured:
//
//   exit, or an error that ends the shell    the command goes with it;
//   return                 zsh: read is over with what it has, status 1; at
//                          the top the script ends with `return`'s.
//                          bash: with nothing assigned, and `return`'s status;
//   break, continue        zsh: the same as `return`. bash: the wait goes on,
//                          and the loop hears of it afterwards (end_wait).
shell_state::trap_in_wait tree_walking_executor::run_traps_in_wait() {
	_status_of_read = 1;
	return run_traps_and_wait_on();
}

shell_state::trap_in_wait tree_walking_executor::run_traps_and_wait_on() {
	using trap_in_wait = shell_state::trap_in_wait;
	if (tl::memory_limit::passed()) [[unlikely]] {
		memory_limit_passed("input: ");
		return trap_in_wait::leaves;  // nothing is assigned
	}
	run_pending_traps();
	if (_exit_requested)
		return trap_in_wait::leaves;
	if (_flow == control_flow::normal)
		return trap_in_wait::goes_on;
	if (_flow == control_flow::interrupted)
		return trap_in_wait::leaves;
	if (_state.like_zsh())
		return _flow == control_flow::return_from && at_the_top() ? trap_in_wait::leaves
		                                                          : trap_in_wait::ends;
	if (_flow == control_flow::return_from)
		return trap_in_wait::leaves;
	_held_flow = std::exchange(_flow, control_flow::normal);
	_held_level = _flow_level;
	return trap_in_wait::goes_on;
}

void tree_walking_executor::end_wait() {
	if (_held_flow == control_flow::normal)
		return;
	const control_flow held = std::exchange(_held_flow, control_flow::normal);
	if (_flow == control_flow::normal && !_exit_requested) {
		_flow = held;
		_flow_level = _held_level;
	}
}

// Runs the EXIT trap, once, on the way out. True when the BODY itself exited, in
// which case `status` is the status the shell must exit with.
bool tree_walking_executor::run_exit_trap(int& status) {
	// One that cut off an expansion, whose failure is what ends the shell here.
	if (signal_state& sigs = _state.signals(); sigs.interrupt_ends_shell() && !in_layer() &&
	    sigs.pending(SIGINT) && _interrupt_seen == interrupt_seen::died) [[unlikely]] {
		note_status_at_end();
		sigs.end_by_interrupt();
	}
	if (_state.signals().ended_by() == 0 || !in_layer()) [[likely]] {
		const bool exited = _state.signals().ended_by() == 0 && run_exit_action(status);
		// Or one that came in the action.
		return _state.signals().ended_by() == 0 || in_layer() ? exited : leave_by_signal(status);
	}
	const int signo = signal_state::hold_end();
	const bool exited = run_exit_action(status);
	_state.signals().resume_end(signo);
	return exited;
}

// A signal under an EXIT trap ends the shell, or a body it runs in a layer.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::end_by_signal(int signo) {
	note_status_at_end();
	_exit_requested = true;
	const bool script = _state.signals().ended_by() != 0;
	_state.set_last_status(!script || _state.layer_depth() != 0 ? 128 + signo
	                       : _state.like_zsh()                  ? 1
	                                                            : *_status_at_end);
}

// `$?` in bash's EXIT trap is the last status before the command that was cut off.
void tree_walking_executor::note_status_at_end() noexcept {
	if (!_status_at_end)
		_status_at_end = _state.last_status();
}

// The EXIT trap runs with every signal at its default again, and then bash dies of the
// one that came, whatever `exit` says there; zsh exits with 1, or as the trap says.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::leave_by_signal(int& status) {
	const int signo = _state.signals().ended_by();
	const bool zsh = _state.like_zsh();
	_state.signals().take_end();
	_state.set_last_status(zsh ? 1 : _status_at_end.value_or(_state.last_status()));
	if (!run_exit_action(status))
		status = 1;
	if (zsh)
		return true;
	std::fflush(nullptr);
	die_of(signo);
}

bool tree_walking_executor::run_exit_action(int& status) {
	if (_exit_trap_ran)
		return false;
	_exit_trap_ran = true;
	// zsh's abort skips it, except in a shell that reads a file or standard
	// input, whose loop has the abort behind it by now (#319).
	if (_skips_exit_trap || (_aborting && _state.like_zsh() &&
	                         (_state.in_subshell() || _state.is_command_string()))) [[unlikely]]
		return false;
	if (_state.signals().disposition_of(kExitTrap) != disposition::handler)
		return false;
	const bool function = _state.signals().is_function_trap(kExitTrap);
	const tl::string command{_state.signals().trap_command(kExitTrap)};
	if (command.empty() && !function)
		return false;

	// The shell is ALREADY on its way out when this runs after an `exit`, and
	// run_source stops at the first command whenever `_exit_requested` stands - so
	// `trap 'echo A; echo B' EXIT; exit 1` printed A and not B. The EXIT trap is
	// where a script's cleanup lives; running one command of it is worse than
	// running none, because the half that did not run is the half that removes the
	// temporary files.
	const bool already_exiting = _exit_requested;
	_exit_requested = false;
	// Nor is the trap body inside the abort that may have brought the shell
	// here: an `eval` in it must not take that abort for its own.
	const bool aborting = std::exchange(_aborting, false);
	// The trap action's entry status, for an `exit` with no operand inside it:
	// `trap exit EXIT; (exit 2); exit` exits 2 (exit-p.tst).
	const std::optional<int> outer = _state.trap_entry_status();
	_state.set_trap_entry_status(_state.last_status());
	_returned_depth = -1;
	const int in_trap = [&] {
		const lineno_pin_guard line{_state, _state.like_zsh()};
		const command_pin_guard last{_state, _exit_command.empty() ? nullptr : &_exit_command};
		return function ? call_trap_function(kExitTrap) : run_source(command);
	}();
	_state.set_trap_entry_status(outer);
	const bool exited_here = _exit_requested;
	_exit_requested = already_exiting || exited_here;
	_aborting = aborting || _aborting;
	// zsh takes the status of a `return` too: a string's anywhere, a TRAPEXIT's
	// in a subshell and under -c, unless `exit` or `${x?}` gave one (#482).
	const bool returned = function ? _returned_depth == _function_depth && !_exit_called &&
	                                     !(already_exiting && _no_match) &&
	                                     (_state.in_subshell() || _state.is_command_string() ||
	                                      in_layer())
	                               : _flow == control_flow::return_from;
	if (!exited_here && !(returned && in_trap > 0 && _state.like_zsh()))
		return false;
	// `trap 'exit 7' EXIT; exit 1` exits 7: an `exit` in the trap REPLACES the
	// status the shell was leaving with (exit-p.tst:50 and :55). A body that merely
	// ran commands does not - which is the distinction this return value carries,
	// and why it is not simply "the status run_source reported".
	_state.set_last_status(in_trap);
	status = in_trap;
	return true;
}

#if defined(__clang__)
#define LESH_TAIL [[clang::musttail]]
#else
#define LESH_TAIL
#endif

void tree_walking_executor::empty_last_argument() {
	std::ignore = _state.set("_", "");
}

// One kind of command, and its status in $pipestatus after it.
template <auto Body, bool Construct>
int tree_walking_executor::run_noted(const tree& t, node_index n) {
	// zsh's short forms nest with no list between them: `repeat 1 repeat 1 f`.
	using self = tree_walking_executor;
	if constexpr (Body != &self::run_simple_command) {
		if (stack_room::low()) [[unlikely]]
			return out_of_stack();
		// `$_` is empty in a compound command and after it, until a command in it has a
		// word (#471). bash leaves it.
		if constexpr (Body != &self::run_arith_command && Body != &self::run_conditional &&
		              Body != &self::run_function_definition)
			if (_keeps_last_argument && _state.like_zsh()) [[unlikely]]
				empty_last_argument();
	}
	const int status = (this->*Body)(t, n);
	return noted(t, n, Construct ? construct_status(status) : status);
}

int tree_walking_executor::run_node(const tree& t, node_index n) {
	// Cleared on the way IN so that whatever runs deepest decides. Only a
	// short-circuited and-or list and a `!` pipeline set it, on the way out.
	_status_tested = false;
	// WHERE THE SHELL IS, for `$LINENO` and for every runtime diagnostic (#76).
	//
	// Set on the way IN and never restored, so the innermost command that started
	// wins: `while ...; do echo $LINENO; done` reports the body's line, not the
	// loop's, because the body ran later. That is what POSIX asks for - the line of
	// the command CURRENTLY executing - and it is also why this is here rather than
	// in run_simple_command: a compound command that fails in its own machinery,
	// before any simple command inside it runs, still has a line to name.
	//
	// Two stores. The line itself is a scan, and it happens only when something
	// asks - see shell_state::set_command_origin.
	_state.set_command_origin(t, t.span_of(t[n]).offset);
	// A TAIL CALL each, so this function has no frame of its own: the groups and
	// loops a command sits in are levels of the stack (#485), and each used to
	// pay for the largest command as well.
	using self = tree_walking_executor;
	switch (t[n].kind) {
		case node_kind::simple_command:
			if ((t[n].aux & syntax::kSimpleRedirectsFirst) != 0) [[unlikely]]
				LESH_TAIL return run_redirected_declaration(t, n);
			LESH_TAIL return run_noted<&self::run_simple_command>(t, n);
		case node_kind::pipeline:       LESH_TAIL return run_foreground_pipeline(t, n);
		case node_kind::negation:       LESH_TAIL return run_negation(t, n);
		case node_kind::and_or:         LESH_TAIL return run_and_or(t, n);
		case node_kind::compound_list:  LESH_TAIL return run_compound_list(t, n);
		case node_kind::if_clause:      LESH_TAIL return run_noted<&self::run_if>(t, n);
		case node_kind::while_loop:     LESH_TAIL return run_noted<&self::run_while>(t, n);
		case node_kind::until_loop:     LESH_TAIL return run_noted<&self::run_until>(t, n);
		case node_kind::for_loop:       LESH_TAIL return run_noted<&self::run_for>(t, n);
		case node_kind::arith_command:  LESH_TAIL return run_noted<&self::run_arith_command>(t, n);
		case node_kind::for_arith:      LESH_TAIL return run_noted<&self::run_for_arith>(t, n);
		case node_kind::repeat_loop:    LESH_TAIL return run_noted<&self::run_repeat>(t, n);
		case node_kind::try_always:     LESH_TAIL return run_noted<&self::run_try_always>(t, n);
		case node_kind::case_clause:    LESH_TAIL return run_noted<&self::run_case, true>(t, n);
		case node_kind::conditional:    LESH_TAIL return run_noted<&self::run_conditional, true>(t, n);
		case node_kind::brace_group:    LESH_TAIL return run_noted<&self::run_brace_group>(t, n);
		case node_kind::subshell:       LESH_TAIL return run_noted<&self::run_subshell>(t, n);
		case node_kind::function_definition:
			LESH_TAIL return run_noted<&self::run_function_definition>(t, n);
		case node_kind::async_list:     LESH_TAIL return run_async(t, n);
		case node_kind::timed_pipeline: LESH_TAIL return run_noted<&self::run_timed>(t, n);
		case node_kind::coproc:         LESH_TAIL return run_coproc(t, n);
		case node_kind::error:          LESH_TAIL return run_error_node(t, n);
		default:
			return 0;
	}
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_error_node(const tree& t, node_index n) {
	report("syntax error near '%.*s'",
	       static_cast<int>(t.text_of(t[n]).size()), t.text_of(t[n]).data());
	return 2;
}

int tree_walking_executor::run_brace_group(const tree& t, node_index n) {
	// A brace group may carry redirections when it was produced by
	// attach_trailing_redirects for `if ...; fi > file`. Applying them here
	// covers both the written `{ ...; } > file` and the synthesised case.
	//
	// WITHOUT ONE THERE IS NOTHING TO FLUSH FOR (#324): the flushes keep
	// bytes on the fd they were written for, and no fd changes here. Every
	// command inside flushes what it wrote itself.
	if ((t[n].flags & syntax::redirected) == 0)
		return run_node(t, t.child_of(t[n], 0));
	// `done < <(cmd)` (#400): finished once the body is over.
	const process_sub_scope process_subs{*this};
	tl::arena_array<saved_fd> saved{_pool, 4};
	flush_command_streams();
	if (!apply_redirections(t, n, &saved)) {
		restore_fds(saved);
		// POSIX: a redirection error on a COMPOUND command does not exit a
		// non-interactive shell, unlike one on a special builtin.
		return redirection_error_status();
	}
	// run_node, not run_compound_list: a written brace group's child IS a
	// compound_list, but a synthesised one wraps whatever construct carried
	// the redirection. Calling run_compound_list directly iterated a for
	// loop's WORDS as if they were commands.
	const int status = run_node(t, t.child_of(t[n], 0));
	flush_command_streams();
	restore_fds(saved);
	return status;
}

// `! pipeline`. POSIX: status zero becomes one, anything non-zero becomes zero.
//
// `set -e` never fires on the negated pipeline itself - its status is being tested,
// which is the whole point of writing `!`.
int tree_walking_executor::run_negation(const tree& t, node_index n) {
	if (stack_room::low()) [[unlikely]]
		return out_of_stack();
	if (t[n].children_count == 0)
		return 1;  // `!` with nothing after it inverts the status of nothing
	int inner = 0;
	{
		const errexit_suppression quiet{*this};
		inner = run_operand(t, t.child_of(t[n], 0));
	}
	// `! exit 3` leaves with 3, in every shell; so does a shell that a limit ends.
	if (_exit_requested) [[unlikely]]
		return inner;
	_status_tested = true;  // POSIX exempts a `!` pipeline from `set -e`
	const int status = inner == 0 ? 1 : 0;
	if (_state.statuses_style() != shell_state::status_style::none)
		note_negation(t[t.child_of(t[n], 0)].kind, inner, status);
	return status;
}

// $pipestatus (#421): a pipeline recorded its stages, un-negated, in both
// shells. Of a lone command zsh records the status under the `!`, as it does
// a pipeline's; so does bash of a simple command and a `( )`, but of `(( ))`
// and `[[ ]]` the status after it, and of a compound command nothing (what
// ran inside it recorded).
[[gnu::noinline]] void tree_walking_executor::note_negation(node_kind kind, int inner,
                                                            int status) {
	if (_state.statuses_style() == shell_state::status_style::zsh) {
		if (kind != node_kind::pipeline)
			_state.record_status(inner);
	} else if (kind == node_kind::arith_command || kind == node_kind::conditional) {
		_state.record_status(status);
	} else if (kind == node_kind::simple_command || kind == node_kind::subshell) {
		_state.record_status(inner);
	}
}

int tree_walking_executor::run_and_or(const tree& t, node_index n) {
	// A LOOP UP THE LEFT SPINE, not recursion down it. The list is a left-deep
	// tree with a node per operator and the parser builds it in a loop, so its
	// length is no nesting and no depth limit bounds it: recursing overflowed the
	// main stack at ~4,650 operators under ASan (#272 follow-up).
	tl::arena_array<node_index> spine{_pool, 16};
	node_index leftmost = n;
	while (t[leftmost].kind == node_kind::and_or) {
		LESH_ASSERT(t[leftmost].children_count == 2);
		spine.push(leftmost);
		leftmost = t.child_of(t[leftmost], 0);
	}

	// Every operand but the last is TESTED, so `set -e` must not fire on it. Only
	// the last command of an and-or list can exit the shell.
	int status = 0;
	{
		const errexit_suppression quiet{*this};
		status = run_operand(t, leftmost);
	}
	for (size_t i = spine.size(); i-- > 0;) {
		const node& self = t[spine[i]];
		_state.set_last_status(status);

		// A `break`, `continue`, `return` or `exit` in the LEFT operand unwinds PAST
		// the operator rather than being something the list gets to test: POSIX makes
		// the unwind immediate, so `break && echo x` never reaches the echo.
		//
		// Reading the status alone ran the right-hand side of every one of them,
		// because `break`, `continue` and a bare `return` all report 0 and 0 is
		// exactly what `&&` continues on - break-p.tst's 'breaking before &&',
		// continue-p.tst's 'continuing before &&' and return-p.tst's 'returning
		// before &&'. The `||` cases passed only because 0 is also what `||` stops on.
		//
		// `_status_tested` is deliberately left alone: this list did not short-circuit
		// on a STATUS, and the unwind reaches the enclosing construct before any
		// `set -e` test does.
		if (_flow != control_flow::normal || _exit_requested)
			return status;

		const bool is_and = t.token_at(self.aux).kind == syntax::token_kind::and_if;
		if (is_and ? (status != 0) : (status == 0)) {
			// Short-circuit: the list's LAST command never ran, so this status was
			// tested rather than acted on and `set -e` must not fire on it.
			_status_tested = true;
			continue;
		}

		// A TRAP RUNS BEFORE THE RIGHT SIDE (#533), which the left side's status has
		// let in already.
		if (_state.signals().any_pending()) [[unlikely]]
			if (!run_traps_in_list(status))
				return status;

		// The right operand of every operator but the outermost is a left operand
		// of the one above it.
		if (i == 0) {
			status = run_operand(t, t.child_of(self, 1));
		} else {
			const errexit_suppression quiet{*this};
			status = run_operand(t, t.child_of(self, 1));
		}
	}
	return status;
}

int tree_walking_executor::run_compound_list(const tree& t, node_index n) {
	// THE SAME LOOP THE TOP LEVEL READS THROUGH (#77). This carried a third copy of
	// it, and a copy drifts: it had no `set -n` test, so `{ eval "set -n"; echo
	// after; }` printed `after` where dash prints nothing, and it kept the status of
	// the command a signal interrupted where run_parsed re-reads the one the TRAP
	// BODY exited with - which lost the 5 from `trap "exit 5" USR1; { kill -USR1 $$;
	// }` in every compound body in the language. Only the first of the two was known;
	// the second came out of reading the loops side by side, which is exactly how #74
	// found the `run_pending_traps` gap that had cost fifteen signal files.
	//
	// Two arguments carry everything the two readers disagree about:
	//
	//   `nested` - an escaping `break`, `continue` or `return` TRAVELS OUT of a body
	//   to the construct that owns it, where the shell's own input consumes it and
	//   ends there. Sharing the loop is only possible because #74 had already made
	//   that row a parameter instead of a reason to write a second one.
	//
	//   0 - an EMPTY body answers zero, where run_parsed answers `$?`. The mirror of
	//   the empty-unit trap #74 hit from the other side. `case a in a) ;; esac` is
	//   the shape that reaches it: POSIX makes a case item's list the one compound
	//   list that may be empty, and require_list makes every other spelling of an
	//   empty body a syntax error. `(exit 9); case a in a) ;; esac` is 0 in dash, so
	//   inheriting `$?` here would report 9.
	return run_command_list(t, n, source_kind::nested, 0);
}

int tree_walking_executor::run_if(const tree& t, node_index n) {
	const node& self = t[n];
	const uint32_t pairs = self.aux;
	// The last thing a forked child runs (#307): so is the branch it takes.
	const bool last = is_claimed(t, n);

	for (uint32_t i = 0; i < pairs; ++i) {
		// POSIX: a condition's status is TESTED, so `set -e` must not fire anywhere
		// inside it - not on the last command of the condition list, and not on any
		// command nested within it. A depth counter covers the whole subtree.
		int cond = 0;
		{
			const errexit_suppression quiet{*this};
			cond = run_node(t, t.child_of(self, i * 2));
		}
		if (_flow != control_flow::normal || _exit_requested)
			return cond;
		if (cond == 0) {
			if (last)
				claim_last_command(t, t.child_of(self, i * 2 + 1), _claim_is_shells);
			return run_node(t, t.child_of(self, i * 2 + 1));
		}
	}

	// Whatever follows the (condition, body) pairs is the else branch.
	if (self.children_count > pairs * 2) {
		if (last)
			claim_last_command(t, t.child_of(self, pairs * 2), _claim_is_shells);
		return run_node(t, t.child_of(self, pairs * 2));
	}
	// POSIX: an if with no matching branch has status zero, not the condition's.
	return 0;
}

// True when a break or continue should stop this loop, decrementing the level so
// `break 2` passes through the inner loop and stops the outer one.
bool tree_walking_executor::consume_loop_flow(bool& should_break) {
	if (_flow == control_flow::break_loop || _flow == control_flow::continue_loop) {
		should_break = _flow == control_flow::break_loop;
		// The OUTERMOST loop of this process consumes the unwind whatever level is
		// left on it: POSIX says `break n` breaks the n-th enclosing loop or, when
		// there are fewer than n, the outermost one. Leaving the flow standing here
		// handed the commands AFTER the loop an unwind nothing would consume - which
		// is break-p.tst's 'breaking one more than actual nest level two', where the
		// echo between the two loops must not run and the shell must go on afterwards.
		if (--_flow_level <= 0 || _loop_depth <= 1) {
			_flow = control_flow::normal;
			return true;  // handled here
		}
		return true;  // still unwinding, but this loop stops either way
	}
	return false;
}

// zsh's error abort leaves a loop with 1, whatever failed in it.
int tree_walking_executor::left_loop(int status) const noexcept {
	return _aborting && _state.like_zsh() ? 1 : status;
}

// False when a trap ended more than itself; `status` is then what it left.
[[gnu::cold, gnu::noinline]] bool tree_walking_executor::run_traps_in_list(int& status) {
	{
		// In zsh the trap is a part of the left side, whose failures are tested.
		std::optional<errexit_suppression> quiet;
		if (_state.like_zsh())
			quiet.emplace(*this);
		run_round_traps(status);
	}
	return !_exit_requested && _flow == control_flow::normal;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::run_round_traps(int& status) {
	_state.set_last_status(status);
	run_pending_traps();
	if (_exit_requested || _flow != control_flow::normal)
		status = _state.last_status();
}

int tree_walking_executor::run_loop(const tree& t, node_index n, bool until) {
	const node& self = t[n];
	if (self.children_count < 2)
		return 0;

	// Raised for the CONDITION too, not only the body: `while break; do ...; done`
	// leaves the loop in dash, so the condition is inside it.
	const loop_scope inside{*this};
	int status = 0;
	for (;;) {
		// The CONDITION is tested, so `set -e` is suppressed there. The BODY is not:
		// `set -e; while true; do false; done` must exit the shell, and breaking out
		// of the body's list without exiting is what made it loop forever.
		int cond = 0;
		// The loop's status is its body's, and so is what `set -e` and ZERR make
		// of it: `false && true` as the last body does not fail the loop.
		const uint8_t body_tested = _status_tested;
		{
			const errexit_suppression quiet{*this};
			cond = run_node(t, t.child_of(self, 0));
		}
		if (_exit_requested)
			return left_loop(cond);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (consume_loop_flow(should_break))
				return status;
			// An interrupt is neither a break nor a continue, so consume_loop_flow
			// leaves it standing - and the loop must stop rather than test the
			// condition it never finished evaluating. Without this the body ran one
			// more time before the check after it noticed (#52).
			if (_flow == control_flow::interrupted)
				return status;
			// `while return 5`, or a `return` in a trap that ran there: the
			// function's status is the condition's.
			return cond;
		}
		const bool keep_going = until ? (cond != 0) : (cond == 0);
		if (!keep_going) {
			_status_tested = status != 0 ? body_tested : 0;
			break;
		}

		status = run_node(t, t.child_of(self, 1));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (consume_loop_flow(should_break)) {
				if (should_break || _flow != control_flow::normal)
					return status;
				continue;  // `continue`: next iteration
			}
			return status;  // `return` unwinds past the loop
		}
	}
	return status;
}

int tree_walking_executor::run_for(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 0;
	// `for f in <(ls)` (#400): its list's substitutions last the loop.
	const process_sub_scope process_subs{*this};

	const bool has_in = (self.aux & syntax::for_has_in) != 0;
	const uint32_t name_token = self.aux & syntax::for_name_mask;
	// Line continuations removed: `fo\<newline>r i\<newline>x in ...` names the
	// variable `ix`, and the raw text created one whose name held a backslash and a
	// newline, so the body saw nothing (quote-p.tst's `for in do done` case).
	// `var` is read on EVERY ITERATION of the loop below, so the owner is the whole
	// function rather than this statement (#226).
	tl::arena_blocks blocks{_pool};
	const std::string_view var =
		joined_text(t.text_of_token(t.token_at(name_token)), blocks);

	// bash finds out only here; the other presets' grammar refuses such a name.
	if (_state.current_emulation().shell == emulation::bash && !shell_name::is(var)) [[unlikely]] {
		report("`%.*s': not a valid identifier", static_cast<int>(var.size()), var.data());
		return 1;
	}

	// Every child but the last is a word to iterate; the last is the body.
	const uint32_t word_count = self.children_count - 1;
	// bash's `for` over a nameref gives it a new target each time (#469).
	const bool reference = _state.is_reference(var);
	// zsh's `for 1 in a b`.
	const bool numbered = is_positional_name(var);
	expander ex = make_expander();
	tl::arena_array<std::string_view> items{_pool, 8};

	if (!has_in) {
		// `for x do ...` iterates the POSITIONAL PARAMETERS. Without this the loop
		// found no words and its body never ran at all - which is silently doing
		// nothing, and it is the form yash's own test helpers use throughout, so it
		// made a third of the conformance suite produce no result.
		//
		// COPIED, not viewed: the list is fixed when the loop starts, and a body
		// that runs `set --` reuses the bytes the positional parameters were in
		// (#350 stage 3), so a view would read the new arguments - or, under the
		// vector this replaced, freed memory.
		for (size_t i = 1; i <= _state.positional_count(); ++i) {
			std::string_view arg;
			if (!_state.positional_at(i, arg))
				continue;
			char* const copy = blocks.take(arg.size() + 1, 1);
			if (!arg.empty())
				std::memcpy(copy, arg.data(), arg.size());
			copy[arg.size()] = '\0';
			items.push(std::string_view{copy, arg.size()});
		}
	} else {
		// `for f in <(ls); do cat $f; done`: the body's commands hold the fd
		// (#400). A tree without one never reads the pending list.
		if (t.has_process_subs()) [[unlikely]] {
			const size_t process_subs_mark = _process_subs.size();
			for (uint32_t i = 0; i < word_count; ++i)
				ex.expand_word(t, t.child_of(self, i), items);
			if (process_subs_since(process_subs_mark))
				inherit_process_subs(process_subs_mark);
		} else {
			for (uint32_t i = 0; i < word_count; ++i)
				ex.expand_word(t, t.child_of(self, i), items);
		}
		// The word list is the loop's whole input, so a fatal expansion here means
		// there is nothing to iterate and nothing to decide from. It was REPORTED
		// and then ignored: `sh -u -c 'for i in $nope; do echo x; done; echo reached'`
		// printed the diagnostic and then `reached`, where dash stops at 2 (#39).
		check_csh_null_glob(ex);
		if (expansion_failed(ex))
			return ex.zsh_error() ? 1 : kExpansionError;
	}

	if ((self.aux & (syntax::for_several_names | syntax::for_select)) != 0) [[unlikely]]
		return (self.aux & syntax::for_select) != 0
			? run_select(t, n, var, items)
			: run_for_several(t, n, name_token, items);

	// After the word list is expanded, not before: the words are evaluated once,
	// ahead of the first iteration, so a `break` in a command substitution there is
	// not inside this loop.
	const loop_scope inside{*this};
	const bool unusual = reference || numbered;
	int status = 0;
	for (const auto& item : items) {
		// bash's DEBUG trap, before each iteration (#428).
		if ((_state.signals().debug_trap() & signal_state::kDebugNode) != 0) [[unlikely]] {
			if (debug_before_iteration(t, n)) {
				if (_exit_requested || _flow != control_flow::normal)
					return _state.last_status();
				status = 0;
				continue;
			}
		}
		if (_state.opts().trace) [[unlikely]]
			trace_for(t, n, var, item);
		// A readonly loop variable stops the loop: dash exits the shell over
		// `readonly i; for i in 1 2; do echo $i; done`, because assigning the
		// variable is how the loop advances and POSIX makes the failure fatal.
		if (unusual) [[unlikely]] {
			if (!reference)
				(void)_state.assign_positional(var, item, false);
			else if (!_state.set_reference(var, item))
				return 1;
		} else if (!_state.set(var, item)) {
			shell_state::report_readonly({}, var);
			if (_state.current_emulation().shell == emulation::bash)
				return shell_state::take_integer_report() ? discard_to_top(1)
				                                          : posix_error(1);  // the line goes on
			return assignment_error();
		}
		status = run_node(t, t.child_of(self, word_count));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (consume_loop_flow(should_break)) {
				if (should_break || _flow != control_flow::normal)
					return status;
				continue;
			}
			return status;
		}
	}
	return status;
}

[[gnu::noinline]] uint32_t tree_walking_executor::last_function_name(const tree& t, uint32_t first) noexcept {
	uint32_t last = first;
	for (uint32_t i = first + 1; i < t.token_count(); ++i) {
		const token& w = t.token_at(i);
		if (w.kind != token_kind::word || (w.flags & syntax::flag_keyword) != 0)
			break;
		last = i;
	}
	return last;
}

[[gnu::noinline]] int tree_walking_executor::run_for_several(const tree& t, node_index n, uint32_t name_token,
                                           const tl::arena_array<std::string_view>& items) {
	const node& self = t[n];
	tl::arena_blocks blocks{_pool};
	tl::arena_array<std::string_view> names{_pool, 4};
	for (uint32_t i = name_token; i <= last_function_name(t, name_token); ++i)
		names.push(joined_text(t.text_of_token(t.token_at(i)), blocks));
	const loop_scope inside{*this};
	int status = 0;
	for (size_t at = 0; at < items.size(); at += names.size()) {
		for (size_t k = 0; k < names.size(); ++k) {
			const std::string_view value = at + k < items.size() ? items[at + k] : std::string_view{};
			if (_state.opts().trace) [[unlikely]]
				trace_for(t, n, names[k], value);
			if (is_positional_name(names[k])) {
				(void)_state.assign_positional(names[k], value, false);
			} else if (!_state.set(names[k], value)) {
				shell_state::report_readonly({}, names[k]);
				return assignment_error();
			}
		}
		status = run_node(t, t.child_of(self, self.children_count - 1));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (!consume_loop_flow(should_break) || should_break || _flow != control_flow::normal)
				return status;
		}
	}
	return status;
}

namespace {

// zsh's select menu (loop.c's selectlist): the items in columns down then
// across, each `N) item` padded to the column's width, on standard error.
void write_select_menu(const tl::arena_array<std::string_view>& items, size_t columns) {
	size_t longest = 0;
	for (const std::string_view item : items)
		longest = std::max(longest, item.size());
	++longest;
	for (size_t count = items.size(); count != 0; count /= 10)
		++longest;
	const size_t usable = columns > 1 ? columns - 1 : 1;
	size_t per_row = usable / (longest + 3);
	size_t width = 0;
	if (per_row == 0)
		per_row = 1;
	else
		width = usable / per_row;
	const size_t rows = (items.size() + per_row - 1) / per_row;
	tl::string out;
	for (size_t row = 0; row < rows; ++row) {
		for (size_t at = row; at < items.size(); at += rows) {
			char number[24];
			const int digits = std::snprintf(number, sizeof number, "%zu) ", at + 1);
			out.append(number, static_cast<size_t>(digits));
			out.append(items[at]);
			for (size_t used = items[at].size() + static_cast<size_t>(digits); used < width; ++used)
				out += ' ';
		}
		out += '\n';
	}
	std::fwrite(out.data(), 1, out.size(), stderr);
}

// One line of standard input, without its newline; `end` at end of input with
// nothing read. A byte at a time, so nothing past the line is taken from a
// pipe the body reads next, and a keyboard interrupt ends it as it ends `read`.
byte_read read_select_line(shell_state& state, tl::string& line) {
	line.clear();
	bool any = false;
	for (;;) {
		char c = 0;
		const byte_read got = read_byte(state, STDIN_FILENO, c);
		if (got != byte_read::byte)
			return got == byte_read::end && any ? byte_read::byte : got;
		any = true;
		if (c == '\n')
			return byte_read::byte;
		line += c;
	}
}

} // namespace

[[gnu::noinline]] int tree_walking_executor::run_select(const tree& t, node_index n, std::string_view var,
                                      const tl::arena_array<std::string_view>& items) {
	const node& self = t[n];
	if (items.empty())
		return 0;
	size_t columns = 80;
	std::string_view value;
	if (_state.lookup("COLUMNS", value)) {
		const numeric_result parsed = parse_integer(value, numeric_site::redirection_target_fd);
		if (parsed.status == numeric_parse::ok && parsed.value > 0)
			columns = static_cast<size_t>(parsed.value);
	}
	const loop_scope inside{*this};
	int status = 0;
	flush_command_streams();
	write_select_menu(items, columns);
	tl::string line;
	for (;;) {
		// A blank line shows the menu again.
		for (;;) {
			std::string_view prompt = "?# ";
			(void)_state.lookup("PS3", prompt);
			std::fwrite(prompt.data(), 1, prompt.size(), stderr);
			const byte_read got = read_select_line(_state, line);
			if (got != byte_read::byte) [[unlikely]] {
				if (got == byte_read::left)
					return _state.last_status();
				if (got != byte_read::trapped)
					std::fputc('\n', stderr);
				if (got == byte_read::interrupted)
					return 128 + (hung_up() ? SIGHUP : SIGINT);
			}
			end_wait();
			if (_flow != control_flow::normal) [[unlikely]] {
				bool should_break = false;
				(void)consume_loop_flow(should_break);
				if (_flow == control_flow::return_from)
					return _trap_returned;
				if (should_break || _flow != control_flow::normal)
					return status;
				continue;
			}
			if (got != byte_read::byte)
				return status;
			if (!line.empty())
				break;
			write_select_menu(items, columns);
		}
		(void)_state.set("REPLY", line);
		const numeric_result chosen = parse_integer(line, numeric_site::redirection_target_fd);
		const std::string_view item =
			chosen.status == numeric_parse::ok && chosen.value >= 1 &&
			        static_cast<uint64_t>(chosen.value) <= items.size()
				? items[static_cast<size_t>(chosen.value) - 1]
				: std::string_view{};
		if (!_state.set(var, item)) {
			shell_state::report_readonly({}, var);
			if (_state.current_emulation().shell == emulation::bash)
				return shell_state::take_integer_report() ? discard_to_top(1)
				                                          : posix_error(1);  // the line goes on
			return assignment_error();
		}
		status = run_node(t, t.child_of(self, self.children_count - 1));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (!consume_loop_flow(should_break) || should_break || _flow != control_flow::normal)
				return status;
		}
	}
}

// zsh's try/always. The try list's ending - an error, `exit`, `return`,
// `break`, `continue` - is held while the always list runs, with
// TRY_BLOCK_ERROR 1 for an error and 0 otherwise, and then goes on; an error
// is forgotten instead when the always list set TRY_BLOCK_ERROR to 0. An
// ending of the always list's own wins. The status is the try list's.
[[gnu::noinline]] int tree_walking_executor::run_try_always(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count < 2)
		return self.children_count == 0 ? 0 : run_node(t, t.child_of(self, 0));
	const int status = run_node(t, t.child_of(self, 0));
	// The always list of a body a lazy fork abandoned is its child's (#331), and
	// a shell that ends there and then, its EXIT trap not run, runs none.
	if (_layer_forked || _skips_exit_trap || _state.signals().ended_by() != 0) [[unlikely]]
		return status;
	const bool exiting = _exit_requested;
	const bool aborting = _aborting;
	const bool called_exit = _exit_called;
	const control_flow flow = _flow;
	const int level = _flow_level;
	const bool error = exiting && !called_exit;
	_exit_requested = false;
	_aborting = false;
	_exit_called = false;
	_flow = control_flow::normal;
	tl::string saved;
	std::string_view before;
	const bool had = _state.lookup("TRY_BLOCK_ERROR", before);
	if (had)
		saved.assign(before);
	(void)_state.set("TRY_BLOCK_ERROR", error ? "1" : "0");
	(void)run_node(t, t.child_of(self, 1));
	std::string_view after;
	const bool still_error =
		error && _state.lookup("TRY_BLOCK_ERROR", after) && after != "0" && !after.empty();
	// zsh's TRY_BLOCK_ERROR is -1 outside every always list.
	(void)_state.set("TRY_BLOCK_ERROR", had ? std::string_view{saved} : std::string_view{"-1"});
	if (_exit_requested || _flow != control_flow::normal)
		return _state.last_status();
	if (still_error || (exiting && !error)) {
		_exit_requested = true;
		_aborting = aborting;
		_exit_called = called_exit;
	}
	if (!error) {
		_flow = flow;
		_flow_level = level;
	}
	_state.set_last_status(status);
	return status;
}

// `(( expr ))` and `for (( init; test; step ))` (#347). zsh's statuses: 0 for
// a non-zero value, 1 for zero, 2 for an expression the evaluator refused -
// which, unlike `$((1/0))`, ends nothing: zsh carries on at the next command.
// An empty `(( ))` is zero, so 1; an empty TEST in a `for (( ))` is true.
// `set -x` for what is no command: `case a (b | a)`, `i=a` before an iteration,
// `((  i++  ))` and a clause of `for (( ))` in zsh, bash's own spellings there.
// dash traces none of them.
bool tree_walking_executor::traces_syntax() const noexcept {
	return _state.opts().trace && _state.current_emulation().shell != emulation::sh;
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::trace_line(std::string_view text) {
	tl::string line;
	trace_prefix(line);
	line.append(text);
	line.push_back('\n');
	write_trace(line.view());
}

[[gnu::cold, gnu::noinline]] void tree_walking_executor::trace_for(const tree& t, node_index n,
                                                                   std::string_view name,
                                                                   std::string_view value) {
	if (!traces_syntax())
		return;
	_state.set_command_origin(t, t.span_of(t[n]).offset);  // the loop's line, not its last command's
	tl::string text;
	if (_state.current_emulation().shell != emulation::bash) {
		text.append(name).append("=").append(value);
	} else {
		text.append("for ").append(name).append(" in");
		if ((t[n].aux & syntax::for_has_in) == 0)
			text.append(" \"$@\"");
		for (uint32_t i = 0; i + 1 < t[n].children_count; ++i)
			text.append(" ").append(t.text_of(t[t.child_of(t[n], i)]));
	}
	trace_line(text.view());
}

// The text with its expansions done, which is what the trace shows and what is
// evaluated.
[[gnu::cold, gnu::noinline]] std::string_view
tree_walking_executor::trace_arithmetic(std::string_view text, expander& ex, bool clause) {
	if (!traces_syntax())
		return text;
	if (text.find_first_of("$`") != std::string_view::npos)
		text = ex.expand_value(text, value_context::here_document_body);
	const bool bash = _state.current_emulation().shell == emulation::bash;
	tl::string line;
	if (clause && !bash) {
		const size_t from = text.find_first_not_of(" \t\n");
		line.append(from == std::string_view::npos ? std::string_view{} : text.substr(from));
	} else {
		line.append("(( ");
		line.append(clause && text.find_first_not_of(" \t\n") == std::string_view::npos ? "1" : text);
		line.append(" ))");
	}
	trace_line(line.view());
	return text;
}

int tree_walking_executor::arith_clause(std::string_view text, int empty_status,
                                       bool blank_is_zero) {
	if (_state.opts().trace) [[unlikely]]
		return arith_clause_traced(text, empty_status, blank_is_zero);
	size_t at = 0;
	while (at < text.size() && text[at] == ' ')
		++at;
	if (at == text.size() ||
	    (text[at] < ' ' && text.find_first_not_of(" \t\n") == std::string_view::npos)) [[unlikely]]
		return empty_status;
	expander ex = make_expander();
	return evaluate_clause(ex, text, blank_is_zero);
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::arith_clause_traced(
	std::string_view text, int empty_status, bool blank_is_zero) {
	expander ex = make_expander();
	const bool blank = text.find_first_not_of(" \t\n") == std::string_view::npos;
	text = trace_arithmetic(text, ex, blank_is_zero);
	return blank ? empty_status : evaluate_clause(ex, text, blank_is_zero);
}

[[gnu::always_inline]] inline int tree_walking_executor::evaluate_clause(expander& ex, std::string_view text,
                                                                         bool blank_is_zero) {
	int64_t value = 0;
	if (ex.evaluate_arithmetic_command(text, value, blank_is_zero, arith_truth) != expansion_status::ok) {
		if (!_state.opts().on(zsh_opt::opt::basharrays))
			return 2;
		// bash's is 1, and `set -u` ends the shell from in here too.
		if (ex.zsh_exit())
			zsh_expansion_failed(true);
		return 1;
	}
	return value != 0 ? 0 : 1;
}

namespace {

// The expression inside `((...))`: the token's text, line continuations
// already removed, less the two parens at each end.
std::string_view arith_interior(std::string_view whole) {
	return whole.size() >= 4 ? whole.substr(2, whole.size() - 4) : std::string_view{};
}

// Where the next top-level `;` of a `for (( ))` interior is, from `from`:
// quotes and nested parens, braces and brackets are stepped over, so a `;` in a
// `$( )` or `${x;}` does not split. npos when there is none.
size_t arith_separator(std::string_view text, size_t from) {
	int depth = 0;
	char quote = 0;
	for (size_t i = from; i < text.size(); ++i) {
		const char c = text[i];
		if (quote != 0) {
			if (c == '\\' && quote == '"')
				++i;
			else if (c == quote)
				quote = 0;
			continue;
		}
		switch (c) {
			case '\\': ++i; break;
			case '\'': case '"': case '`': quote = c; break;
			case '(': case '{': case '[': ++depth; break;
			case ')': case '}': case ']': --depth; break;
			case ';': if (depth == 0) return i; break;
			default: break;
		}
	}
	return std::string_view::npos;
}

} // namespace

int tree_walking_executor::run_arith_command(const tree& t, node_index n) {
	tl::arena_blocks blocks{_pool};
	return arith_clause(
		arith_interior(joined_text(t.text_of_token(t.token_at(t[n].first_token)), blocks)), 1);
}

int tree_walking_executor::run_for_arith(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 0;
	tl::arena_blocks blocks{_pool};
	const std::string_view interior =
		arith_interior(joined_text(t.text_of_token(t.token_at(self.first_token + 1)), blocks));
	const size_t first_semi = arith_separator(interior, 0);
	const size_t second_semi =
		first_semi == std::string_view::npos ? first_semi : arith_separator(interior, first_semi + 1);
	if (second_semi == std::string_view::npos) {
		report("syntax error in for (( )): two `;` expected");
		return 2;
	}
	const std::string_view init = interior.substr(0, first_semi);
	const std::string_view test = interior.substr(first_semi + 1, second_semi - first_semi - 1);
	const std::string_view step = interior.substr(second_semi + 1);

	const bool blank_test = test.find_first_not_of(" \t\n") == std::string_view::npos &&
	                        _state.current_emulation().shell != emulation::bash;

	// bash's DEBUG trap before each clause, as `((clause))` (#428).
	const auto traced = [&](std::string_view clause) {
		if ((_state.signals().debug_trap() & signal_state::kDebugNode) == 0) [[likely]]
			return false;
		_state.set_command_origin(t, t.span_of(t[n]).offset);
		tl::string text{"(("};
		text.append(clause);
		text.append("))");
		return debug_before_text(text.view());
	};
	// Any clause may expand to nothing in zsh: `for (( $(true); ; ))`.
	// A clause the trap skipped is 0.
	const auto stopped = [&] { return _exit_requested || _flow != control_flow::normal; };
	if (traced(init)) {
		if (stopped())
			return _state.last_status();
	} else if (arith_clause(init, 0, /*blank_is_zero=*/true) == 2)
		return 2;
	const loop_scope inside{*this};
	int status = 0;
	for (;;) {
		if (traced(test)) {
			if (stopped())
				return _state.last_status();
			break;
		}
		const int cond = blank_test ? 0 : arith_clause(test, 0, /*blank_is_zero=*/true);
		if (cond == 2)
			return 2;
		if (cond != 0)
			break;
		status = run_node(t, t.child_of(self, 0));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (!consume_loop_flow(should_break) || should_break || _flow != control_flow::normal)
				return status;
		}
		_state.set_command_origin(t, t.span_of(self).offset);  // the clauses' line
		if (traced(step)) {
			if (stopped())
				return _state.last_status();
		} else if (arith_clause(step, 0, /*blank_is_zero=*/true) == 2)
			return 2;
	}
	return status;
}

// zsh's `repeat word body` (#344): the word expanded and evaluated as
// arithmetic, and the body run that many times - none for zero, a negative
// count or an unset name. Status 0 when it never ran.
int tree_walking_executor::run_repeat(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count < 2)
		return 0;
	// Not globbed: `repeat 2*2` is arithmetic, not a pattern.
	expander ex = make_expander(false);
	tl::arena_array<std::string_view> fields{_pool, 2};
	ex.expand_word(t, t.child_of(self, 0), fields);
	if (expansion_failed(ex))
		return ex.zsh_error() ? 1 : kExpansionError;
	tl::string text;
	for (size_t i = 0; i < fields.size(); ++i) {
		if (i != 0)
			text += ' ';
		text.append(fields[i]);
	}
	int64_t count = 0;
	if (std::string_view{text}.find_first_not_of(" \t\n") != std::string_view::npos &&
	    ex.evaluate_arithmetic_command(text, count) != expansion_status::ok)
		return 1;
	const loop_scope inside{*this};
	int status = 0;
	for (int64_t i = 0; i < count; ++i) {
		status = run_node(t, t.child_of(self, 1));
		inside.end_iteration(t, status);
		if (_exit_requested)
			return left_loop(status);
		if (_flow != control_flow::normal) {
			bool should_break = false;
			if (!consume_loop_flow(should_break) || should_break || _flow != control_flow::normal)
				return status;
		}
	}
	return status;
}

int tree_walking_executor::run_case(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 0;

	// Patterns are expanded with PATHNAME EXPANSION DISABLED. POSIX subjects a
	// case pattern to tilde, parameter, command and arithmetic expansion but NOT
	// to field splitting or pathname expansion - otherwise `*)` expands to the
	// files in the current directory and matches nothing, which is exactly what
	// happened before this flag was passed.
	expander ex = make_expander(false);
	tl::arena_array<std::string_view> subject{_pool, 2};
	ex.expand_word(t, t.child_of(self, 0), subject);
	// The subject is expanded before any pattern is looked at, so a `set -u`
	// failure here stops the construct rather than matching against the empty
	// string: dash exits 2 for `sh -u -c 'case $nope in *) echo x;; esac'` and
	// lesh ran the `*)` item, printing `x` and reporting success.
	if (expansion_failed(ex))
		return kExpansionError;
	const std::string_view text = subject.empty() ? std::string_view{} : subject[0];
	// The last thing a forked child runs (#307): so is the last body it runs.
	const bool last = is_claimed(t, n);
	// Under extendedglob or kshglob the items are tested by the matcher's
	// dialect: a second copy of the loop, so the plain one is unchanged.
	// So are those that may have a numeric range, which the parser noted: in
	// their own text, or under globsubst in an expansion's value.
	if (_state.opts().trace && traces_syntax()) [[unlikely]]
		return run_case_traced(t, n, ex, text, last);
	if ((_state.opts().flags & (zsh_opt::kPatternOptions | zsh_opt::kBashGlobNote)) !=
	        zsh_opt::kPatternOff ||
	    (self.aux != 0 && (self.aux == syntax::kCaseHasRange ||
	                       _state.opts().on(zsh_opt::opt::globsubst)))) [[unlikely]]
		return run_case_dialect(t, self, ex, text, last);
	return run_case_items<false>(t, self, ex, text, last);
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::run_case_traced(
	const tree& t, node_index n, expander& ex, std::string_view text, bool last) {
	tl::string line{"case "};
	if (_state.current_emulation().shell == emulation::bash) {
		line.append(t.text_of(t[t.child_of(t[n], 0)])).append(" in");
		trace_line(line.view());
		return run_case_dialect(t, t[n], ex, text, last);
	}
	line.append(text);
	tl::string* const outer = std::exchange(_case_trace, &line);
	const int status = run_case_dialect(t, t[n], ex, text, last);
	_case_trace = outer;
	return status;
}

int tree_walking_executor::run_case_dialect(const tree& t, const node& self, expander& ex,
                                            std::string_view text, bool last) {
	return run_case_items<true>(t, self, ex, text, last);
}

// zsh ends the line at a bad pattern as at any error, and still answers 0: the
// `case` had no status yet.
[[gnu::cold]] int tree_walking_executor::case_pattern_failed(const expander& ex) {
	if (!ex.refused_pattern())
		return kExpansionError;
	_expansion_error = false;
	_state.set_last_status(0);
	return 0;
}

template <bool Dialect>
inline int tree_walking_executor::run_case_items(const tree& t, const node& self, expander& ex,
                                          std::string_view text, bool last) {
	// The status of the last body a `;|` went on from, or -1.
	int tested_on = -1;

	for (uint32_t i = 1; i < self.children_count; ++i) {
		const node& item = t[t.child_of(self, i)];
		// Low 31 bits: pattern count. High bit: the item was closed by `;&`
		// (POSIX.1-2024) rather than `;;` or `esac` - see case_item in ast.h.
		const uint32_t pattern_count = item.aux & syntax::kCasePatternMask;
		bool matched = false;
		if constexpr (Dialect)
			matched = case_item_matches(t, item, pattern_count, ex, text,
			                            static_cast<uint8_t>(
				                            zsh_opt::pattern_dialect(_state.opts().flags) |
				                            (_state.opts().on(zsh_opt::opt::shglob) ? 0 : pattern_numeric)));
		else for (uint32_t p = 0; p < pattern_count; ++p) {
			tl::arena_array<std::string_view> pattern{_pool, 2};
			ex.expand_word(t, t.child_of(item, p), pattern);
			// pattern is never empty here: since #54 a pattern word is ONE VALUE
			// rather than a field list (word_role::pattern in expand_word), so an
			// empty pattern pushes an empty string rather than nothing at all. The
			// old `continue` on an empty pattern skipped the item entirely for
			// having what it read as NO pattern, which hid case-p.tst:369 - a
			// subject and pattern that both expand to empty via command
			// substitution - behind an executor bug rather than the redirection
			// triage first blamed it on.
			// A pattern that could not be expanded stops the construct, as the
			// subject does.
			if (expansion_failed(ex)) [[unlikely]]
				return case_pattern_failed(ex);
			if (pattern_match(pattern[0], text, /*period_is_special=*/false)) {
				matched = true;
				break;
			}
		}
		if constexpr (Dialect)
			if (expansion_failed(ex)) [[unlikely]]
				return case_pattern_failed(ex);
		if (!matched)
			continue;

		// Matched: run this item's body, then keep running successive items'
		// bodies WITHOUT re-testing their patterns for as long as `;&` chains
		// them together - POSIX.1-2024 fallthrough (case-p.tst:203). Only the
		// LAST body run in the chain becomes the case command's exit status; an
		// intermediate one is discarded rather than returned, which is what
		// keeps an EMPTY `;&` item from resetting $?: run_node on a body with no
		// commands returns 0 locally without ever calling set_last_status, so
		// discarding that 0 here leaves $? exactly where the command before the
		// whole `case` left it, for the NEXT item's body to read
		// (case-p.tst:214 - there is no shell oracle for this, so the choice is
		// the yash test file's).
		for (uint32_t cur = i;; ++cur) {
			const node& cur_item = t[t.child_of(self, cur)];
			const uint32_t cur_patterns = cur_item.aux & syntax::kCasePatternMask;
			const bool falls_through = (cur_item.aux & syntax::kCaseFallsThrough) != 0;
			const bool tests_on = (cur_item.aux & syntax::kCaseTestsOn) != 0;
			const bool final_body = !falls_through || cur + 1 >= self.children_count;
			const bool has_body = cur_item.children_count > cur_patterns;
			if (last && final_body && has_body && !tests_on)
				claim_last_command(t, t.child_of(cur_item, cur_patterns), _claim_is_shells);
			const int status = has_body ? run_node(t, t.child_of(cur_item, cur_patterns)) : 0;
			// zsh's `;|`: the items after this one are TESTED again.
			if (tests_on && !_exit_requested && _flow == control_flow::normal) [[unlikely]] {
				tested_on = status;
				i = cur;
				break;
			}
			if (final_body)
				return status;
		}
	}
	if (tested_on >= 0)
		return tested_on;
	return 0;  // POSIX: no matching pattern is status zero
}

// --- `autoload` (#347) ---------------------------------------------------------
//
// zsh's, as far as a script needs it: `autoload [-Uz] name...` marks each name
// as a function whose definition is read from the first directory of $fpath
// holding a file of that name, on the first call. Z01is-at-least's %prep is
// `autoload -Uz is-at-least`.
//
// THE MARK IS A STUB FUNCTION, so the command search is untouched: a call finds
// `name` in the function table like any other, and the stub's body is zsh's
// own, `builtin autoload -X[flags] [dir]`, which loads the real definition
// over the function running it and calls it with the same arguments. The stub
// carries shell_state::function_undefined, so `functions` prints it as zsh
// does, `# undefined` above that body. A function that redefines itself while running is ordinary shell
// (the table counts references to a body), so nothing new is needed for that.
// A name that is already a function is left as it is, as zsh does.
//
// Loading is zsh's rule without KSH_AUTOLOAD: the file's text is the
// function's BODY - unless the file is nothing but a definition of `name`,
// which is then run to define it. An absolute operand names the file itself
// and the function is its last component.
//
// $fpath is read as an Array when set and FPATH's colon list otherwise: lesh
// does not yet tie the two as zsh does, and FPATH is what the environment
// carries. -d searches $fpath after a stub's directory, and -r/-R find the
// file when `autoload` runs (-R failing when none does). A name no directory
// has may be one of lesh's own (own_functions.h), unless a directory was given.
namespace {

[[nodiscard]] bool plain_function_name(std::string_view name) {
	if (name.empty())
		return false;
	for (const char c : name) {
		const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
		if (!alnum && c != '_' && c != '-' && c != '.' && c != ':' && c != '+' && c != '@')
			return false;
	}
	return true;
}

// Whether `t` is a single definition of the function `name` and nothing else.
[[nodiscard]] bool defines_only(const tree& t, std::string_view name) {
	if (t.has_errors())
		return false;
	node_index at = t.root();
	for (;;) {
		const node& n = t[at];
		if (n.kind == node_kind::function_definition)
			return t.text_of_token(t.token_at(n.aux)) == name;
		if ((n.kind != node_kind::program && n.kind != node_kind::compound_list &&
		     n.kind != node_kind::pipeline) ||
		    n.children_count != 1)
			return false;
		at = t.child_of(n, 0);
	}
}

// `autoload -U`: a function's text is parsed without the shell's aliases. One
// of lesh's own is read in lesh's own grammar too, whatever the options are.
class unaliased final : public syntax::alias_source {
public:
	unaliased(const shell_state& state, bool own) noexcept : _state(state), _own(own) {}
	[[nodiscard]] bool lookup_alias(std::string_view, std::string_view&) const override {
		return false;
	}
	[[nodiscard]] bool reserved_word_disabled(std::string_view word) const noexcept override {
		return _state.reserved_word_disabled(word);
	}
	[[nodiscard]] uint16_t grammar_options() const noexcept override {
		return static_cast<uint16_t>(
			(_own ? shell_state::grammar_of(emulation::lesh, {}) : _state.grammar_options()) &
			~(suffix_aliases | token_aliases));
	}

private:
	const shell_state& _state;
	const bool _own;
};

} // namespace

// THE LAST CLOSE OF A FIFO DOES NOT ALWAYS WAKE ITS READER ON macOS (#491): a
// `read` asleep when the writer closes can sleep on for good, though the next
// `read` says end of file at once. dash, zsh and bash never see it, because
// they catch SIGCHLD without SA_RESTART: the writer's exit ends the read, which
// is then made again. This has the same done while a FIFO is read. A child that
// ends between two reads has closed before the second begins, so none is missed.
class ended_by_a_child : unwind_canary::guard {
public:
	explicit ended_by_a_child(bool fifo) noexcept {
		if (!fifo || ::sigaction(SIGCHLD, nullptr, &_was) != 0)
			return;
		struct sigaction now = _was;
		if ((_was.sa_flags & SA_SIGINFO) == 0) {
			if (_was.sa_handler == SIG_IGN)
				return;
			if (_was.sa_handler == SIG_DFL)
				now.sa_handler = [](int) {};
		}
		now.sa_flags &= ~SA_RESTART;
		_changed = ::sigaction(SIGCHLD, &now, nullptr) == 0;
	}
	ended_by_a_child(const ended_by_a_child&) = delete;
	ended_by_a_child& operator=(const ended_by_a_child&) = delete;
	~ended_by_a_child() {
		if (_changed)
			(void)::sigaction(SIGCHLD, &_was, nullptr);
	}

private:
	struct sigaction _was {};
	bool _changed = false;
};

// What `fd` holds, and closes it: straight into the string, in one read for a
// regular file and one more that finds its end.
// False when it is more than the shell may hold (#493).
[[nodiscard]] static bool read_whole(int fd, const struct stat* st, tl::string& out) {
	const ended_by_a_child wakes{st != nullptr && S_ISFIFO(st->st_mode)};
	size_t have = 0;
	const size_t room =
		st != nullptr && S_ISREG(st->st_mode) ? static_cast<size_t>(st->st_size) + 1 : 4096;
	if (!tl::memory_limit::has_room(room)) [[unlikely]] {
		tl::memory_limit::pass();
		::close(fd);
		return false;
	}
	out.resize(room);
	for (;;) {
		const ssize_t got = ::read(fd, out.data() + have, out.size() - have);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		have += static_cast<size_t>(got);
		if (have == out.size())
			out.resize(have + have / 2 + 4096);
		if (tl::memory_limit::passed()) [[unlikely]]
			break;
	}
	out.resize(have);
	::close(fd);
	return !tl::memory_limit::passed();
}

namespace {

// How deep the env files being read around this shell are (#355). It is in the
// environment only while one is read, so only what the file itself starts has it.
constexpr std::string_view kEnvFileDepth{"LESH_ENV_DEPTH"};

// Every nested lesh reads the env file again, and `PATH=~/bin:$PATH` in it would
// add the folder each time. The first of two equal entries stays, an empty one,
// which is the current folder, like any other.
void drop_path_repeats(shell_state& state) {
	std::string_view path;
	if (state.is_readonly("PATH") || !state.lookup("PATH", path))
		return;
	tl::string kept;
	bool first = true;
	for (size_t at = 0; at <= path.size();) {
		const size_t end = std::min(path.find(':', at), path.size());
		const std::string_view entry = path.substr(at, end - at);
		bool seen = false;
		for (size_t back = 0; back < at && !seen;) {
			const size_t stop = path.find(':', back);
			seen = path.substr(back, stop - back) == entry;
			back = stop + 1;
		}
		if (!seen) {
			if (!first)
				kept.push_back(':');
			kept.append(entry);
			first = false;
		}
		at = end + 1;
	}
	// `:` is the current folder and nothing else; an empty $PATH is not.
	if (kept.size() != path.size() && !kept.empty())
		(void)state.set("PATH", kept);
}

} // namespace

[[gnu::cold]] std::optional<int> tree_walking_executor::run_env_file(int fd, const char* path) {
	// A folder, a device and a FIFO, which nobody may ever write to, count as no
	// file. Nor does a shell with another user's rights run this one's.
	struct stat info {};
	if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || ::getuid() != ::geteuid() ||
	    ::getgid() != ::getegid()) {
		::close(fd);
		return std::nullopt;
	}
	// A file that starts lesh starts itself. The second round is let through: a
	// tmux server the file started has the count too, and its shells are not in
	// the file any more.
	std::string_view inherited;
	const bool nested = _state.lookup(kEnvFileDepth, inherited);
	if (nested && inherited != "1") {
		::close(fd);
		(void)_state.unset(kEnvFileDepth);
		std::fprintf(stderr, "lesh: %s: starts lesh, which reads it again; stopped (use `lesh -f' there)\n",
		             path);
		return std::nullopt;
	}
	tl::string source;
	if (!read_whole(fd, &info, source)) [[unlikely]] {
		(void)tl::memory_limit::take();
		std::fprintf(stderr, "lesh: %s: too large: the shell may hold %llu MiB of memory\n", path,
		             tl::memory_limit::mebibytes());
		return std::nullopt;
	}
	note_value(source);
	(void)_state.set_exported(kEnvFileDepth, nested ? "2" : "1");

	const shell_state::status_snapshot statuses = _state.save_statuses();
	const int status = _state.last_status();
	const std::string_view zero = _state.argzero_now();
	const bool errexit = _state.opts().exit_on_error;
	const bool noexec = _state.opts().no_exec;
	const size_t last_argument = _prefix_saves.size();
	_prefix_saves.push_back(_state.save_value("_"));
	{
		tl::vector<std::string_view> arguments;
		for (size_t i = 1; i <= _state.positional_count(); ++i)
			if (std::string_view one; _state.positional_at(i, one))
				arguments.push_back(one);
		_state.push_positional(std::span<const std::string_view>{arguments.data(), arguments.size()});
	}
	{
		const shell_state::command_origin nowhere = _state.command_origin_now();
		const call_frame_guard frame{_state, shell_state::call_frame::kind::file, path, nowhere};
		// zsh's rule for its startup files: neither errexit nor ZERR looks.
		const errexit_suppression quiet{*this};
		++_state.dot_depth();
		(void)run_source(source, /*echo_as_read=*/true, path);
		--_state.dot_depth();
	}
	_state.pop_positional();
	(void)_state.unset(kEnvFileDepth);
	// An `exit` leaves with the file's own `$?`. `${x?}` and a refused write only
	// ended the file.
	if (_exit_requested && _exit_called)
		return _state.last_status();
	_exit_requested = _aborting = false;
	restore_prefix(last_argument);
	_state.set_argzero(zero);
	_state.mutable_opts().exit_on_error = errexit;
	_state.mutable_opts().no_exec = noexec;
	_state.restore_statuses(statuses);
	_state.set_last_status(status);
	drop_path_repeats(_state);
	return std::nullopt;
}

static bool read_function_file(const char* file, tl::string& text) {
	const int fd = ::open(file, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat st {};
	return read_whole(fd, ::fstat(fd, &st) == 0 ? &st : nullptr, text);
}

int tree_walking_executor::load_function(std::string_view name, const tl::string& file,
                                         bool ksh_style, bool no_aliases) {
	const std::string_view own = file.empty() ? own_function_text(name) : std::string_view{};
	if (file.empty() && own.empty())
		return -1;
	const unaliased plain{_state, !own.empty()};
	const syntax::alias_source* const aliases =
		no_aliases || !own.empty() ? static_cast<const syntax::alias_source*>(&plain) : &_state;
	tl::string text;
	if (!own.empty()) {
		text.append(own);
	} else {
		if (!read_function_file(file.c_str(), text))
			return -1;
	}
	if (own.empty()) {
		tl::buffer_pool pool{BUFFER_POOL_SIZE};
		const shell_state::alias_hold hold{_state};
		const tree t = syntax::parse(pool, text, aliases);
		// A file that does not parse fails the call that loads it, and no more.
		if (t.has_errors() && !t.out_of_stack() && _state.like_zsh()) [[unlikely]] {
			const origin_guard origin{_state};
			const shell_state::call_frame& caller = _state.call_frame_now();
			shell_state::call_frame of_file = caller;
			of_file.name = name;  // and the lines are the file's own
			of_file.line_base = 0;
			_state.set_call_frame(&of_file);
			report_syntax_error(_state, t);
			_state.set_call_frame(&caller);
			return 1;
		}
		if (ksh_style || defines_only(t, name)) {
			_next_aliases = aliases;
			return run_source(text, false, file);
		}
	}
	tl::string wrapped;
	wrapped.reserve(text.size() + name.size() + 8);
	wrapped.append(name);
	// A line number inside the body counts the file's lines. zsh's presets count
	// from the line after the header, the others count the header's line as 1.
	wrapped.append(_state.like_zsh() ? "() {\n" : "() { ");
	wrapped.append(text);
	wrapped.append("\n}");
	_next_aliases = aliases;
	const int status = run_source(wrapped, false, own.empty() ? file.view() : kOwnFunctionFile);
	if (_state.like_zsh())
		_state.uncount_header_line(name);  // `%I` and $funcfiletrace name the file's lines
	return status;
}

// The file `name` loads from: `dir/name` for the first directory that has one,
// `dirs` being the given directory when there is one and $fpath otherwise (or
// after it, with `-d`). Empty when none does.
tl::string tree_walking_executor::find_function_file(std::string_view name, std::string_view dir,
                                                     bool fpath_too) {
	tl::vector<tl::string> dirs;
	if (!dir.empty())
		dirs.emplace_back(dir);
	if (dir.empty() || fpath_too) {
		if (parameter_value fpath; _state.lookup_value("fpath", fpath) && fpath.is_array) {
			for (uint32_t k = 0; k < fpath.elements.count; ++k)
				dirs.emplace_back(fpath.elements[k]);
		} else if (std::string_view list; _state.lookup("FPATH", list)) {
			size_t at = 0;
			while (at <= list.size()) {
				const size_t colon = list.find(':', at);
				dirs.emplace_back(list.substr(at, colon == std::string_view::npos ? list.npos
				                                                                  : colon - at));
				if (colon == std::string_view::npos)
					break;
				at = colon + 1;
			}
		}
	}
	// The folder of zsh's own functions does not go before lesh's own of the same
	// name, which stand for them: a shell started from zsh may inherit $FPATH, and
	// zsh's compinit or add-zle-hook-widget needs what lesh does not have (#486).
	const bool own = _state.like_zsh() && !own_function_text(name).empty();
	for (const tl::string& d : dirs) {
		if (own && &d >= dirs.data() + (dir.empty() ? 0 : 1) && is_zsh_function_folder(d.view()))
			continue;
		tl::string file = d.empty() ? tl::string{"."} : d;
		file += '/';
		file.append(name);
		struct stat info{};
		if (::stat(file.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
			continue;
		// zsh names the file by its whole path: `whence -v`, $functions_source.
		if (file[0] != '/' && _state.like_zsh()) {
			tl::arena_array<char> whole{_pool, file.size() + 64};
			modifier::absolute(file.view(), _state.working_directory(), whole);
			return tl::string{std::string_view{whole.data(), whole.size()}};
		}
		return file;
	}
	// zsh starts with its own functions in $fpath, and themes count on it:
	// vcs_info (#486). lesh starts with an empty one, brings the common ones
	// itself and takes the rest from an installed zsh, last of all. The folder
	// joins $fpath then: vcs_info looks for its parts there.
	if ((dir.empty() || fpath_too) && _state.like_zsh() && !own) {
		tl::vector<tl::string> folders;
		tl::string file = find_installed_function(kZshHomes, name, folders);
		if (!file.empty()) {
			tl::vector<std::string_view> added;
			for (const tl::string& folder : folders)
				added.push_back(folder.view());
			(void)_state.append_array("fpath", {added.data(), added.size()});
			return file;
		}
	}
	return {};
}

// The directory an autoload stub was given - the operand after its
// `builtin autoload -X...` - or empty.
std::string_view tree_walking_executor::stub_directory(std::string_view name) const {
	const shell_state::function_definition* def = _state.lookup_function(name);
	if (def == nullptr || (def->flags & shell_state::function_undefined) == 0)
		return {};
	const tree& t = *def->tree;
	node_index at = def->body;
	while (at != syntax::no_node && t[at].kind != node_kind::simple_command) {
		const node& n = t[at];
		at = n.children_count == 0 ? syntax::no_node : t.child_of(n, 0);
	}
	if (at == syntax::no_node)
		return {};
	const node& cmd = t[at];
	uint32_t words = 0;
	for (uint32_t i = 0; i < cmd.children_count; ++i) {
		const node& w = t[t.child_of(cmd, i)];
		if (w.kind == node_kind::word && ++words == 4)
			return t.text_of_token(t.token_at(w.first_token));
	}
	return {};
}

// zsh's words for a function no file defines, with zsh's prefix when its
// diagnostics are on.
[[gnu::cold]] void tree_walking_executor::report_not_found(std::string_view name,
                                                           std::string_view from) const {
	const shell_state::call_frame& frame = _state.call_frame_now();
	if (from == frame.name && !from.empty() && frame.caller != nullptr && frame.outer != nullptr &&
	    _state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		// The function never began: the complaint is the caller's, at its line.
		const origin_guard origin{_state};
		_state.set_call_frame(frame.outer);
		_state.restore_command_origin(*frame.caller);
		const shell_state::lineno_pin pin = _state.lineno_pin_now();
		shell_state::call_frame named = _state.naming_frame();
		if (named.name.empty() && !_state.is_command_string()) {
			if (_state.reads_commands_from_stdin())
				_state.set_lineno_pin({1, _state.scope_level()});  // no line at a prompt
			else if (_state.opts().on(zsh_opt::opt::functionargzero))
				named.name = from;  // a script's own `$0`, which the call has changed
			_state.set_call_frame(&named);
		}
		report_zsh({}, "%.*s: function definition file not found", static_cast<int>(name.size()),
		           name.data());
		_state.set_lineno_pin(pin);
		_state.set_call_frame(&frame);
	} else if (!from.empty() && _state.opts().on(zsh_opt::opt::zshdiagnostics))
		std::fprintf(stderr, "%.*s:1: %.*s: function definition file not found\n",
		             static_cast<int>(from.size()), from.data(), static_cast<int>(name.size()),
		             name.data());
	else if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, "%.*s: function definition file not found", static_cast<int>(name.size()),
		           name.data());
	else
		report("%.*s: function definition file not found", static_cast<int>(name.size()),
		       name.data());
}

int tree_walking_executor::run_autoload(char** argv) {
	bool load_now = false;   // +X
	bool load_self = false;  // -X
	bool fpath_too = false;  // -d
	bool resolve = false, strict = false;  // -r, -R
	tl::string letters;  // what the stub's `autoload -X` carries
	size_t i = 1;
	for (; argv[i] != nullptr && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1] != '\0';
	     ++i) {
		if (std::strcmp(argv[i], "--") == 0) {
			++i;
			break;
		}
		const bool plus = argv[i][0] == '+';
		for (const char* c = argv[i] + 1; *c != '\0'; ++c) {
			if (*c == 'X') {
				(plus ? load_now : load_self) = true;
			} else if (*c == 'd') {
				fpath_too = true;
			} else if (*c == 'r' || *c == 'R') {
				resolve = true;
				strict = strict || *c == 'R';
			} else if (std::string_view{"UzktTw"}.find(*c) != std::string_view::npos) {
				if (!plus && letters.view().find(*c) == std::string_view::npos)
					letters.push_back(*c);
			} else {
				report("autoload: bad option: %c%c", argv[i][0], *c);
				return 1;
			}
		}
	}

	// `autoload -X [dir]` inside a function: load that function's definition
	// over it and run it with the arguments the call was given.
	if (load_self) {
		// The function running is the zsh frame's name, which every call sets,
		// under the frames of an `eval` or two.
		const shell_state::call_frame* frame = &_state.call_frame_now();
		while (frame->what >= shell_state::call_frame::kind::eval)
			frame = frame->outer;
		const std::string_view running = frame->name;
		const shell_state::function_definition* const self =
			_function_depth == 0 || running.empty() ? nullptr : _state.lookup_function(running);
		if (self == nullptr) {
			report("autoload: -X: not in a function");
			return 1;
		}
		const tl::string name{running};
		const std::string_view dir = argv[i] != nullptr ? std::string_view{argv[i]} : std::string_view{};
		const tl::string file = find_function_file(name, dir, fpath_too || dir.empty());
		const bool own = file.empty() && dir.empty() && _state.like_zsh();
		if (file.empty() && (!own || own_function_text(name).empty())) {
			// A stub's line is the function's, and a hand-written one's an eval's.
			report_not_found(name, (self->flags & shell_state::function_undefined) != 0
			                           ? name.view() : std::string_view{"(eval)"});
			return 1;
		}
		// ksh's way, `autoload -k` or kshautoload without -z: the file is run,
		// and defines the function.
		static constexpr auto kKshAutoload = static_cast<size_t>(zsh_opt::row("kshautoload"));
		const bool ksh_style =
			letters.view().find('k') != std::string_view::npos ||
			(letters.view().find('z') == std::string_view::npos && _state.zsh_option_on(kKshAutoload));
		const int loaded = load_function(name, file, ksh_style,
		                                 letters.view().find('U') != std::string_view::npos);
		if (loaded != 0)
			return loaded;
		if (ksh_style && !own) {
			const auto* const now = _state.lookup_function(name);
			if (now == nullptr || (now->flags & shell_state::function_undefined) != 0) {
				report_zsh({}, "%s: function not defined by file", name.c_str());
				return 1;
			}
		}
		// What the body defines on this first run came from the file too.
		tl::string call{name};
		call.append(" \"$@\"");
		return run_source(call, false, own ? kOwnFunctionFile : file.view());
	}

	int status = 0;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view operand{argv[i]};
		const size_t slash = operand.rfind('/');
		const std::string_view name =
			slash == std::string_view::npos ? operand : operand.substr(slash + 1);
		if (!plain_function_name(name)) {
			report("autoload: %s: bad function name", argv[i]);
			status = 1;
			continue;
		}
		const bool absolute = operand[0] == '/';
		if (!load_now) {
			if (const auto* def = _state.lookup_function(name)) {
				// A loaded function stays, and so does a stub, unless an absolute
				// path names where the stub should load from.
				if ((def->flags & shell_state::function_undefined) == 0 || !absolute)
					continue;
			}
			tl::string dir;
			if (absolute) {
				dir.append(operand.substr(0, slash == 0 ? 1 : slash));
			} else if (resolve) {
				// -r and -R find the file now and remember where.
				const tl::string file = find_function_file(name, {}, true);
				if (!file.empty() && file[0] == '/') {
					dir.append(std::string_view{file}.substr(0, file.view().rfind('/')));
				} else if (!file.empty()) {
					char cwd[PATH_MAX];
					if (::getcwd(cwd, sizeof cwd) != nullptr) {
						dir.append(cwd);
						dir += '/';
						dir.append(std::string_view{file}.substr(0, file.view().rfind('/')));
					}
				} else if (strict && (!_state.like_zsh() || own_function_text(name).empty())) {
					report_not_found(name);
					status = 1;
					continue;
				}
			}
			tl::string stub;
			stub.append(name);
			stub.append("() { builtin autoload -X");
			stub.append(letters);
			if (fpath_too && !dir.empty())
				stub.append("d");
			if (!dir.empty()) {
				stub.append(" '");
				for (const char c : dir.view()) {
					if (c == '\'')
						stub.append("'\\''");
					else
						stub.push_back(c);
				}
				stub.push_back('\'');
			}
			stub.append("; }");
			if (run_source(stub) != 0) {
				status = 1;
				continue;
			}
			tl::string from;
			if (!dir.empty()) {
				from.append(dir);
				from += '/';
				from.append(name);
			}
			_state.set_function_file(name, from.view());
			uint16_t flags = shell_state::function_undefined;
			if (letters.view().find('t') != std::string_view::npos)
				flags |= shell_state::function_traced;
			if (letters.view().find('T') != std::string_view::npos)
				flags |= shell_state::function_traced_local;
			_state.set_function_flags(name, flags, 0);
			continue;
		}
		// +X: the stub's own directory when it has one, then the operand's.
		tl::string dir{stub_directory(name)};
		if (dir.size() >= 2 && dir[0] == '\'')
			dir = tl::string{std::string_view{dir}.substr(1, dir.size() - 2)};
		if (absolute)
			dir = tl::string{operand.substr(0, slash == 0 ? 1 : slash)};
		const tl::string file = find_function_file(name, dir, fpath_too);
		if (file.empty() &&
		    (!dir.empty() || !_state.like_zsh() || own_function_text(name).empty())) {
			report_not_found(name);
			status = 1;
			continue;
		}
		const int loaded =
			load_function(name, file, false, letters.view().find('U') != std::string_view::npos);
		if (loaded != 0)
			status = loaded;
	}
	return status;
}

// Parses and runs source in THIS environment. `eval` and `.` both need it, and
// both must see the shell's own state rather than a copy - which is what makes
// `. ./config` able to set variables the caller then reads.
int tree_walking_executor::run_eval_builtin(std::string_view source) {
	// zsh without evallineno: the text's lines are the line of the `eval`, and a
	// diagnostic names the caller.
	static constexpr auto own_lines = static_cast<size_t>(zsh_opt::row("evallineno"));
	if (_state.recorded_option_flipped(own_lines) && _state.like_zsh()) [[unlikely]] {
		const lineno_pin_guard line{_state, true};
		const int status = run_source(source, false, {}, false, /*whole=*/true);
		return contain_abort() ? _state.last_status() : status;
	}
	const shell_state::command_origin caller = _state.command_origin_now();
	const call_frame_guard frame{_state, shell_state::call_frame::kind::eval, "(eval)", caller};
	const lineno_pin_guard line{_state, false};
	// Whole in the zsh and lesh presets, as zsh reads it; one command at a time
	// in sh and bash, as dash and bash do (#398, see run_source).
	const emulation shell = _state.current_emulation().shell;
	const int status = run_source(source, /*echo_as_read=*/false, {}, /*claim_last=*/false,
	                              /*whole=*/shell == emulation::zsh || shell == emulation::lesh);
	// In bash the `eval` is a command that failed, beside the one inside it.
	if (shell == emulation::bash)
		_status_tested = 0;
	// zsh's error abort stops here: the eval returns 1 (abort_to_eval), also for
	// a `case` that answered 0 (case_pattern_failed).
	return contain_abort() ? std::max(_state.last_status(), 1) : status;
}

namespace {

// The pool one `$( )` or `eval` parses its text into: the one the last left
// behind, or a new one when that is in use by one around this one.
class body_pool {
public:
	explicit body_pool(tl::unique<tl::buffer_pool>& kept)
		: _kept(kept),
		  _pool(kept != nullptr ? kept.release() : tl::make<tl::buffer_pool>(BUFFER_POOL_SIZE)),
		  _start(_pool->at()) {}
	~body_pool() {
#ifndef LESH_ENABLE_ASSERTS
		if (_kept == nullptr) {
			_pool->reset(_start);
			_kept.reset(_pool.release());
		}
#endif
		// A checked build frees it, so ASan sees a use after the substitution.
	}
	body_pool(const body_pool&) = delete;
	body_pool& operator=(const body_pool&) = delete;
	[[nodiscard]] tl::buffer_pool& operator*() const noexcept { return *_pool; }

private:
	[[maybe_unused]] tl::unique<tl::buffer_pool>& _kept;
	tl::unique<tl::buffer_pool> _pool;
	[[maybe_unused]] char* _start;
};

} // namespace

int tree_walking_executor::run_source(std::string_view source, bool echo_as_read,
                                      std::string_view file, bool claim_last, bool whole) {
	// BOUNDED, like function calls (#271 follow-up): `e='eval "$e"'; eval "$e"` and
	// a file that sources itself recursed here until SIGSEGV. zsh stops both near
	// 1,000 levels with these words, fails that one `eval` or `.` with status 1 and
	// carries on; FUNCNEST does not count them, and neither does this count
	// functions. See kMaxSourceDepth for the number.
	const syntax::alias_source& aliases = _next_aliases != nullptr ? *_next_aliases : _state;
	_next_aliases = nullptr;
	if (_source_depth >= kMaxSourceDepth) {
		report("job table full or recursion limit exceeded");
		return 1;
	}
	// As for a function: an `eval`'s or a trap's text that asks (#417).
	if (lazy_layer() && _state.names_own_pid(source) &&
	    fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]]
		return _state.last_status();
	keep_last_argument(source);
	// What a command before this one left behind is nobody's.
	if (_source_depth == 0)
		stack_room::g_ended = false;
	++_source_depth;
	struct leave : unwind_canary::guard { int& d; ~leave() { --d; } } const leave_depth{{}, _source_depth};
	// A nested pool, holding ONE command's tree at a time: POSIX says `eval` and
	// `.` READ their argument as shell input, and a shell reads one command at a
	// time, so `eval 'alias e=echo<newline>e hi'` prints hi in dash. Each tree
	// dies before the next is parsed and the pool is rewound under it - a function
	// one command defines owns a copy of its body (#234), so nothing later points
	// back in here, and a dot script's memory is one command's rather than the
	// whole file's.
	const body_pool parsed_into{_body_pool};
	tl::buffer_pool& nested = *parsed_into;
	char* const nothing_parsed = nested.at();
	// The text dies with the caller's frame. Declared BEFORE the origin guard so it
	// runs after it, once the caller's origin is back. See forget_source.
	const source_forgetter forget{_state, source};
	// The trees below die with this call, so where the shell says it is has to go
	// back to the caller's source before they do. See origin_guard.
	const origin_guard origin{_state};
	// A dot script names ITSELF in a diagnostic; an `eval` and a trap body are not
	// files and keep `$0`. Set after the guard, so that the caller's answer is what
	// gets put back (#61).
	if (!file.empty())
		_state.set_origin_file(file);
	// ZERO, not `$?`. POSIX gives both `eval` and `.` an exit status of zero when
	// no command is executed, and starting from the caller's status reported the
	// status of whatever ran BEFORE instead: `false; eval '' '' ''` reported 1 and
	// `(exit 1); . /dev/null` reported 1, where dash reports 0 for both
	// (eval-p.tst's 'evaluating null operands', dot-p.tst's 'empty dot script').
	//
	// `eval` with NO operands answered 0 already, through a `joined.empty()` test
	// at the call site - so the two spellings of "nothing to run" disagreed, which
	// is why the test is here and that special case is gone.
	int status = 0;
	// zsh's `eval` PARSES ITS WHOLE STRING before running any of it (#398): a
	// syntax error anywhere means nothing runs - `eval 'echo a<newline>fi'`
	// prints no `a` - and an alias the string defines is not in effect for the
	// rest of the string, the order ztst's C04 'No alias expansion after
	// function keyword' depends on. dash and bash read an eval operand one
	// complete command at a time, which is the loop below. One tree is also
	// one parse and one run_parsed instead of one per line.
	if (whole) {
		const shell_state::alias_hold hold{_state};
		const tree parsed = syntax::parse(nested, source, &aliases);
		if (!parsed.has_errors() && parsed.holds_no_command())
			return 0;
		status = run_parsed(parsed, source_kind::nested);
		_state.forget_origin(parsed);
		return status;
	}
	const shell_state::command_origin outer = _state.command_origin_now();
	size_t at = 0;
	while (at < source.size()) {
		const size_t from = at;
		nested.reset(nothing_parsed);
		const shell_state::alias_hold hold{_state};
		tree parsed = syntax::parse_next_command(nested, source, at, &aliases);
		// A `$( )` or `<( )` body counts its lines from the command it is in,
		// and so does bash's `eval`. A signal's trap counts from 1.
		if (claim_last || (file.empty() && !_state.trap_entry_status().has_value() &&
		                   _state.current_emulation().shell == emulation::bash))
			parsed.set_outer(outer.tree, outer.offset);
		// `set -v` writes input to standard error AS IT IS READ, and a dot script is
		// input: dash echoes each of its commands, in the script's own bytes, right
		// where this reads them. lesh echoed the `. ./script` line and then nothing,
		// so the option that exists to show what the shell is reading went silent
		// exactly where the reading was least visible (dot-p.tst's 'with verbose
		// option'). After the parse and not before it, so the unit echoed is the one
		// about to run - the same order run_input uses.
		echo_if_verbose(source.substr(from, at - from), echo_as_read);
		// An empty unit is SKIPPED rather than handed to run_parsed, which answers
		// one with `$?` - right for the shell's own input, wrong here. `eval` and `.`
		// report ZERO when no command is executed, and `$?` is the status of whatever
		// ran BEFORE: it made `false; eval '' '' ''` report 1 (eval-p.tst's
		// 'evaluating null operands'). This is the only thing run_source still decides
		// for itself, and it decides it OUTSIDE the loop rather than inside a copy of
		// one.
		//
		// Errors first, because a unit can be BOTH malformed and empty of commands,
		// and skipping it would swallow the diagnostic that ends the shell.
		if (!parsed.has_errors() && parsed.holds_no_command())
			continue;
		// The LAST unit of a forked `$( )` body ends the child, so its last command
		// may become the child (#289). `at` reaches the end only when nothing
		// executable is left; a trailing comment keeps it short, and that body
		// forks as before.
		if (claim_last && at >= source.size())
			claim_last_command(parsed, parsed.root());
		// And everything else is run_parsed's, which is the point of #74. The
		// syntax-error exit, `set -n`, pending traps, the interrupt unwind and
		// `set -e` all live there and are now reached by both readers instead of by
		// whichever copy last remembered to grow them.
		status = run_parsed(parsed, source_kind::nested);
		_state.forget_origin(parsed);
		if (_aborting && _source_depth != _abort_passes && abandons_line() && contain_abort())
			status = _state.last_status();
		// `status` and not `_state.last_status()`: run_parsed already re-reads the
		// state for every unwind it can take - so the two agree wherever the old loop
		// re-read - and it returns 2 for a syntax error, which is BEFORE any command
		// set a status. Re-reading here would have made `eval 'if'` exit with the
		// status of the command before it.
		if (_exit_requested || _flow != control_flow::normal)
			return status;
		// An interactive shell outlives the error, and the rest of the text is
		// not read, as in bash.
		if (parsed.has_errors()) [[unlikely]]
			return posix_error(status);
	}
	return status;
}

// The pathname $PATH gives for a dot script, or false when no directory on it
// holds a READABLE regular file of that name.
//
// Separate from search_path_for, which tests X_OK: POSIX says a dot script need
// not be executable, and dash sources a mode-644 file happily. Sharing the
// executable test would make `. lib.sh` fail on every library anyone ever wrote.
//
// A directory of the right name is SKIPPED rather than opened - dash reports
// `not found` for it - and the search does NOT fall back to the working
// directory when the path runs out. POSIX allows that fallback as an extension;
// dash does not do it, and doing it silently would make `. config` source a
// different file than the reference shell.
bool tree_walking_executor::search_path_for_dot(std::string_view name,
                                                tl::string& out) const {
	std::string_view path_value;
	if (!_state.lookup("PATH", path_value))
		path_value = "/usr/bin:/bin";
	size_t at = 0;
	while (at <= path_value.size()) {
		const size_t colon = path_value.find(':', at);
		const std::string_view dir = path_value.substr(
			at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		// An EMPTY entry means the current directory, the same rule the command
		// search itself follows.
		tl::string candidate{dir.empty() ? std::string_view{"."} : dir};
		candidate += '/';
		candidate.append(name);
		struct stat info {};
		if (stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
		    access(candidate.c_str(), R_OK) == 0) {
			out = std::move(candidate);
			return true;
		}
		if (colon == std::string_view::npos)
			break;
		at = colon + 1;
	}
	return false;
}

// Finds and runs a dot script. False when it could not be found or read, having
// reported it - the caller owns what that costs a non-interactive shell.
//
// POSIX XCU `.`: an operand CONTAINING A SLASH names the file directly, and one
// without a slash is searched for on $PATH. This simply fopen()ed the operand,
// which searched the working directory instead. dot-p.tst's 'dot script in $PATH'
// passed anyway, because the case sets `PATH=$PWD` and the two answers coincide
// there - a false pass, and with any other PATH lesh sourced a file dash refuses
// to find.
// zsh's failure to find or read a dot script: its words, status 127, and the
// shell carries on, as zsh's `.` is no special builtin outside sh emulation.
[[gnu::noinline]] bool tree_walking_executor::dot_not_found(std::string_view operand, int error, int& status) {
	// zsh lowers strerror's first letter.
	const char* reason = std::strerror(error);
	const char first = reason[0] >= 'A' && reason[0] <= 'Z' ? static_cast<char>(reason[0] - 'A' + 'a')
	                                                         : reason[0];
	report_zsh(".", "%c%s: %.*s", first, first == '\0' ? "" : reason + 1,
	           static_cast<int>(operand.size()), operand.data());
	status = 127;
	// posixbuiltins makes `.` POSIX's special builtin: not finding the script
	// ends a script, with status 1.
	if (_state.opts().on(zsh_opt::opt::posixbuiltins)) {
		status = 1;
		return false;
	}
	return _state.opts().on(zsh_opt::opt::errorabort);
}

// zsh's autocd, as zsh's execcmd decides it: only with the shell reading its
// commands from a terminal, only when the name is no command on $PATH, and
// only when it names a directory. Then it is `cd -- name`, and cd says why
// if that fails.
[[gnu::noinline]] bool tree_walking_executor::run_autocd(const char* name, int& status) {
	if (!_state.interactive())
		return false;
	if (std::strchr(name, '/') == nullptr) {
		_state.note_command_hash_write();
		if (_state.commands().remember(name, _state.search_path(), false) != nullptr)
			return false;
	}
	struct stat info{};
	if (::stat(name, &info) != 0 || !S_ISDIR(info.st_mode))
		return false;
	char cd[] = "cd";
	char dashes[] = "--";
	tl::string operand{name};
	char* cd_argv[] = {cd, dashes, operand.data(), nullptr};
	builtin_result result{};
	(void)try_run_builtin(_state, cd_argv, result, false);
	status = result.status;
	return true;
}

[[gnu::noinline]] bool tree_walking_executor::run_dot_script(std::string_view operand, int& status,
                                                               char* const* args, bool here_first) {
	tl::string path;
	if (operand.find('/') != std::string_view::npos) {
		if (!path_dirs_find(_state, operand, R_OK, path))
			path.assign(operand);
	} else if (here_first && ::access(tl::string{operand}.c_str(), R_OK) == 0) [[unlikely]] {
		// zsh's `source` looks in the current directory before $path.
		path.assign(operand);
	} else if ((_state.opts().shopts & shopt::kNoSourcePath) != 0 ||
	           !search_path_for_dot(operand, path)) {
		// bash looks in the current directory after $PATH, or, with shopt's
		// sourcepath off, only there.
		if (_state.current_emulation().shell == emulation::bash) {
			path.assign(operand);
		} else {
			if (_state.opts().on(zsh_opt::opt::zshdiagnostics)) [[unlikely]]
				return dot_not_found(operand, ENOENT, status);
			report(".: %.*s: not found",
			       static_cast<int>(operand.size()), operand.data());
			status = kDotNotFound;
			return false;
		}
	}
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd == -1) {
		// Not fatal to a bash script, `.` being special only in posix mode.
		if (_state.current_emulation().shell == emulation::bash) {
			report("%s: %s", path.c_str(), std::strerror(errno));
			status = 1;
			return !bash_posix();
		}
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics)) [[unlikely]]
			return dot_not_found(operand, errno, status);
		report(".: %s: %s", path.c_str(), std::strerror(errno));
		status = kDotNotFound;
		return false;
	}
	struct stat st {};
	const bool known = ::fstat(fd, &st) == 0;
	if (known && S_ISDIR(st.st_mode) && _state.current_emulation().shell == emulation::bash)
		[[unlikely]] {
		::close(fd);
		report(".: %.*s: is a directory", static_cast<int>(operand.size()), operand.data());
		status = 1;
		return true;
	}
	tl::string source;
	if (!read_whole(fd, known ? &st : nullptr, source)) [[unlikely]] {
		memory_limit_passed(".: ");
		status = _state.last_status();
		return true;
	}
	if (_state.like_zsh())
		note_value(source);
	else
		drop_nul_bytes(source);
	// A diagnostic inside the script names the SCRIPT, not `$0`, because the line
	// it carries is counted in the script (#61). bash and zsh both do this; dash
	// names $0 and then appends the path, which says the same thing at more length.
	// Handed to run_source rather than set here, so that the guard putting the
	// caller's position back puts its file back with it - see origin_guard.
	{
		// zsh names the file too, even from inside a function.
		const shell_state::command_origin caller = _state.command_origin_now();
		const call_frame_guard frame{_state, shell_state::call_frame::kind::file, path, caller};
		const argzero_guard zero{_state, operand};
		// `. file a b`: zsh and bash give the script its own positional
		// parameters for the run and put the caller's back; with none it sees
		// the caller's.
		const bool own_args = args != nullptr && args[0] != nullptr;
		if (own_args) [[unlikely]] {
			tl::vector<std::string_view> views;
			for (char* const* a = args; *a != nullptr; ++a)
				views.push_back(*a);
			_state.push_positional(std::span<const std::string_view>{views.data(), views.size()});
		}
		// bash's DEBUG trap stays outside the script, as outside a function.
		uint8_t hidden = _state.signals().call_traps() &
		                 (signal_state::kCallDebug | signal_state::kCallArguments);
		if ((hidden & signal_state::kCallArguments) != 0) [[unlikely]] {
			tl::string name{operand};
			char* const only[] = {name.data(), nullptr};
			_state.push_call_arguments(own_args ? args : only);
		}
		if (hidden != 0) [[unlikely]]
			hidden = hide_call_traps(hidden, 0);
		// A `break` in the file is not the caller's loop's in zsh.
		const int caller_loops = _loop_depth;
		const int caller_hidden = _hidden_loops;
		if (_state.like_zsh())
			_loop_depth = _hidden_loops = 0;
		++_state.dot_depth();
		status = run_source(source, /*echo_as_read=*/true, path);
		--_state.dot_depth();
		if (_state.current_emulation().shell == emulation::bash)
			_status_tested = 0;  // as after its eval
		if ((_state.signals().call_traps() & signal_state::kCallReturn) != 0) [[unlikely]]
			run_return_trap(status);
		_loop_depth = caller_loops;
		_hidden_loops = caller_hidden;
		if (hidden != 0) [[unlikely]]
			unhide_call_traps(hidden);
		if (own_args) [[unlikely]]
			_state.pop_positional();
	}
	// zsh's error abort stops at a dot script too, which returns 126: zsh's
	// `.` answers 128 minus SOURCE_ERROR (abort_to_eval). bash's subshell ends.
	const bool in_bash = _state.current_emulation().shell == emulation::bash;
	_dot_script_aborted = (!in_bash || abandons_line()) && contain_abort();
	if (_dot_script_aborted)
		status = in_bash ? 1 : 126;
	// A dot script is a RETURN BOUNDARY. POSIX XCU `return`: it returns from the
	// function OR the dot script that invoked it, whichever is innermost - so the
	// unwind stops at this one call and whatever invoked it carries on. dash and
	// zsh agree, and the two cases that distinguish it are return-p.tst's
	// 'returning from dot script, nested in another dot script' (the OUTER script
	// must go on to its last line) and 'returning from dot script, nested in
	// function' (the calling function must go on to its).
	//
	// Consumed HERE and not in run_source, which `eval` shares: `eval return`
	// inside a function returns from the FUNCTION - return-p.tst's 'returning out
	// of eval' - so eval must let the unwind through and only `.` may stop it.
	//
	// The status is left alone. `. ./script` where the script ends in `return 17`
	// reports 17, which run_source already returned as the last command's status.
	if (_flow == control_flow::return_from)
		_flow = control_flow::normal;
	return true;
}

// zsh's anonymous function: defined as `(anon)`, called at once with the
// words after it - its redirections around the call - and gone again. The
// call holds its own reference to the body, so a nested one replacing the
// name leaves this one running.
[[gnu::noinline]] int tree_walking_executor::run_anonymous_function(const tree& t, node_index n) {
	const node& self = t[n];
	static constexpr std::string_view kName{"(anon)"};
	_state.define_function(kName, t, t.child_of(self, 0), _state.current_sticky());
	if ((self.aux & syntax::kFunctionTraced) != 0) [[unlikely]]
		(void)_state.set_function_flags(kName, shell_state::function_traced_local, 0);
	tl::arena_blocks blocks{_pool};
	tl::arena_array<char*> argv{_pool, 8};
	char name[] = "(anon)";
	argv.push(name);
	tl::arena_array<saved_fd> saved{_pool, 4};
	bool redirected = false;
	if (self.children_count > 1) {
		const node_index call = t.child_of(self, 1);
		tl::arena_array<char*> words{_pool, 8};
		_expansion_error = false;
		_no_match = false;
		(void)build_argv(t, call, words, blocks, nullptr);
		// `() { cat $1 } <(ls)`: the body's commands hold the fd (#400).
		if (t.has_process_subs()) [[unlikely]]
			hand_process_subs_to_body();
		if (_expansion_error) {
			_state.unset_function(kName);
			return _no_match ? 1 : kExpansionError;
		}
		for (char* word : words)
			if (word != nullptr)
				argv.push(word);
		redirected = has_redirections(t, call);
		if (redirected) {
			flush_command_streams();
			if (!apply_redirections(t, call, &saved)) {
				restore_fds(saved);
				_state.unset_function(kName);
				return redirection_error_status();
			}
		}
	}
	argv.push(nullptr);
	// Traced as zsh traces it: a command named `'(anon)'`.
	if (_state.opts().trace) [[unlikely]] {
		const tl::arena_array<std::string_view> no_prefix{_pool, 1};
		trace_command(no_prefix, argv.data());
	}
	int status = 0;
	const auto note_words = [&] {
		if (!_keeps_last_argument)
			return;
		argv[0] = nullptr;  // with no argument `$_` is empty
		note_last_argument(argv);
		argv[0] = name;
	};
	note_words();
	(void)try_run_function(t, argv, status, nullptr);
	note_words();
	if (redirected) {
		flush_command_streams();
		restore_fds(saved);
	}
	_state.unset_function(kName);
	return status;
}

int tree_walking_executor::run_function_definition(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 0;
	if ((self.aux & syntax::kFunctionAnonymous) != 0) [[unlikely]]
		return run_anonymous_function(t, n);
	const uint32_t first_name = self.aux & syntax::kFunctionNameMask;
	// zsh's several names (`function a b`, `a b ()`): the words from the first
	// up to the `(` or the body's opening keyword, each defined.
	const uint32_t last_name = (self.aux & syntax::kFunctionSeveralNames) != 0
		? last_function_name(t, first_name)
		: first_name;
	for (uint32_t i = first_name; i <= last_name; ++i) {
		// Line continuations removed, like every other name: `f\<newline>unc () { ... }`
		// defines `func`, and the raw text registered a function whose name held a
		// backslash and a newline, so calling `func` reported "No such file or
		// directory" (quote-p.tst's 'line continuation in function definition').
		tl::arena_blocks blocks{_pool};
		const token& word = t.token_at(i);
		tl::string name{joined_text(t.text_of_token(word), blocks)};
		// zsh's name is a word like a command's: `function {a,b}_x {`, quoted
		// names, and `function ${=names} {` (#486).
		if ((word.flags & (syntax::flag_literal | syntax::flag_brace)) != syntax::flag_literal &&
		    _state.like_zsh()) [[unlikely]] {
			if (!define_expanded_functions(t, n, word, name.view()))
				return 1;
			continue;
		}
		// zsh expands the name: `function f$$ () { }` defines f and the pid.
		if (name.view().find_first_of("$`'\"\\") != std::string_view::npos) [[unlikely]] {
			if (!_state.like_zsh()) {
				const bool sh = _state.current_emulation().shell == emulation::sh;
				report(sh ? "%s: bad function name" : "`%s': not a valid identifier", name.c_str());
				if (sh && (!_state.interactive() || _state.is_command_string()))
					_exit_requested = true;  // a syntax error in dash
				return sh ? 2 : 1;
			}
			expander ex = make_expander();
			const std::string_view expanded = ex.expand_value(name.view(), value_context::assignment);
			if (expansion_failed(ex))
				return 1;
			name = tl::string{expanded};
		}
		if ((_state.opts().shopts & shopt::kPosix) != 0 &&
		    classify_builtin(_state, name.view()) == builtin_kind::special) [[unlikely]] {
			report("`%s': is a special builtin", name.c_str());
			return posix_error(2);
		}
		// Recorded in SHELL STATE, which COPIES the body into storage the function
		// owns (#234): `t` may be an `eval`'s or a dot script's tree, and dies with
		// it. A redefinition replaces - and frees - the previous body there.
		// Under `emulate X -c`, or inside a function that runs under one, the
		// definition takes that sticky emulation with it (#286).
		_state.define_function(name, t, t.child_of(self, 0), _state.current_sticky());
		if (kSpecialBuiltinNames.may_have(name) && !special_builtins_fatal() &&
		    classify_builtin(_state, name) == builtin_kind::special) [[unlikely]]
			_special_shadowed = true;
		if ((self.aux & syntax::kFunctionTraced) != 0) [[unlikely]]
			(void)_state.set_function_flags(name, shell_state::function_traced_local, 0);
		if (_state.current_emulation().shell == emulation::bash) [[unlikely]] {
			const uint32_t from = t.token_at(i).offset;
			const uint32_t to = t.span_of(t[t.child_of(self, 0)]).offset;
			const std::string_view between =
				from < to ? t.source().substr(from, to - from) : std::string_view{};
			const shell_state::function_definition* const made = _state.lookup_function(name);
			if (made != nullptr && made->owner != nullptr &&
			    between.find('\n') != std::string_view::npos)
				made->owner->set_name_above(static_cast<uint32_t>(
					std::count(between.begin(), between.end(), '\n')));
		}
	}
	return 0;
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::define_expanded_functions(
	const tree& t, node_index n, const token& word, std::string_view text) {
	expander ex = make_expander(!_state.opts().no_glob);
	tl::arena_array<std::string_view> names{_pool, 8};
	if (ex.expand_name_word(word, text, names) != expansion_status::ok || expansion_failed(ex))
		return false;
	const node& self = t[n];
	for (const std::string_view name : names) {
		_state.define_function(name, t, t.child_of(self, 0), _state.current_sticky());
		if (!special_builtins_fatal() && classify_builtin(_state, name) == builtin_kind::special)
			_special_shadowed = true;
		if ((self.aux & syntax::kFunctionTraced) != 0)
			(void)_state.set_function_flags(name, shell_state::function_traced_local, 0);
	}
	return true;
}

// No stack for another level, whatever mix of functions, `eval`s, dot scripts,
// traps and groups used it up. It ends as FUNCNEST's limit does, and not as the
// `eval` limit, which fails one `eval` and goes on: `f() { eval f; eval f; }`
// would come back here from every level, twice from each.
[[gnu::cold, gnu::noinline]] int tree_walking_executor::out_of_stack() {
	report("%s", kOutOfStack);
	return unwind_for_stack();
}

[[gnu::cold, gnu::noinline]] int tree_walking_executor::unwind_for_stack() {
	stack_room::g_ended = false;
	_state.set_last_status(1);
	if (!_state.interactive())
		_exit_requested = true;
	else
		abandon_line(1);
	return 1;
}

// FUNCNEST's message. zsh names the function being entered, at its
// caller's line, and gives no line when it is 0, as its zwarning does.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::report_funcnest(const char* name) const {
	if (!_state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		report("%s: maximum nested function level reached; increase FUNCNEST?", name);
		return;
	}
	const shell_state::call_frame& frame = _state.naming_frame();
	const uint32_t line = _state.where().line;
	if (line > frame.line_base)
		std::fprintf(stderr, "%s:%u: ", name, line - frame.line_base);
	else
		std::fprintf(stderr, "%s: ", name);
	std::fputs("maximum nested function level reached; increase FUNCNEST?\n", stderr);
}

// A call to a function with a sticky emulation or a flag, or made inside a
// `functions -T` trace. `functions -t` (zsh's PM_TAGGED) runs the body under
// xtrace; `-T` (PM_TAGGED_LOCAL) traces the body and the anonymous functions
// in it, and no named function it calls that is not traced itself, which
// `_local_trace` says. Out of line: most calls have none of it.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::enter_flagged_function(
	const shell_state::function_definition& target, const char* name, uint32_t& caller_sticky,
	bool& sticky, int& caller_trace) {
	if (target.sticky != 0) {
		caller_sticky = _state.current_sticky();
		sticky = target.sticky != caller_sticky;
		if (sticky)
			_state.install_sticky(target.sticky);
	}
	// bash's `declare -ft` is about traps, not about xtrace (hide_call_traps).
	if (_state.current_emulation().shell == emulation::bash)
		return;
	if ((target.flags & (shell_state::function_traced | shell_state::function_traced_local)) != 0) {
		if (!_state.opts().trace) {
			caller_trace = 0;
			_state.mutable_opts().trace = true;
		}
		_local_trace = (target.flags & shell_state::function_traced_local) != 0;
	} else if (_local_trace && std::string_view{name} != "(anon)") {
		caller_trace = 1;
		_state.mutable_opts().trace = false;
		_local_trace = false;
	}
}

// One more than the line a traced call of a function whose body is not `{ }`
// reports - its caller's, as zsh's `+f:4> g` - and 0 for a `{ }` body.
[[gnu::cold, gnu::noinline]] uint32_t tree_walking_executor::traced_fixed_line(
	const shell_state::function_definition& target) const {
	if ((*target.tree)[target.body].kind == node_kind::brace_group)
		return 0;
	return _state.naming_frame().relative(_state.where().line) + 1;
}

bool tree_walking_executor::try_run_function(const tree& t, tl::arena_array<char*>& argv,
                                             int& status,
                                             const shell_state::function_definition* known,
                                             const char* zero_name) {
	const shell_state::function_definition* found =
		known != nullptr ? known : _state.lookup_function(argv[0]);
	if (found == nullptr)
		return false;
	// A COPY, taken before the body runs: the body may define a function, and an
	// insertion rehashes the table the pointer above points into. `f() { g() { :; }; }`
	// is that case, and the tree pointer read afterwards would be a dead one.
	//
	// The copy is also a REFERENCE (#234): `f() { f() { :; }; echo; }` replaces f
	// while f's old body is still running, and this is what keeps that body alive
	// until the call is done with it. An increment, not an allocation.
	const shell_state::function_definition target = *found;
	// A body that asks which process it is in gets one, from a `$( )` or a
	// `( )` that has none (#417).
	if ((target.flags & shell_state::function_reads_pid) != 0 && lazy_layer() &&
	    fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]] {
		status = _state.last_status();
		return true;
	}
	const shell_state::command_origin caller = _state.command_origin_now();
	// `f <(ls)`: the body's commands hold the fd (#400), and the list that
	// called f finishes it once f is over. Only a tree with one in it - the
	// caller's, which holds the call's words - can have started one, so a call
	// from any other reads the tree's bit and nothing else.
	if (t.has_process_subs()) [[unlikely]]
		hand_process_subs_to_body();

	// zsh's FUNCNEST (#269), and zsh's words. The depth is this PROCESS's, and a
	// subshell is a fork that inherits it, so `f() { x=$(f); }` stops at the limit
	// too instead of forking until fork fails - which is what zsh does.
	//
	// A non-interactive shell EXITS, as zsh's does: returning 1 and carrying on
	// let `f() { f; f; }` make 2^500 calls. An interactive one ABANDONS THE LINE
	// and is back at the prompt with `$?` at 1 - measured on zsh 5.9 over a pty:
	// `f() { f; f; }; f; echo same-line` prints the message and nothing else, and
	// `echo $?` then prints 1.
	if (_function_depth >= _state.function_nest_limit()) [[unlikely]] {
		report_funcnest(argv[0]);
		status = 1;
		if (!_state.interactive())
			_exit_requested = true;
		else
			abandon_line(status);
		return true;
	}
	// `f() g` has no list for run_command_list to ask in (#485).
	if (stack_room::low()) [[unlikely]] {
		status = out_of_stack();
		return true;
	}

	// POSIX: the positional parameters are REPLACED for the duration of the call
	// and restored afterwards. $0 is not replaced - it stays the shell's name.
	// A frame pushed on the positional stack (#350 stage 3): the arguments'
	// bytes are copied in, nothing is allocated once the stack is warm, and the
	// caller's frame below it is neither moved nor copied.
	_state.push_positional(argv.data() + 1);
	// `$_` is the call's last word again once the body is over.
	size_t last_argument = SIZE_MAX;
	if (_keeps_last_argument) [[unlikely]] {
		last_argument = _prefix_saves.size();
		_prefix_saves.push_back(_state.save_value("_"));
	}

	++_function_depth;
	// A function call is a BOUNDARY for `break` and `continue`: the loops the
	// CALLER is inside are not loops this body is inside. dash says so twice over -
	// `while true; do f() { break; }; f; echo in; break; done` prints `in`, so the
	// callee's break does not break the caller's loop, and `f() { for i in 1 2; do
	// break 3; done; }` called from a loop does not either, so the level does not
	// travel out with it. lesh broke the caller's loop in both, which is zsh's
	// dynamic answer rather than the POSIX floor's (ADR-0001).
	//
	// Saved and restored rather than just zeroed: a function called FROM a loop
	// body must leave the caller's own count intact, or the loop it returns into
	// would think it was outermost.
	const int caller_loops = _loop_depth;
	const int caller_hidden = _hidden_loops;
	// zsh's nolocalloops, outside the sh and bash presets: the callers' loops
	// stay this body's, so its `break` breaks them. Under localloops they are
	// hidden, and a `break` that reaches one stops at the end of the call.
	const emulation shell = _state.current_emulation().shell;
	const bool zsh_loops = shell != emulation::sh && shell != emulation::bash;
	const bool local_loops = !zsh_loops || _state.opts().on(zsh_opt::opt::localloops);
	if (local_loops) {
		_hidden_loops = zsh_loops ? caller_hidden + caller_loops : 0;
		_loop_depth = 0;
	}
	const uint32_t caller_floor = _errreturn_floor;
	_errreturn_floor = _errexit_suppressed;
	// A call is a SCOPE for `local` (#285): whatever the body hid is put back
	// when it returns, by however the body ended.
	_state.enter_function_scope();
	if (_call_notes != 0) [[unlikely]]
		take_call_notes(argv);
	// zsh's getopts frame, by the caller's posixbuiltins; put back after the
	// call's locals, so a `local OPTIND` is gone before the caller's returns.
	shell_state::optind_frame optind;
	if (!_state.opts().on(zsh_opt::opt::posixbuiltins) &&
	    _state.current_emulation().shell != emulation::bash)
		_state.enter_optind_frame(optind);
	// STICKY EMULATION (#286): a function defined under `emulate X -c` runs
	// under X, unless the caller already is in that same sticky emulation, and
	// every option comes back when it returns. Inside the scope, so the
	// install is a write this call saves the options for.
	uint32_t caller_sticky = 0;
	bool sticky = false;
	// `functions -t` (zsh's PM_TAGGED): the body runs under xtrace, and the
	// caller's setting comes back when it returns.
	//
	// `functions -T` (PM_TAGGED_LOCAL) traces the body and the anonymous
	// functions in it, and no named function it calls that is not traced
	// itself; `_local_trace` says the trace is that one.
	int caller_trace = -1;
	const bool caller_local = _local_trace;
	if (((target.sticky | target.flags) != 0) | caller_local) [[unlikely]]
		enter_flagged_function(target, argv[0], caller_sticky, sticky, caller_trace);
	// bash's DEBUG, ERR and RETURN traps stay outside the body (#428, #469).
	uint8_t hidden = _state.signals().call_traps();
	if ((hidden & signal_state::kCallArguments) != 0) [[unlikely]]
		_state.push_call_arguments(argv.data() + 1);
	if (hidden != 0) [[unlikely]]
		hidden = hide_call_traps(hidden, (target.flags & shell_state::function_traced) != 0
			                                 ? signal_state::kCallDebug | signal_state::kCallReturn
			                                 : 0);
	{
		// zsh names the function and counts lines from its definition - except
		// for a body that is not `{ }`, which reports its caller's line.
		const uint32_t fixed_line = _state.opts().trace ? traced_fixed_line(target) : 0;
		call_frame_guard frame{_state, shell_state::call_frame::kind::function, argv[0], caller};
		frame.now().line_base = target.tree->first_line();
		frame.now().fixed_line = fixed_line;
		frame.now().function = &target;
		const argzero_guard zero{_state, zero_name != nullptr ? zero_name : argv[0]};
		// A `{ }` body without redirections is its list: what it would
		// record in $pipestatus the call records over (#421).
		const tree& body = *target.tree;
		const node& outer = body[target.body];
		if ((hidden & kDebugInBody) != 0 && debug_before_body(body, target.body)) [[unlikely]]
			status = _state.last_status();
		else
			status = outer.kind == node_kind::brace_group &&
		                 (outer.flags & syntax::redirected) == 0 && outer.children_count != 0
		             ? run_node(body, body.child_of(outer, 0))
		             : run_node(body, target.body);
		if ((_state.signals().call_traps() & signal_state::kCallReturn) != 0) [[unlikely]]
			run_return_trap(status);
	}
	if (hidden != 0) [[unlikely]]
		unhide_call_traps(hidden);
	// Said where the caller is, as zsh says it.
	if (local_loops && _hidden_loops > 0 &&
	    (_flow == control_flow::break_loop || _flow == control_flow::continue_loop)) [[unlikely]] {
		_state.restore_command_origin(caller);
		report_zsh({}, "`%s' active at end of function scope",
		           _flow == control_flow::break_loop ? "break" : "continue");
	}
	const bool restored = _state.leave_function_scope(sticky);
	if (sticky) [[unlikely]]
		_state.set_current_sticky(caller_sticky);
	if (caller_trace >= 0) [[unlikely]]
		_state.mutable_opts().trace = caller_trace == 1;
	_local_trace = caller_local;
	_state.leave_optind_frame(optind);
	_loop_depth = caller_loops;
	_hidden_loops = caller_hidden;
	_errreturn_floor = caller_floor;
	--_function_depth;

	// `return` unwinds to here and no further. The control_flow machinery has been
	// wired since #24 with nothing to unwind; this is what it was waiting for.
	if (_flow == control_flow::return_from) {
		_flow = control_flow::normal;
		_returned_depth = _function_depth;
	}
	// And so does a `break n` whose level outlived the loops inside the body: with
	// no loop here to consume it, it would break the CALLER's loop - which is
	// what zsh's nolocalloops does, so there it travels on.
	if (local_loops &&
	    (_flow == control_flow::break_loop || _flow == control_flow::continue_loop))
		_flow = control_flow::normal;

	_state.pop_positional();
	if (last_argument != SIZE_MAX) [[unlikely]]
		restore_prefix(last_argument);
	// The call replaced or unset the function it was running, so the body goes
	// when `target` does. Where the shell says it is was left inside that body;
	// it goes back to the call, which is where it is (#234).
	if (target.last_reference()) {
		_state.forget_source(target.tree->source());
		_state.restore_command_origin(caller);
	}
	// zsh's endtrapscope: an EXIT trap this call set runs now, in the caller,
	// so a `return` in it returns from the caller.
	if (restored) [[unlikely]]
		run_function_exit_trap(status);
	// A function CALL is a command in its own right, so `set -e; f` exits when the
	// body's last list short-circuited. The exemption stops at the call boundary;
	// a ZERR trap that ran for the body's last command does not, except in bash,
	// where the call is a command that failed too.
	if (_status_tested != 0) [[unlikely]]
		_status_tested = zsh_loops ? _status_tested & kZerrDone : 0;
	return true;
}

// `( x ) &` and `( x ) | y`: one subshell for the two forks they ask for.
static bool is_plain_subshell(const tree& t, node_index n) noexcept {
	while (t[n].children_count == 1 &&
	       (t[n].kind == node_kind::compound_list || t[n].kind == node_kind::and_or ||
	        t[n].kind == node_kind::pipeline))
		n = t.child_of(t[n], 0);
	// `( x ) >f` is a group around the subshell itself, not around a list.
	if (t[n].kind == node_kind::brace_group && t[n].children_count > 1)
		n = t.child_of(t[n], 0);
	return t[n].kind == node_kind::subshell;
}

// THE LAST COMMAND A FORKED CHILD RUNS MAY BECOME THE CHILD (#306). `cmd &` and
// `( cmd )` used to fork a subshell that forked `cmd` again, so `$!` named the
// subshell: `kill $!` killed it and left the command holding its pipes. dash,
// bash and zsh exec the last command in place, and so does this.
//
// Found here by walking the body's tail - the last command of a list, the right
// operand of `&&`/`||`, the body of a brace group, and a nested `( )` - and
// nothing else: a loop runs its body again, and `!` and a pipeline have work
// after it. A forked `$( )` body claims the last command of its last line
// (#289), so `x=$(a; b)` forks once rather than twice. The answer is a NODE, so a function body, an `eval` or a trap
// action, which are other trees or other nodes, can never match it.
//
// An `if` or a `case` is claimed WHOLE (#307): which branch is last is known
// only once its condition or pattern has run, so run_if and run_case claim the
// tail of the branch they take when they are the claimed node themselves. dash
// passes EV_EXIT down both the same way; a function call does not (dash's
// evalfun drops it), so `( f )` still forks.
//
// A brace group's redirections are applied in this process before its body
// runs, so a command exec'd from inside it inherits them exactly as a command
// forked from inside it did - and nothing is left to restore.
void tree_walking_executor::claim_last_command(const tree& t, node_index body,
                                               bool shells_own) noexcept {
	node_index n = body;
	while (n != syntax::no_node) {
		const node& self = t[n];
		if (self.kind == node_kind::simple_command || self.kind == node_kind::subshell ||
		    self.kind == node_kind::if_clause || self.kind == node_kind::case_clause)
			break;
		if (self.children_count == 0)
			n = syntax::no_node;
		else if (self.kind == node_kind::compound_list || self.kind == node_kind::program)
			n = t.child_of(self, self.children_count - 1);
		else if (self.kind == node_kind::and_or)
			n = t.child_of(self, 1);
		else if (self.kind == node_kind::brace_group)
			n = t.child_of(self, 0);
		else
			n = syntax::no_node;
	}
	_last_tree = n == syntax::no_node ? 0 : t.serial();
	_last_node = n;
	_claim_is_shells = shells_own;
}

// Checked when the command is reached, not when it was claimed: `( trap 'echo
// x' EXIT; cmd )` sets its trap on the way there, and a trap is the shell's to
// run - EXIT after the command, any other one when its signal arrives - so the
// command forks as before. dash's `have_traps()` is the same test.
bool tree_walking_executor::may_replace_child(const tree& t, node_index n) const {
	// Not while a process substitution is pending (#400): the child that
	// became the command could not wait for a `>(...)` or remove an `=(...)`
	// file after it. One an operand of the command's own redirections names is
	// not started yet, and is the child's, as in zsh.
	// Nor while `zsystem flock` holds a lock, which the exec would let go.
	return is_claimed(t, n) && !_state.signals().any_handler() && _process_subs.empty() &&
	       (_state.zsh_tables_or_null() == nullptr || _state.zsh_tables_or_null()->locks.empty()) &&
	       !(_claim_is_shells && shell_has_more_to_do());
}

// THE SHELL ITSELF IS ABOUT TO END (#420), and what it would still do on the way
// out keeps it alive: zsh's zshexit hook (zsh execs past it and the hook never
// runs; lesh keeps it), an interactive shell's next prompt, job control's
// terminal and groups, and a session's deferred EXIT trap. A forked child does
// none of these. Asked when the command is reached, so `set -m; cmd` and
// `zshexit() { ...; }; cmd` count.
bool tree_walking_executor::shell_has_more_to_do() const noexcept {
	return _state.interactive() || _state.opts().monitor || _defer_exit_trap ||
	       _state.has_hook(shell_state::hook_function::zshexit);
}

namespace {
// POSIX: an asynchronous command's stdin is /dev/null unless redirected, so a
// background job cannot steal the terminal's input. Called in the child, before
// the command's own redirections, which may still replace it.
void stdin_from_dev_null() noexcept {
	const int devnull = open("/dev/null", O_RDONLY);
	if (devnull != -1) {
		dup2(devnull, STDIN_FILENO);
		close(devnull);
	}
}
} // namespace

// `zpty`'s command, in the process made for it: a subshell with no jobs of the
// shell's and no terminal to hand over.
void tree_walking_executor::run_pty_command(std::string_view source) {
	_state.set_forms_process_groups(false);
	_state.enter_subshell(/*pipeline_stage=*/true);
	_state.fork_is_the_subshell();
	_state.become_a_shell();
	(void)own_jobs();
	_exit_trap_ran = false;
	int status = run_source(source, false, {}, false, /*whole=*/true);
	int from_trap = 0;
	if (run_exit_trap(from_trap))
		status = from_trap;
	std::fflush(nullptr);
	_exit(status);
}

// Runs a list in the background. POSIX: the shell does NOT wait, and the status
// is zero regardless of what the command eventually does.
int tree_walking_executor::run_async(const tree& t, node_index n) {
	if (t[n].children_count == 0)
		return 0;
	// A job's output is the capture's and its pid the subshell's (#331 phase 4).
	if (lazy_layer() && fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]]
		return 0;
	// `a | b &` forks its stages from HERE (#307), as dash does: a subshell
	// between the shell and the pipeline would be `$!`, and `kill $!` would
	// reach neither stage. Anything else - `a | b && c &`, `! a | b &` - is a
	// list with work after the pipeline, and runs in a subshell of its own.
	if (!_disowned.empty()) [[unlikely]]
		reap_disowned();
	const bool disown = t[n].aux != 0;  // kAsyncDisown
	// zsh's `set +m` at a prompt: lesh's job control stays on (ADR-0015), but this job
	// begins without it, in the shell's group and out of Ctrl-C's reach (#541).
	struct uncontrolled {
		shell_state& state;
		const bool was;
		~uncontrolled() { state.set_forms_process_groups(was); }
	} const job_control{_state, _state.forms_process_groups()};
	if (_state.like_zsh() && !_state.opts().job_notices)
		_state.set_forms_process_groups(false);
	// `%1 &` is `bg %1`.
	if (t.text_of(t[t.child_of(t[n], 0)]).starts_with('%') &&
	    _state.current_emulation().shell != emulation::sh) [[unlikely]]
		if (const int status = background_by_name(t, t.child_of(t[n], 0)); status >= 0)
			return status;
	// bash's DEBUG trap for `cmd &` runs here, in the parent (#428).
	if ((_state.signals().debug_trap() & signal_state::kDebugNode) != 0 &&
	    t[t.child_of(t[n], 0)].kind != node_kind::pipeline) [[unlikely]] {
		if (debug_before_fork(t, t.child_of(t[n], 0)))
			return _state.last_status();
	}
	if (t[t.child_of(t[n], 0)].kind == node_kind::pipeline) {
		_disowns_job = disown;
		const int status = run_pipeline(t, t.child_of(t[n], 0), /*background=*/true);
		_disowns_job = false;
		return status;
	}

	std::fflush(nullptr);
	const pid_t pid = fork_child();
	if (pid == -1) {
		report_no_process(errno);
		return 1;
	}
	if (pid == 0) {
		// POSIX XCU 2.11: with job control disabled, an asynchronous command has
		// SIGINT and SIGQUIT ignored, and reads /dev/null. SIG_IGN survives exec,
		// which carries the rule into a job that replaces itself. Under job
		// control the job is out of the keyboard's reach in its own group, and one
		// that reads the terminal stops until `fg` (#275).
		const bool controlled = _state.forms_process_groups();
		join_job(0, /*foreground=*/false, 0);
		_state.enter_subshell();
		if (!controlled) {
			begin_without_job_control();
			stdin_from_dev_null();
		}
		_exit_trap_ran = false;
		claim_last_command(t, t.child_of(t[n], 0));
		if (is_plain_subshell(t, t.child_of(t[n], 0)))
			_state.fork_is_the_subshell();
		int status = run_node(t, t.child_of(t[n], 0));
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		_exit(status);
	}

	place_in_group(pid, pid);
	// Remembered so `wait` can reap it, and so it is not left as a zombie.
	if (disown) [[unlikely]]
		_disowned.push_back(pid);
	else
		start_job(t, t.child_of(t[n], 0), {&pid, 1});
	// `!` is not a NAME, so nothing can have made it readonly and the refusal path
	// is unreachable here.
	std::ignore = _state.set("!", tl::decimal(pid));
	return 0;
}

int tree_walking_executor::run_subshell(const tree& t, node_index n) {
	// THE LAST THING A CHILD RUNS NEEDS NO CHILD OF ITS OWN (#306): `( ( cmd ) )`,
	// `( cmd ) &` and `( cmd ) | x` run the body in the process that already is
	// a subshell, since nothing after it could see what the body changes. Its
	// last command is claimed in turn, so `cmd` replaces that process. The traps
	// reset as a fork's would - none of them is a handler, or this would not be
	// reached - and the terminal and the group are already what this child has.
	//
	// AND THE SUBSHELL'S EXIT TRAP RUNS HERE, as the subshell's own exit, not
	// when the process ends: by then the redirections around the `( )` - and
	// any brace group's, `if`'s or `case`'s that hold it - are restored, so
	// `(trap 'echo foo' EXIT) >/dev/null` at the end of `-c` printed `foo`
	// (trap-p.tst:172, #420). Once run it does not run again at exit; the
	// shell's own EXIT trap cannot be set, or this would not be reached.
	//
	// Inside a layered `$( )` the `( )` is one layer more (#331 phase 3): its
	// output must reach the capture's sink, and nothing in there forks. So is
	// one inside a layered `( )` (phase 6), and for a reason that comes before
	// the claim below: this process is the shell, not a child to replace.
	if (_capture_layers != 0 || lazy_layer()) [[unlikely]]
		return run_subshell_in_layer(t, n);
	if (may_replace_child(t, n)) {
		_state.enter_subshell();
		_exit_trap_ran = false;
		int status = 0;
		if (t[n].children_count > 0) {
			claim_last_command(t, t.child_of(t[n], 0));
			status = run_node(t, t.child_of(t[n], 0));
		}
		_status_tested = false;
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		return status;
	}
	// With no terminal to hand over, the body runs in a layer of this process
	// instead (#331 phase 6): see subshell_fits_layer.
	if (subshell_fits_layer() && !_state.needs_own_process(t.text_of(t[n]))) {
		if (const int status = run_subshell_as_layer(t, n); status != kLayerRefused)
			return status;
	}
	return run_subshell_forked(t, n);
}

// `body` in a child of its own that the shell waits for as one job.
template <class Body>
int tree_walking_executor::run_in_foreground_child(const tree& t, node_index n, Body body) {
	// A separate execution environment whose changes do not escape. Forking gives
	// that for free: the child mutates its own copy of shell state.
	std::fflush(nullptr);
	refresh_jobs();
	keyboard_relay relay;
	pid_t beside = 0;
	if (hands_over_terminal()) {
		relay.begin(_state.signals(), _state.tty_fd());
		beside = join_stage();
	}
	const pid_t shell = ::getpid();  // take_terminal_in_child
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		if (beside != 0) [[unlikely]]
			reclaim_terminal();
		return 1;
	}
	if (pid == 0) {
		// ONE JOB, whatever it runs (#275): the group and the terminal are the
		// subshell's, for `(read x)` as for `(nvim .; :)`, and Ctrl-Z stops all
		// of it. Before enter_subshell, which drops the terminal.
		join_job(beside, /*foreground=*/true, shell);
		// POSIX: a subshell resets traps to default, except those set to ignore.
		_state.enter_subshell();
		// bash's and dash's `( jobs )` has none to list.
		if (!_state.like_zsh()) {
			(void)own_jobs();
			_outer_jobs = nullptr;
		}
		// The subshell gets its own EXIT trap, and the flag must be cleared for it:
		// a subshell forked from INSIDE the parent's EXIT trap inherits a raised
		// flag and would skip its own. `trap '(trap "echo x" EXIT)' EXIT` is exactly
		// that shape.
		_exit_trap_ran = false;
		int status = body();
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		finish_orphan_writers();
		_exit(status);
	}
	place_in_group(pid, beside != 0 ? beside : pid);
	relay.to(beside != 0 ? beside : pid);
	pass_missed_interrupt(&pid, 1);
	int wait_status = 0;
	// A `( )` is a foreground job, so it reaps like one (#158 decision 5):
	// Ctrl-Z ends this wait.
	(void)reap(pid, foreground_flags(), &wait_status);
	relay.end();
	// The same two debts the simple-command and pipeline waits pay, in the same
	// order (#158 decisions 2 and 3, #160). `(nvim .); read x` needs the first for
	// the reason `nvim .; read x` does, and the second is what keeps `(sleep 5);
	// echo after` from printing `after` after a Ctrl-C.
	//
	// The keyboard's SIGINT reached the subshell with its command, and it died
	// of it: this note fires as it does for a command.
	reclaim_terminal();
	note_interrupt_after_handoff(wait_status);
	return foreground_result(t, n, pid, wait_status);
}

bool tree_walking_executor::reader_may_be_a_job() const noexcept {
	return hands_over_terminal() && _line_tree != nullptr && _callback_depth == 0 &&
	       !nested_in_extension() && _capture_layers == 0 && !in_layer() &&
	       _state.captured_output() == nullptr;
}

void tree_walking_executor::offer_stop_to_reader(const tree& t, node_index n, const char* name) {
	withdraw_stop();
	const bool in_stage = _stage_job != nullptr && !_stage_job->in_child;
	if (!(in_stage ? stage_can_stop() : reader_may_be_a_job()) || !extension_is_reader(_state, name))
		return;
	_reader.offer = {this, [](void* self) { static_cast<tree_walking_executor*>(self)->stop_reader(); },
	                 [](void* self, int status) {
		                 static_cast<tree_walking_executor*>(self)->leave_reader(status);
	                 }};
	_reader.tree = &t;
	_reader.node = n;
	_reader.name = name;
	offer_stop(&_reader.offer);
}

void tree_walking_executor::stop_reader() {
	if (_stage_job != nullptr && !_stage_job->in_child) {
		(void)stop_reader_in_stage();
		return;
	}
	// What is written so far is written once. An output that fails is for the
	// builtin's next write to find.
	if (!reader_may_be_a_job() || std::fflush(nullptr) != 0)
		return;
	keyboard_relay relay;
	relay.begin(_state.signals(), _state.tty_fd());
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		return;
	}
	if (pid == 0) {
		// It has stopped itself in fork_for_keys, and goes on here. Without the
		// terminal: `fg` hands that over, and `bg` does not.
		join_job(0, /*foreground=*/false, 0);
		_state.enter_subshell();
		_exit_trap_ran = false;
		goes_on_as_a_job();
		return;
	}
	place_in_group(pid, pid);
	relay.to(pid);
	int wait_status = 0;
	(void)reap(pid, foreground_flags(), &wait_status);
	relay.end();
	_reader.pid = pid;
	_reader.wait_status = wait_status;
	reader_went_to_a_job();
}

void tree_walking_executor::leave_reader(int status) {
	flush_command_streams();
	if (drop_unwritable_output(_reader.name, *_reader.tree, _reader.node) != 0)
		status = 1;
	_exit(status);
}

int tree_walking_executor::run_subshell_forked(const tree& t, node_index n) {
	const int status = run_in_foreground_child(t, n, [&] {
		if (t[n].children_count == 0)
			return 0;
		claim_last_command(t, t.child_of(t[n], 0));
		return run_node(t, t.child_of(t[n], 0));
	});
	// A subshell is a command in its own right: `set -e; (false && echo a)` exits
	// even though the same list would not inside a brace group.
	_status_tested = false;
	return status;
}

namespace {

// The array operands a command published (#285), dropped when the command is
// over - run, refused, or handed to a subshell - so none outlives it. Only the
// ones whose name is a string of THIS argv: a command run in-process while
// another's operands wait (a `$(echo)` in a redirection) leaves those alone.
class operand_scope : private unwind_canary::guard {
public:
	operand_scope(shell_state& state, const tl::arena_array<char*>& argv) noexcept
		: _state(state), _argv(argv) {}
	operand_scope(const operand_scope&) = delete;
	operand_scope& operator=(const operand_scope&) = delete;
	~operand_scope() {
		if (!_state.declaration_operands().empty()) [[unlikely]]
			_state.drop_operands({_argv.data(), _argv.size()});
	}

private:
	shell_state& _state;
	const tl::arena_array<char*>& _argv;
};

} // namespace

// The `noglob`s among the first `words` fields, which are precommand modifiers,
// dropped in place. One behind a `builtin` lets go of it, as `builtin -` does.
[[gnu::noinline]] static void drop_noglobs(tl::arena_array<std::string_view>& fields,
                                           uint32_t words) {
	size_t kept = 0;
	for (size_t i = 0; i < fields.size(); ++i) {
		if (i >= words || fields[i] != "noglob")
			fields[kept++] = fields[i];
		else if (kept != 0 && fields[kept - 1] == "builtin")
			--kept;
	}
	fields.truncate(kept);
}

// Whether the field at `at` is read as a modifier: every one before it is, and
// none of them is a function's name.
[[gnu::cold]] bool tree_walking_executor::is_modifier_at(
	const tl::arena_array<std::string_view>& fields, size_t at) const {
	for (size_t i = 0; i <= at; ++i) {
		const std::string_view word = fields[i];
		if ((word != "noglob" && word != "-" && word != "builtin" && word != "exec") ||
		    ((i == 0 || fields[i - 1] != "builtin") && _state.has_function(word)))
			return false;
	}
	return true;
}

// zsh's answer to `noglob >f`, where a `>f` alone would run $NULLCMD.
[[gnu::cold]] int tree_walking_executor::no_command_to_redirect() {
	report_zsh({}, "redirection with no command");
	_expansion_error = true;
	_no_match = true;
	return abort_to_eval();
}

// How many of the command's words are its precommand modifiers up to the last
// `noglob` the parser found (kSimpleNoglob). A function named like one of them is
// called instead, as in zsh, and what follows it is its operands.
[[gnu::noinline]] uint32_t tree_walking_executor::noglob_words(const tree& t,
                                                              const node& self) const {
	const uint32_t marked = self.aux >> syntax::kSimpleNoglobShift;
	uint32_t words = 0;
	uint32_t found = 0;
	for (uint32_t i = 0; words < marked; ++i) {
		const node& w = t[t.child_of(self, i)];
		if (w.kind != node_kind::word)
			continue;
		const std::string_view name = t.text_of(w);
		if (_state.has_function(name))
			break;
		++words;
		if (name == "noglob")
			found = words;
	}
	return found;
}

namespace {
// Whether a word follows child `i`: what stands before it is a prefix.
[[gnu::cold]] bool names_command_after(const tree& t, const node& self, uint32_t i) noexcept {
	while (++i < self.children_count)
		if (t[t.child_of(self, i)].kind == node_kind::word)
			return true;
	return false;
}
} // namespace

bool tree_walking_executor::build_argv(const tree& t, node_index n,
                                       tl::arena_array<char*>& argv,
                                       tl::arena_blocks& blocks,
                                       tl::arena_array<std::string_view>* assignments) {
	const node& self = t[n];

	// zsh's `noglob` precommand modifier: the words after it are not globbed,
	// and the word itself is dropped. A literal word, as zsh's parser sees it.
	uint32_t noglobs = 0;
	// The parser marked it: one bit, where looking cost every command.
	if ((self.aux & syntax::kSimpleNoglob) != 0) [[unlikely]]
		noglobs = noglob_words(t, self);
	// The runner is passed here, so a command substitution inside a word reaches
	// this same executor. That is what makes `echo $(echo $(echo x))` work.
	expander ex = make_expander(noglobs == 0 && !_state.opts().no_glob);
	// Every field NUL-terminated in the expander's blocks, so argv points at
	// the fields themselves below (#326).
	ex.terminate_fields();
	tl::arena_array<std::string_view> fields{_pool, 8};
	// The two fields the expander does not make, copied NUL-terminated here.
	const auto terminated = [&blocks](std::string_view bytes) {
		char* block = blocks.take(bytes.size() + 1, 1);
		std::memcpy(block, bytes.data(), bytes.size());
		block[bytes.size()] = '\0';
		return std::string_view{block, bytes.size()};
	};

	// POSIX 2.9.1's declaration utility: an `export`/`readonly` operand in
	// `NAME=value` form is an assignment and is expanded as one. Which operands
	// those are is not knowable at parse time - `v=export; $v A=~:~` is one in
	// dash - so the scan runs here, where the words arrive in order and their
	// fields arrive with them. See declaration_scan (#55).
	declaration_scan declaration;
	_saw_extended_assignment = false;
	// Published to the state once argv holds their names - see below.
	tl::vector<shell_state::declaration_operand> operands;
	// The fields there were when a pattern failed (#338): with none, or modifiers
	// alone, it was the command's name that did.
	size_t before_failure = 0;

	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		if (t[child].kind == node_kind::assignment) {
			if (assignments != nullptr)
				assignments->push(t.text_of(t[child]));
			continue;
		}
		if (t[child].kind == node_kind::extended_assignment) {
			// `local f=(a b)` (#285): expanded now, assigned by the builtin.
			if ((t[child].aux & syntax::extended_operand) != 0) [[unlikely]] {
				if ((self.aux & syntax::kSimpleRedirectsFirst) != 0 && !redirect_early(t, n))
					return false;
				if (!expand_declaration_operand(t, child, ex, fields, operands))
					return false;
				fields[fields.size() - 1] = terminated(fields[fields.size() - 1]);
				continue;
			}
			// `A+=b cmd`: a scalar's is `A=${A-}b` for the command alone.
			if (assignments != nullptr && t[child].aux == syntax::extended_append &&
			    self.children_count > i + 1) [[unlikely]] {
				if (const std::string_view text = appended_prefix(t, child, blocks); !text.empty()) {
					assignments->push(text);
					continue;
				}
			}
			if (assignments != nullptr && _state.current_emulation().shell == emulation::bash &&
			    names_command_after(t, self, i)) [[unlikely]] {
				if (const std::string_view text = bash_prefix(t, child, blocks); !text.empty())
					assignments->push(text);
				continue;
			}
			// Applied by the caller, in order with the scalar ones (#283).
			_saw_extended_assignment = true;
			continue;
		}
		if (t[child].kind != node_kind::word)
			continue;
		const std::string_view word = t.text_of(t[child]);
		if (declaration.operand_is_assignment(word)) {
			if ((self.aux & syntax::kSimpleRedirectsFirst) != 0 && !redirect_early(t, n)) [[unlikely]]
				return false;
			// The same entry point a plain `A=$a` takes, which is the whole of the
			// fix: one value, no field splitting, no pathname expansion, and a tilde
			// eligible after an unquoted colon. Going through expand_word instead
			// made `a='x y'; export A=$a` export `x` and hand `y` to export as a
			// second operand, and left `export A=~:~` holding both tildes.
			fields.push(terminated(expand_assignment(word, blocks)));
			continue;
		}
		const size_t before = fields.size();
		(void)ex.expand_word(t, child, fields);
		// A word that expanded to no fields at all names no utility, so it leaves
		// the scan where it was rather than settling it on nothing.
		// zsh stops at the first pattern that matched nothing (#338).
		if (ex.zsh_error()) [[unlikely]] {
			before_failure = before;
			break;
		}
		if (declaration.searching() && fields.size() > before) {
			const bool literal =
				(t.token_at(t[child].first_token).flags & syntax::flag_literal) != 0;
			if (declaration.note_expanded_word(fields[before], literal)) [[unlikely]] {
				// `$c print a*` with c=noglob, and `"noglob"`: one the parser could
				// not see (#511).
				if (fields[before] == "noglob") {
					if (reads_modifiers() && is_modifier_at(fields, before)) {
						noglobs = static_cast<uint32_t>(before) + 1;
						ex.stop_globbing();
					}
					continue;
				}
				if (!_state.like_zsh())
					declaration.settle_as_others(literal, _state.current_emulation().shell == emulation::bash);
				else if (declaration.settle_as_zsh(literal))
					ex.read_values();
			}
		}
	}

	if (ex.globbed()) [[unlikely]]
		check_csh_null_glob(ex);
	// zsh expands an EXTERNAL command's words in the child it forked, so nomatch
	// there fails that command, status 1, and nothing is abandoned: `/bin/echo
	// *.none; echo after` prints `after` in `zsh -f`, and so does a bad pattern,
	// `/bin/echo [a`. `command` always names an external command. A builtin's or
	// a function's words abort (#338).
	// Not in bash, where failglob abandons the line whatever the command is.
	if (before_failure != 0 && ex.glob_failed() &&
	    _state.opts().on(zsh_opt::opt::errorabort) &&
	    !_state.opts().on(zsh_opt::opt::basharrays)) [[unlikely]] {
		// Behind a `-` the command is the word after it, and `builtin` lets go
		// before a `-` or a `command`.
		size_t at = 0;
		while (reads_modifiers() && at < before_failure &&
		       (fields[at] == "-" || (fields[at] == "builtin" && at + 1 < before_failure &&
		                              (fields[at + 1] == "-" || fields[at + 1] == "command"))))
			++at;
		if (at < before_failure &&
		    (fields[at] == "command" ? at + 1 < before_failure
		                             : classify_builtin(_state, fields[at]) == builtin_kind::none &&
		                                   !_state.has_function(fields[at]))) {
			_expansion_error = true;
			_no_match = true;
			return false;
		}
	}

	// `set -u` on an unset parameter, or `${x?}`, must stop the command rather
	// than run it with the parameter expanded to nothing. Until this was checked
	// the expander printed the message and the command ran anyway, so
	// `sh -u -c 'echo ${x}'` printed a blank line and reported success.
	if (expansion_failed(ex))
		return false;

	// A `noglob` word expanded like any other, to the one field `noglob`, and
	// every word before it to one: it comes off here rather than being skipped
	// in the loop, whose every word paid for asking. declaration_scan let it
	// pass, as it lets `command` pass, so `noglob export A=*` still declares.
	if (noglobs != 0) [[unlikely]]
		drop_noglobs(fields, noglobs);

	if (fields.empty()) {
		_noglob_alone = noglobs != 0 && !has_assignment_child(t, n);
		return false;
	}

	// The fields ARE the words (#326): each is a NUL-terminated block, and the
	// expander's blocks go to the CALLER's owner, because `argv` outlives this
	// function and the expander - a block past the arena's end is a `malloc`
	// one, lost once the command is over unless its owner frees it (#226). The
	// copy per word this replaced was a third of a literal word's cost.
	ex.hand_blocks_to(blocks);
	for (const auto& f : fields)
		argv.push(const_cast<char*>(f.data()));
	argv.push(nullptr);
	// Each operand is told by the very string argv holds its name in, so a
	// builtin can only ever take its own command's - and the command's
	// operand_scope drops them when it is over, whether it ran or not.
	if (!operands.empty() || nul_in_values) [[unlikely]]
		publish_operands(operands, argv, {fields.data(), fields.size()});
	return true;
}

// A declaration with a redirection. build_argv applies it at the first assignment, and
// here it is taken back, however the command ended.
[[clang::minsize]] int tree_walking_executor::run_redirected_declaration(const tree& t, node_index n) {
	early_redirections here{&t, n, _early, false, tl::arena_array<saved_fd>{_pool, 4}, _xtrace_fd};
	_early = &here;
	const int status = run_noted<&tree_walking_executor::run_simple_command>(t, n);
	_early = here.outer;
	if (here.applied) {
		flush_command_streams();
		restore_fds(here.saved);
		if (_xtrace_fd != here.xtrace_fd)
			::close(std::exchange(_xtrace_fd, here.xtrace_fd));
	}
	return status;
}

[[clang::minsize]] bool tree_walking_executor::redirect_early(const tree& t, node_index n) {
	// Null for a pipeline's stage and other lanes that do not come by the way above.
	if (_early == nullptr || _early->tree != &t || _early->command != n || _early->applied)
		return true;
	flush_command_streams();
	// The command itself is traced where the shell traces.
	if (_state.opts().trace)
		if (const int own = fcntl(_xtrace_fd, F_DUPFD_CLOEXEC, 10); own >= 0)
			_xtrace_fd = own;
	const opener outer = std::exchange(_opens_for, opener::shell);
	const bool ok = apply_redirections(t, n, &_early->saved);
	_opens_for = outer;
	_early->applied = true;
	if (ok)
		return true;
	// Nothing runs and the line goes on, as after a pattern without a match.
	_expansion_error = _no_match = true;
	uint32_t name = 0;
	while (t[t.child_of(t[n], name)].kind != node_kind::word)
		++name;
	if (!_state.interactive() && special_builtins_fatal() &&
	    find_builtin(_state, t.text_of(t[t.child_of(t[n], name)])).kind == builtin_kind::special)
		_exit_requested = true;
	return false;
}

void tree_walking_executor::publish_operands(tl::vector<shell_state::declaration_operand>& operands,
                                             const tl::arena_array<char*>& argv,
                                             std::span<const std::string_view> fields) {
	for (auto& op : operands) {
		op.text = argv[op.index];
		_state.declaration_operands().push_back(std::move(op));
	}
	if (!nul_in_values)
		return;
	for (const std::string_view f : fields) {
		if (!holds_nul(f))
			continue;
		_state.note_nul_word(f);
		_call_notes |= call_nuls;
	}
}

void tree_walking_executor::take_call_notes(const tl::arena_array<char*>& argv) {
	if ((_call_notes & call_prefix) != 0)
		_state.scope_takes_prefix();
	_call_notes = _state.has_nul_words() ? call_nuls : 0;
	if (_call_notes != 0)
		_state.set_nul_positional(argv.data() + 1);
}

tree_walking_executor::spawned
tree_walking_executor::spawn(tl::arena_array<char*>& argv, const spawn_context& ctx,
                             const tl::arena_array<std::string_view>* assignments,
                             const tree* t, node_index command,
                             bool standard_path) {
	// A process substitution pending, or one a redirection names (#400): see
	// spawn_with_process_subs. One test for every other command.
	if (!_process_subs.empty() || (t != nullptr && t->has_process_subs())) [[unlikely]]
		return spawn_with_process_subs(argv, ctx, assignments, t, command, standard_path);
	return spawn_command(argv, ctx, assignments, t, command, standard_path);
}

tree_walking_executor::spawned
tree_walking_executor::spawn_command(tl::arena_array<char*>& argv, const spawn_context& ctx,
                                     const tl::arena_array<std::string_view>* assignments,
                                     const tree* t, node_index command,
                                     bool standard_path) {
	// Built-ins run in this process, so their output sits in our stdout buffer.
	// Flush before forking or the child inherits a copy and prints it again.
	std::fflush(nullptr);

	// The environment, the search path and the remembered pathname, in THIS
	// process (#288): a warm command with an unchanged environment reuses the
	// cached block, and the child only reads what was decided here.
	const exec_plan plan = plan_exec(argv[0], assignments, standard_path);

	const bool found = plan.remembered != nullptr || std::strchr(argv[0], '/') != nullptr;
	if (t != nullptr && spawn_lane_fits(found, ctx, *t, command))
		return spawn_without_fork(argv, ctx, plan, *t, command);

	const pid_t shell = ::getpid();  // take_terminal_in_child
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		return {};
	}

	if (pid == 0) {
		{
			// Nothing from the fork to the redirections allocates (fork_guard.h).
			const fork_child_guard guard;
			// setpgid in the child AND in the parent below: whichever runs first
			// wins, and neither ordering can leave a child outside a group. This is
			// the documented way to avoid the race.
			place_in_group(0, ctx.group);

			// FIRST THING AFTER THE GROUP EXISTS, and before the dup2s below (#158
			// decision 1). The group has to be settled - the child hands the
			// terminal to the group it is in - and the fd has to still be the
			// terminal, which is why this reads the saved tty rather than fd 0: the
			// dup2s underneath may be about to make fd 0 a pipe. See
			// take_terminal_in_child for why the handoff comes before the signal
			// reset it also does.
			if (ctx.foreground)
				take_terminal_in_child(_state.tty_fd(), shell);

			if (ctx.input_fd != STDIN_FILENO) {
				dup2(ctx.input_fd, STDIN_FILENO);
				close(ctx.input_fd);
			}
			if (ctx.output_fd != STDOUT_FILENO) {
				dup2(ctx.output_fd, STDOUT_FILENO);
				close(ctx.output_fd);
			}
		}

		become_command(argv, plan, assignments, t, command, standard_path);
	}

	place_in_group(pid, ctx.group == 0 ? pid : ctx.group);
	return {.pid = pid};
}

namespace {

// A run of `[N]` groups after a parameter, each N a literal decimal. Anything
// else between the brackets is arithmetic in zsh's reading (#283), and
// arithmetic can assign: `$f[i++]`. Capped well under the sixteen groups
// select_subscripts refuses as a fatal error.
bool literal_subscripts(std::string_view text, size_t& i) noexcept {
	for (int groups = 0; i < text.size() && text[i] == '['; ++groups) {
		if (groups == 4)
			return false;
		const size_t start = ++i;
		while (i < text.size() && i - start < 9 && text[i] >= '0' && text[i] <= '9')
			++i;
		if (i == start || i == text.size() || text[i] != ']')
			return false;
		++i;
	}
	return true;
}

// A name whose value there is the subshell's own.
[[gnu::cold, gnu::noinline]] bool differs_in_subshell(std::string_view name) noexcept {
	return name == "LINENO" || name == "RANDOM" || name == "BASH_SUBSHELL" ||
	       name == "ZSH_SUBSHELL" || name == "ZSH_EVAL_CONTEXT" || name == "zsh_eval_context";
}

// Whether expanding `text` in this process, rather than in a process forked
// for it, changes nothing but the words it yields: it cannot assign, fail or
// run anything (#291, #303). The one test for a `$( )` body's words and
// assignments and for a redirection operand on the spawn lane.
//
// Text with neither `$` nor a backquote expands to itself, its quoting removed,
// a leading tilde resolved and a pattern matched against the same directory
// either way. Admitted besides: a read of a name, a positional or a special
// parameter, `${#name}`, and the operators that only choose between values or
// trim one - `:-`, `-`, `:+`, `+`, `#`, `##`, `%` and `%%`. Their word or
// pattern is checked by this same scan, since every `$` in the text is. Refused:
// `${x=v}` and `${x:=v}` assign; `${x?}` and `${x:?}` fail the shell that
// expands them, which here is the parent and not a process that goes away; a
// command substitution, a backquote and arithmetic run things; a subscript
// that is not a literal integer is arithmetic (#283); every other operator is
// unknown here; and every `$` under `set -u`, where an unset name is a
// failure. `LINENO` is the one name whose value depends on which tree the
// shell is in.
//
// Only the character after `${name` decides an operator, so the scan needs no
// idea where a word ends. Conservative by construction: a `$` inside single
// quotes or after a backslash is judged as if it expanded, which can only send
// a command to the fork it would have taken anyway.
bool opens_too_often(std::string_view pattern) noexcept {
	int brackets = 0;
	int groups = 0;
	for (const char c : pattern) {
		brackets += c == '[' ? 1 : c == ']' ? -1 : 0;
		groups += c == '(' ? 1 : c == ')' ? -1 : 0;
	}
	return brackets > 0 || groups > 0;
}

bool expands_without_effects(std::string_view text, bool nounset) noexcept {
	const auto take_name = [&](size_t& k) {
		const size_t start = k;
		k = shell_name::end(text, k);
		return text.substr(start, k - start);
	};
	size_t i = 0;
	while (i < text.size()) {
		const char c = text[i++];
		if (c == '`')
			return false;
		if (c != '$')
			continue;
		if (nounset || i == text.size())
			return false;
		const bool braced = text[i] == '{';
		if (braced && ++i == text.size())
			return false;
		// `${#name}`: a length, and nothing may follow the name. `${#}` and
		// `${#-...}` are the special parameter.
		const bool length = braced && text[i] == '#' && i + 1 < text.size() &&
		                    (shell_name::starts(text, i + 1) ||
		                     (text[i + 1] >= '0' && text[i + 1] <= '9'));
		if (length)
			++i;
		std::string_view name;
		if (shell_name::starts(text, i)) {
			name = take_name(i);
		} else if (text[i] >= '0' && text[i] <= '9') {
			++i;
			while (braced && i < text.size() && text[i] >= '0' && text[i] <= '9')
				++i;
		} else if (std::string_view{"?#@*!$-"}.find(text[i]) != std::string_view::npos) {
			// zsh's unbraced `$#name` counts the name.
			if (text[i++] == '#' && !braced && shell_name::starts(text, i))
				name = take_name(i);
		} else {
			return false;
		}
		if ((name.size() > 5 && differs_in_subshell(name)) || !literal_subscripts(text, i))
			return false;
		if (!braced)
			continue;
		if (i == text.size())
			return false;
		if (text[i] == '}') {
			++i;
			continue;
		}
		if (length)
			return false;
		switch (text[i]) {
			case ':':
				if (i + 1 == text.size() || (text[i + 1] != '-' && text[i + 1] != '+'))
					return false;
				i += 2;
				break;
			case '-':
			case '+':
				++i;
				break;
			case '#':
			case '%':
				++i;
				if (i < text.size() && text[i] == text[i - 1])
					++i;
				// zsh's bad pattern, `${v#[a}` (#511). A `[` too many for the
				// brackets that close before the next `}` may be one.
				if (opens_too_often(text.substr(i, text.find('}', i) - i))) [[unlikely]]
					return false;
				break;
			default:
				return false;
		}
	}
	return true;
}

} // namespace

bool tree_walking_executor::spawn_lane_fits(bool found, const spawn_context& ctx, const tree& t,
                                            node_index command) const {
	if (!_state.spawns_without_fork())
		return false;
	// A TERMINAL to hand over. A background job and a `$( )` dropped it at
	// `enter_subshell`; a foreground `( )` keeps it.
	const bool terminal = _state.tty_fd() >= 0;
	// In a last stage's group (#523) the terminal is there already.
	if (terminal && !(ctx.foreground && (ctx.group != 0 || spawns_with_terminal())))
		return false;
	// Fds moved before the redirections are applied. No caller asks for this
	// today - `run_simple_command` takes the defaults - but the order between
	// the two is the child's, and the shell cannot reproduce it around a spawn.
	if (ctx.input_fd != STDIN_FILENO || ctx.output_fd != STDOUT_FILENO)
		return false;
	// A command not found runs the handler, which is shell code: the fork's.
	if (!found && (terminal || _state.not_found_handler() != nullptr)) [[unlikely]]
		return false;
	return (!terminal || opens_nothing_but_null(t, command)) && redirections_fit_spawn(t, command);
}

// THE TERMINAL HANDED OVER WITHOUT A FORK (#417): a startup file's command and
// a hook's. Darwin starts the command suspended in its own group, the shell
// gives that group the terminal and lets it go on (spawn_attempt::start).
//
// NOT A TYPED LINE'S. The SIGCONT that lets it go on takes a Ctrl-Z back that
// came between the two calls, and a key typed at a job must reach it (#483).
// Nor a `( )`'s, whose child gives the terminal up when the shell above it has
// died (take_terminal_in_child).
bool tree_walking_executor::spawns_with_terminal() const noexcept {
#if defined(__APPLE__)
	return _state.forms_process_groups() && !_state.in_subshell() && !line_open_for_keys();
#else
	return false;
#endif
}

// Whether every redirection is a copy of an fd, a here-document or /dev/null.
// An open can wait - for a FIFO's other end - and the command's own process,
// which has the terminal, can be interrupted and stopped there. The shell cannot.
bool tree_walking_executor::opens_nothing_but_null(const tree& t, node_index command) {
	const node& self = t[command];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& r = t[t.child_of(self, i)];
		if (r.kind != node_kind::redirect)
			continue;
		const token_kind op = syntax::redirect_operator(t, r).kind;
		if (op != token_kind::great_and && op != token_kind::less_and && op != token_kind::tless &&
		    t.text_of_token(t.token_at(r.last_token)) != "/dev/null")
			return false;
	}
	return true;
}

// A word as written that may be a pattern (#338): an unquoted `*` or `?`, or a
// `[` with a `]` after it, outside every quote and expansion - `$?`, `${o#*}`
// and a lone `[` are not. Under globsubst any expansion may be one too.
// Conservative where it cannot tell, which only costs a fork.
// Whether bash's redirection target may be more or less than the one word
// written: a pattern, or a value with a blank or a pattern in it, or none.
bool tree_walking_executor::bash_target_may_split(std::string_view text) const {
	bool quoted = false;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '"') {
			quoted = !quoted;
		} else if (quoted && c != '\\') {
			continue;
		} else if (c == '\\') {
			++i;
		} else if (c == '\'') {
			if (i = text.find('\'', i + 1); i == std::string_view::npos)
				return false;
		} else if (c == '`' || c == '*' || c == '?' || c == '[' || c == '(') {
			return true;
		} else if (c == '$') {
			const bool braced = i + 1 < text.size() && text[i + 1] == '{';
			const size_t first = i + (braced ? 2 : 1);
			size_t end = shell_name::end(text, first);
			if (!braced && end > first && text[first] >= '0' && text[first] <= '9')
				end = first + 1;
			if (end == first || (braced && (end == text.size() || text[end] != '}')))
				return true;
			std::string_view value;
			if (!_state.lookup(text.substr(first, end - first), value) || value.empty() ||
			    value.find_first_of("*?[(\\") != std::string_view::npos ||
			    value.find_first_of(_state.ifs()) != std::string_view::npos)
				return true;
			i = braced ? end : end - 1;
		}
	}
	return false;
}

namespace {
// Bytes that stand for themselves in a word wherever they are.
constexpr auto kPlainBytes = [] {
	std::array<bool, 256> plain{};
	for (int c = 0; c < 128; ++c)
		plain[static_cast<size_t>(c)] = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
		                                (c >= 'A' && c <= 'Z') || c == '/' || c == '.' ||
		                                c == '_' || c == '-' || c == '+' || c == ',' || c == '%';
	return plain;
}();
constexpr bool is_plain(char c) noexcept { return kPlainBytes[static_cast<unsigned char>(c)]; }

// `${x%.*}`, `${x##*/}` and `${x%.txt}`: an operator and plain text, with at most
// a `*` at the open end. False for any other trim.
bool trim_plainly(std::string_view& value, std::string_view trim) noexcept {
	if (trim.empty() || (trim[0] != '%' && trim[0] != '#'))
		return false;
	const char side = trim[0];
	const bool longest = trim.size() > 1 && trim[1] == side;
	trim.remove_prefix(longest ? 2 : 1);
	const bool open = !trim.empty() && (side == '%' ? trim.back() : trim.front()) == '*';
	if (open)
		side == '%' ? trim.remove_suffix(1) : trim.remove_prefix(1);
	if (trim.empty() || trim[0] == '%' || !std::all_of(trim.begin(), trim.end(), is_plain))
		return false;
	if (!open) {
		if (side == '%' ? value.ends_with(trim) : value.starts_with(trim))
			side == '%' ? value.remove_suffix(trim.size()) : value.remove_prefix(trim.size());
		return true;
	}
	// The shortest tail from the last one, the shortest head up to the first.
	const size_t at = longest == (side == '%') ? value.find(trim) : value.rfind(trim);
	if (at != std::string_view::npos)
		value = side == '%' ? value.substr(0, at) : value.substr(at + trim.size());
	return true;
}
} // namespace

// One walk that both reads the target and puts it together: `/dev/null`,
// `$log`, `"$dir/$name.txt"`. It stops at anything else, and the general way
// starts over.
bool tree_walking_executor::read_simple_target(std::string_view text, tl::arena_array<char>& joined,
                                               std::string_view& value) const {
	const bool values_split = _state.opts().on(zsh_opt::opt::globsubst) ||
	                          _state.opts().on(zsh_opt::opt::shwordsplit);
	value = text.substr(0, 0);
	// A looked-up piece is copied at once: the computed parameters ($CPUTYPE,
	// $OSTYPE) share one buffer, which the next lookup writes again.
	const auto add = [&](std::string_view piece, bool looked_up) {
		if (piece.empty())
			return;
		if (value.empty() && !looked_up) {
			value = piece;
			return;
		}
		if (joined.empty())
			std::memcpy(joined.extend(value.size() + piece.size()), value.data(), value.size());
		else
			(void)joined.extend(piece.size());
		std::memcpy(joined.end() - piece.size(), piece.data(), piece.size());
		value = {joined.data(), joined.size()};
	};
	bool quoted = false;
	for (size_t i = 0; i < text.size();) {
		const size_t start = i;
		while (i < text.size() && is_plain(text[i]))
			++i;
		if (i != start) {
			add(text.substr(start, i - start), false);
			continue;
		}
		if (text[i] == '"') {
			quoted = !quoted;
			++i;
			continue;
		}
		if (text[i] == '\'' && !quoted) {
			const size_t end = text.find('\'', i + 1);
			// `'a''b'` holds a quote under rcquotes.
			if (end == std::string_view::npos || (end + 1 < text.size() && text[end + 1] == '\''))
				return false;
			add(text.substr(i + 1, end - i - 1), false);
			i = end + 1;
			continue;
		}
		if (text[i] != '$' || (values_split && !quoted))
			return false;
		const bool brace = ++i < text.size() && text[i] == '{';
		i += brace ? 1 : 0;
		const size_t from = i;
		if (!shell_name::starts(text, i))
			return false;
		i = shell_name::end(text, i);
		const std::string_view name = text.substr(from, i - from);
		std::string_view piece;
		// $RANDOM gives another number the second time.
		if (name.ends_with("RANDOM"))
			return false;
		const bool set = _state.lookup(name, piece);
		// `${x:-word}`, the word plain.
		if (brace && i + 1 < text.size() && (text[i] == ':' || text[i] == '-')) [[unlikely]] {
			const bool colon = text[i] == ':';
			i += colon ? 1 : 0;
			const size_t end = text.find('}', i);
			if (text[i] != '-' || end == std::string_view::npos || (!set && _state.is_array(name)))
				return false;
			const std::string_view word = text.substr(i + 1, end - i - 1);
			if (!std::all_of(word.begin(), word.end(), is_plain))
				return false;
			add(set && !(colon && piece.empty()) ? piece : word, true);
			i = end + 1;
			continue;
		}
		if (!set)
			return false;
		if (!brace) {
			// `$x[1]` and `$x:h`.
			if (i < text.size() && (text[i] == '[' || text[i] == ':'))
				return false;
		} else if (i < text.size() && text[i] == '}') {
			++i;
		} else {
			const size_t end = text.find('}', i);
			if (end == std::string_view::npos || !trim_plainly(piece, text.substr(i, end - i)))
				return false;
			i = end + 1;
		}
		add(piece, true);
	}
	return !quoted;
}

// `text[at]` is an unquoted `$`: whether it can give several words.
[[gnu::noinline]] bool tree_walking_executor::gives_fields(std::string_view text,
                                                           size_t at) const noexcept {
	const bool brace = text[at + 1] == '{';
	const size_t from = at + (brace ? 2 : 1);
	size_t end = shell_name::end(text, from);
	char after = end < text.size() ? text[end] : '\0';
	if (end == from) {
		// `${#name}` is a number.
		if (brace && after == '#') {
			end = shell_name::end(text, end + 1);
			return end == from + 1 || end >= text.size() || text[end] != '}';
		}
		return brace || std::string_view{"@*=~^("}.find(after) != std::string_view::npos;
	}
	if (_state.opts().on(zsh_opt::opt::shwordsplit))
		return true;
	const bool array = _state.is_array(text.substr(from, end - from));
	if (after == '[') {
		// `[2]` is one element.
		size_t digit = end + 1;
		while (digit < text.size() && text[digit] >= '0' && text[digit] <= '9')
			++digit;
		if (digit == end + 1 || digit >= text.size() || text[digit] != ']')
			return true;
		return brace && (digit + 1 >= text.size() || text[digit + 1] != '}');
	}
	if (array || !brace || after == '}')
		return array;
	// `${name%.*}` and `${name:-word}` of a scalar are one word, unless the word
	// gives several.
	if (after == ':' && end + 1 < text.size())
		after = text[++end];
	if (std::string_view{"-+=?#%"}.find(after) == std::string_view::npos ||
	    (text[end - 1] == ':' && after == '#'))
		return true;
	for (size_t i = end + 1; i < text.size(); ++i) {
		if (text[i] == '`' || text[i] == '"')
			return true;
		if (text[i] == '$' && (i + 1 >= text.size() || gives_fields(text, i)))
			return true;
	}
	return false;
}

bool tree_walking_executor::may_glob(std::string_view text, word_splits splits) const noexcept {
	const bool values = _state.opts().on(zsh_opt::opt::globsubst);
	for (size_t i = 0; i < text.size(); ++i) {
		switch (text[i]) {
			case '\\':
				++i;
				break;
			case '\'':
				i = text.find('\'', i + 1);
				if (i == std::string_view::npos)
					return false;
				break;
			case '"':
				for (++i; i < text.size() && text[i] != '"'; ++i)
					if (text[i] == '\\')
						++i;
					else if (text[i] == '@' && splits != word_splits::none)
						return true;  // `"${a[@]}"`
				break;
			case '`':
				return true;
			case '$': {
				if (values)
					return true;
				if (i + 1 >= text.size())
					break;
				const char open = text[i + 1];
				if (splits != word_splits::none && text.substr(i + 1, 2) != "((" &&
				    (splits == word_splits::any || gives_fields(text, i)))
					return true;
				if (open != '{' && open != '(') {
					++i;   // `$?`, `$#`, `$*`, or the first byte of a name
					if (!shell_name::starts(text, i))
						break;
					i = shell_name::end(text, i) - 1;
					// zsh's unbraced `$f[1]` is a subscript.
					if (i + 1 < text.size() && text[i + 1] == '[' &&
					    !_state.opts().on(zsh_opt::opt::ksharrays)) {
						const size_t close = text.find(']', i + 1);
						if (close != std::string_view::npos)
							i = close;
					}
					break;
				}
				const char close = open == '{' ? '}' : ')';
				int depth = 0;
				for (++i; i < text.size(); ++i) {
					if (text[i] == open)
						++depth;
					else if (text[i] == close && --depth == 0)
						break;
				}
			} break;
			case '*':
			case '?':
				return true;
			case '(':  // zsh's `d/(a|b)`, closed or not, and `@(...)` and its kin
			case '<':  // `<1-9>`
				if (!_state.opts().on(zsh_opt::opt::shglob) ||
				    (text[i] == '(' && _state.opts().on(zsh_opt::opt::kshglob)))
					return true;
				break;
			case '~':
				if (i == 0)
					break;
				[[fallthrough]];
			case '^':
			case '#':
				if (_state.opts().on(zsh_opt::opt::extendedglob))
					return true;
				break;
			case '[':
				// Unclosed it is zsh's bad pattern, but `[` by itself is the command.
				if (text.find(']', i + 1) != std::string_view::npos ||
				    (text.size() > 1 && _state.opts().on(zsh_opt::opt::badpattern)))
					return true;
				break;
			default:
				break;
		}
	}
	return false;
}

bool tree_walking_executor::redirections_fit_spawn(const tree& t, node_index command) const {
	// THE REDIRECTIONS RUN IN THIS PROCESS, around the spawn, by the same code
	// that runs them around a builtin. That is what makes an error the same
	// error - the child used to report a missing file and exit 2, and here the
	// same `apply_redirection` reports it and the shell answers 2 - where a
	// `posix_spawn_file_actions_addopen` failure comes back as a bare errno
	// that cannot say which redirection it was. So what is refused here is
	// whatever must not happen in the SHELL'S process, or that #290 keeps on
	// the fork lane until a case of its own shows it is the same.
	const node& self = t[command];
	// MULTIOS (#353): a second target for one fd needs a writer, and the writer
	// must be reaped AFTER the command - restore_fds, right after the spawn,
	// would wait for a pipe the command still holds, and a `$( )` reading the
	// command's output would never be read. The fork lane waits in order.
	const bool multios = _state.opts().on(zsh_opt::opt::multios);
	uint64_t outputs = 0;
	uint64_t inputs = 0;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& r = t[t.child_of(self, i)];
		// A HERE-DOCUMENT'S BODY is written by the shell into a pipe or a file
		// before anything runs (#352, input_holding), so it fits the lane as a
		// here-string does - when expanding it here leaves nothing behind.
		const bool here_doc = r.kind == node_kind::here_doc;
		if (here_doc) {
			const syntax::here_doc_body& body = t.here_doc_at(r.aux);
			if (body.expand &&
			    !expands_without_effects(t.here_doc_text(r.aux), _state.opts().error_on_unset))
				return false;
		} else if (r.kind != node_kind::redirect) {
			continue;
		}
		// `{name}>file` sets a variable and keeps its descriptor in the shell.
		if ((here_doc ? t.here_doc_at(r.aux).fd : r.aux) == syntax::kVariableFd) [[unlikely]]
			return false;
		if (multios) {
			const token_kind op = here_doc ? token_kind::tless : syntax::redirect_operator(t, r).kind;
			const token& word = t.token_at(r.last_token);
			const target_kind kind = kind_of(op, t.text_of_token(word));
			if (!here_doc && kind != target_kind::other && (word.flags & syntax::flag_brace) != 0)
				return false;
			const int fd = here_doc ? static_cast<int>(t.here_doc_at(r.aux).fd)
			               : r.aux == 0xFFFFFFFFu ? default_fd_for(op)
			                                      : static_cast<int>(r.aux);
			if (fd >= 64)
				return false;
			if (kind != target_kind::other) {
				uint64_t& same = kind == target_kind::output ? outputs : inputs;
				const uint64_t bit = uint64_t{1} << fd;
				if ((same & bit) != 0)
					return false;
				same |= bit;
				(kind == target_kind::output ? inputs : outputs) &= ~bit;
			}
		}
		if (here_doc)
			continue;
		// AN OPERAND WITH AN EFFECT. Expanding in the child kept its effects
		// there: `cmd >${x=f}` assigned x in a process that went away, `>$(...)`
		// set `$?` there, and `set -u` on an unset name failed the child, not the
		// script. `> "$out"` and `< ${f:-in}` have none (#303). The operand is
		// one field either way - apply_redirection neither splits nor globs it -
		// so an unquoted `$out` holding a space or a `*` names the file it names
		// in both lanes, and an empty one fails the open in both.
		const std::string_view target = t.text_of_token(t.token_at(r.last_token));
		// A PROCESS SUBSTITUTION as the operand (#400) takes the fork lane. The
		// shell started it before the fork (start_operand_process_subs) and the
		// child opens the `/dev/fd/N` it expanded to; the spawn lane would need
		// that text threaded into its file actions, for a shape rare enough
		// that the fork costs nothing measurable. A substitution among the
		// command's WORDS keeps the lane: it is started with the rest of argv,
		// and the command holds its fd across `posix_spawn` as across exec,
		// close-on-exec cleared for just that command (inherit_process_subs).
		if ((t.token_at(r.last_token).flags & syntax::flag_process_sub) != 0 ||
		    !expands_without_effects(target, _state.opts().error_on_unset) ||
		    may_glob_target(target))
			return false;
		const token_kind op = syntax::redirect_operator(t, r).kind;
		switch (op) {
			case token_kind::less:
			case token_kind::tless:
			case token_kind::clobber:
				break;
			case token_kind::dgreat:
			case token_kind::great:
			case token_kind::amp_great:
			case token_kind::amp_dgreat:
				// noclobber's O_EXCL-then-stat dance, and its `>>` that creates no
				// file, stay where they have always run.
				if (_state.opts().no_clobber)
					return false;
				break;
			case token_kind::great_and:
			case token_kind::less_and: {
				// An fd duplicated onto itself.
				const int fd = r.aux == 0xFFFFFFFFu ? default_fd_for(op)
				                                    : static_cast<int>(r.aux);
				char digits[12];
				const int n = std::snprintf(digits, sizeof digits, "%d", fd);
				if (target == std::string_view{digits, static_cast<size_t>(n)})
					return false;
				break;
			}
			// `<>` and anything this list does not name.
			default:
				return false;
		}
	}
	return true;
}

tree_walking_executor::spawned
tree_walking_executor::spawn_without_fork(tl::arena_array<char*>& argv, const spawn_context& ctx,
                                          const exec_plan& plan, const tree& t,
                                          node_index command) {
	++_spawned_without_fork;
	// Applied here and put back below, exactly as for a builtin. The saved
	// copies are F_DUPFD_CLOEXEC, so the command sees the redirected fds and
	// none of the shell's spares - which is what the forked child, holding no
	// spares at all, saw.
	tl::arena_array<saved_fd> saved{_pool, 4};
	// A pipeline stage's read end goes onto fd 0 the same way (never-fork phase
	// 1): before the stage's own redirections, as the forked stage's dup2 was.
	if (ctx.input_fd != STDIN_FILENO) {
		if (!save_fd(STDIN_FILENO, &saved) || ::dup2(ctx.input_fd, STDIN_FILENO) == -1) {
			restore_fds(saved);
			return {.pid = 0, .status = 1};
		}
	}
	// A `$( )`'s capture pipe goes onto fd 1 FIRST, and the command's own
	// redirections after it, which is the order the forked substitution had: its
	// `dup2` onto fd 1 came before the command was even read, so `2>&1` names
	// the pipe and `>file` replaces it (#291).
	if (ctx.output_fd != STDOUT_FILENO) {
		if (!save_fd(STDOUT_FILENO, &saved) || ::dup2(ctx.output_fd, STDOUT_FILENO) == -1) {
			restore_fds(saved);
			return {.pid = 0, .status = 1};
		}
	}
	const bool in_subshell = ctx.input_fd != STDIN_FILENO || ctx.output_fd != STDOUT_FILENO;
	const opener outer =
		std::exchange(_opens_for, in_subshell ? opener::subshell : opener::command);
	const bool redirected = apply_redirections(t, command, &saved);
	_opens_for = outer;
	if (!redirected) {
		restore_fds(saved);
		return {.pid = 0, .status = redirection_error_status()};
	}

	// WHAT `become_command` DOES TO THE CHILD'S SIGNALS, AS ATTRIBUTES.
	//   - SIGDEF: the dispositions it sets to SIG_DFL - see command_defaults.
	//     Everything else crosses exec as it would after a fork: an ignore
	//     stays (a `&` job's SIGINT and SIGQUIT, an ignore inherited on entry,
	//     a `trap ''`) and a handler becomes the default.
	//   - SIGMASK: the shell's own mask, which is what a forked child inherits
	//     and execs with, since nothing on the way to exec touches it.
	//   - SETPGROUP: the group `place_in_group` would have made, and none inside
	//     a `$( )`. The parent's half of that race is not needed: the group is
	//     set before the spawn returns.
	posix_spawnattr_t attr;
	::posix_spawnattr_init(&attr);
	short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
	sigset_t defaults;
	_state.signals().command_defaults(defaults);
	// The terminal's own three as well (reset_job_control_signals).
	int tty = ctx.foreground ? _state.tty_fd() : -1;
	if (tty >= 0) {
		for (const int signo : {SIGTTOU, SIGTTIN, SIGTSTP})
			sigaddset(&defaults, signo);
		if (ctx.group != 0)
			tty = -1;  // that group has it
#if defined(__APPLE__)
		else
			flags |= POSIX_SPAWN_START_SUSPENDED;
#endif
	}
	::posix_spawnattr_setsigdefault(&attr, &defaults);
	sigset_t mask;
	(void)::sigprocmask(SIG_BLOCK, nullptr, &mask);
	::posix_spawnattr_setsigmask(&attr, &mask);
	// In the last stage of a pipeline at a prompt a `$( )`'s is the producers' (#523).
	const pid_t group = ctx.in_shells_group ? join_stage() : ctx.group;
	if ((_state.forms_process_groups() && !ctx.in_shells_group) || group != 0) {
		::posix_spawnattr_setpgroup(&attr, group);
		flags |= POSIX_SPAWN_SETPGROUP;
	}
	::posix_spawnattr_setflags(&attr, flags);

	// The fork lane's search with `posix_spawn` as the attempt. Its exec failure
	// comes back as the return value - there is no child to report it - and the
	// search reads it from errno, as it reads execve's.
	pid_t pid = 0;
	spawn_attempt start{.pid = pid,
	                    .attr = attr,
	                    .envp = plan.envp,
	                    .state = _state,
	                    .host = _state.fresh_shell_host(),
	                    .defaults = defaults,
	                    .mask = mask,
	                    .set_group = (flags & POSIX_SPAWN_SETPGROUP) != 0,
	                    .group = group,
	                    .tty = tty};
	const auto run = [&] {
		const stop_ignored_for_spawn stops;
		return search_and_run_as(start, argv.data(), plan.path, _state.own_path(),
		                         plan.remembered, plan.argv0 != nullptr ? plan.argv0 : _argv0_override);
	};
	int failure = run();
	if (failure == EAGAIN) [[unlikely]] {
		process_room room;
		while (failure == EAGAIN && await_process(room, failure))
			failure = run();
	}
	::posix_spawnattr_destroy(&attr);

	// Reported with the redirections still in place, as the child reported it:
	// `nosuch 2>/dev/null` says nothing in either lane.
	spawned result{.pid = pid};
	// No process to spare is the fork lane's failed fork, not the command's:
	// reported as `fork:` with no pid, which a caller answers 1 and a pipeline
	// takes as a stage that could not start (#268).
	if (failure == EAGAIN || failure == EINTR) [[unlikely]] {
		report_no_process(failure);
		result = {.pid = -1, .status = 1};
	} else if (failure != 0) {
		result = {.pid = 0, .status = report_exec_failure(argv[0], failure)};
	}
	restore_fds(saved);
	return result;
}

void tree_walking_executor::take_terminal_in_child(int tty_fd, pid_t shell) noexcept {
	// No terminal, no handoff. See the header for why this gate rather than an
	// `interactive()` test at each site.
	if (tty_fd < 0)
		return;

	// The whole of decision 1. No error path: the four outcomes tty.h's
	// `set_foreground_pgrp` distinguishes are the SHELL's problem, where "somebody
	// else owns the terminal" is worth a diagnostic and a retry. Here the only
	// answers are "we have it" and "we do not", the child is about to exec either
	// way, and there is no place to report from - the shell's stderr is the very
	// surface a message would corrupt.
	//
	// NOT FOR A SHELL THAT IS DEAD (#454). In `( a; b )` a Ctrl-C can kill the
	// subshell while the child it forked for `a` is on its way here, in a group
	// of its own that the signal missed. The shell above is at its prompt by
	// then, and this would take the terminal from it for a job that was
	// cancelled: so the command is not started. Asked again after the take, for
	// a subshell that died in between; the prompt takes the terminal back
	// (`terminal::take_back`).
	const auto cancelled = [shell] { return getppid() != shell; };
	if (cancelled())
		_exit(128 + SIGINT);
	(void)tcsetpgrp(tty_fd, getpgrp());
	if (cancelled())
		_exit(128 + SIGINT);
}

void tree_walking_executor::reset_job_control_signals(int tty_fd) noexcept {
	// SAME GATE, SAME REASON. No terminal means there were no self-inflicted
	// ignores to undo: a non-interactive shell's dispositions are its invoker's and
	// #37 says they stand, so a child of one must keep an ignored-on-entry SIGTSTP.
	if (tty_fd < 0)
		return;

	// The dispositions this shell's editing loop imposed on itself, dropped before
	// execve carries them into the command (#158 decision 4). SIG_IGN is the one
	// disposition that survives exec, so without this every command lesh runs is a
	// command that cannot be suspended and whose background tty access silently
	// succeeds - the #158 defect itself.
	//
	// PER PROCESS, WHERE THE HANDOFF IS PER GROUP, and #160 is where the difference
	// stopped being academic. While these two lived in one function a pipeline got
	// one call - to the group leader, because one handoff covers a job - and stages
	// 2..N exec'd with all three signals still ignored: `ls | less` handed `less` an
	// ignored SIGTSTP, and `sleep 30 | sleep 30` under Ctrl-Z stopped the first
	// stage while the second ignored the stop and the shell blocked on it.
	struct sigaction dfl{};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	dfl.sa_flags = 0;
	for (const int signo : {SIGTTOU, SIGTTIN, SIGTSTP})
		(void)sigaction(signo, &dfl, nullptr);
	relay_ends_in_child(/*goes_on=*/false);
}

void tree_walking_executor::reclaim_terminal() noexcept {
	int tty_fd = _state.tty_fd();
	if (_stage_job != nullptr && !_stage_job->in_child) [[unlikely]]
		tty_fd = _stage_job->tty;
	if (tty_fd < 0)
		return;
	// SIGTTOU is ignored in the shell for the whole interactive session
	// (`ignore_background_write_signals`, re-asserted at every read entry), so
	// this cannot stop the process it is trying to give the terminal back to.
	//
	// In the last stage of a pipeline the terminal is the other stages', which a
	// command of a trap or a hook had it from (#523).
	if (_stage_job != nullptr && !_stage_terminal_taken) [[unlikely]]
		if (stage_job* const around = live_stage(); around != nullptr)
			return return_stage_terminal(*around);
	(void)tcsetpgrp(tty_fd, getpgrp());
}

void tree_walking_executor::note_interrupt_after_handoff(int wait_status) {
	// The gate, in the order that costs least: no terminal means no handoff means
	// the shell was signalled itself and owes nothing here.
	if (_state.tty_fd() < 0)
		return;
	// THE KEY IS "KILLED BY", not "reported 130". A child that CATCHES SIGINT and
	// exits normally has handled its own interrupt, and the line it was part of
	// carries on - the cooperative-exit discipline every shell keeps. WIFSIGNALED
	// is what tells the two apart, and it is the whole of the distinction.
	if (!WIFSIGNALED(wait_status) || WTERMSIG(wait_status) != SIGINT) {
		if (WIFSIGNALED(wait_status) && WTERMSIG(wait_status) == SIGQUIT) [[unlikely]]
			quit_after_handoff();
		return;
	}
	if (_stage_job != nullptr) [[unlikely]]
		interrupt_noted();
	// AND THEN NOTHING ELSE IS ASKED. The disposition is `run_pending_traps`'s
	// business, exactly as it is for a signal that really arrived: a user trap
	// runs its body and the line continues, and the interactive default takes
	// #52's route instead - `interrupts_command` sets `control_flow::interrupted`
	// and the list loop abandons the rest of the line with 130.
	//
	// Deciding it here was the bug this replaced. A trap-only synthesis left
	// `sleep 5; echo after` printing `after` after a Ctrl-C, which no shell does:
	// dash, zsh AND bash all abandon the line, and so did lesh before the handoff
	// excluded it from the signal. Unanimity, and lesh's own prior behaviour, on
	// the same answer - so the narrow gate was a regression of the handoff rather
	// than a conservative reading of it.
	//
	// The two dispositions that are neither are unreachable and harmless. `trap ''
	// INT` is inherited as SIG_IGN across the exec, so the child cannot die of a
	// signal it ignores and this line is never reached; were it reached, the flag
	// would be dropped by run_pending_traps' own disposition test.
	//
	// ONE THING IS ASKED BEFORE THE FLAG IS SET, and only #160 made it reachable:
	// whether anything in THIS shell will act on it. A shell that reads commands
	// always will - a user trap is a `handler`, and with no trap #52's interactive
	// default makes `interrupts_command` true - so for the shell #159 was written
	// for this is always the branch taken and its behaviour is unchanged.
	if (_state.signals().disposition_of(SIGINT) == disposition::handler ||
	    _state.signals().interrupts_command(SIGINT)) {
		_state.signals().note_pending(SIGINT);
		return;
	}

	// A FOREGROUND `( )` IS THE SHELL THAT WILL NOT, and #160 is what put one here.
	// `enter_subshell` drops #52's interactive defaults - a subshell is not the
	// process that reads commands and has a prompt to return to - so SIGINT is back
	// at `default_action` with no trap, and `run_pending_traps` drops a flag in that
	// state on the floor. Setting it would be a no-op, the subshell would exit 130
	// of its own accord, and the PARENT's note keys on WIFSIGNALED and would not
	// fire: `(sleep 5); echo after` would print `after`.
	//
	// So take SIGINT's ACTUAL DEFAULT ACTION, which is death, and which is what the
	// kernel would have done to this process had the terminal not moved out from
	// under it. Measured on this machine with `(sleep 5); echo after` and Ctrl-C on
	// a pty: dash, zsh and bash all abandon the line and report 130, and lesh did
	// too before the subshell had a handoff to be excluded by. Unanimous, and
	// matching lesh's own prior behaviour - the same grounds on which #159 widened
	// its trap-only synthesis to the interactive default.
	//
	// This is also the discipline every shell keeps for a subshell whose foreground
	// child was killed by a signal: it re-raises rather than translating the death
	// into a status, because a status cannot be told from `exit 130` by the parent
	// that has to decide whether a line was interrupted.
	if (_state.signals().disposition_of(SIGINT) != disposition::default_action)
		return;
	// Flushed first: this process is about to stop existing without running an EXIT
	// trap or an `_exit`, which is what a signal death means, and anything a
	// command in the subshell buffered would go with it.
	std::fflush(nullptr);
	// Unblocked and defaulted, in that order, so the raise below cannot be merely
	// recorded. A forked child has one thread, so `sigprocmask` is the right call
	// here and `pthread_sigmask` would say nothing extra.
	sigset_t just_int;
	sigemptyset(&just_int);
	sigaddset(&just_int, SIGINT);
	(void)sigprocmask(SIG_UNBLOCK, &just_int, nullptr);
	struct sigaction dfl{};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	dfl.sa_flags = 0;
	(void)sigaction(SIGINT, &dfl, nullptr);
	(void)raise(SIGINT);
}

// zsh gives the line up for a program that SIGQUIT killed as well, or runs the QUIT
// trap and goes on (#543). bash and dash go on. The last stage of a pipeline has an
// answer of its own (look_at_stages).
void tree_walking_executor::quit_after_handoff() {
	signal_state& sigs = _state.signals();
	if (!_state.like_zsh() || _stage_job != nullptr)
		return;
	if (sigs.disposition_of(SIGQUIT) == disposition::handler)
		sigs.note_pending(SIGQUIT);
	else if (sigs.interactive_defaults())
		abandon_line(128 + SIGQUIT);
}

// A `&` job without job control ignores SIGINT and SIGQUIT (POSIX XCU 2.11), and at a
// prompt not the stop signals that the shell ignores for itself alone (#541).
void tree_walking_executor::begin_without_job_control() noexcept {
	const signal_state& sigs = _state.signals();
	_state.signals().ignore_interrupts_for_async();
	// bash and dash leave them ignored in a `$( )` under job control.
	if (!_state.interactive() || (!_state.like_zsh() && _state.opts().monitor))
		return;
	struct sigaction dfl{};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	for (const int signo : {SIGTTOU, SIGTTIN, SIGTSTP})
		if (!sigs.ignore_reaches_command(signo))
			(void)sigaction(signo, &dfl, nullptr);
}

// SIGPIPE TO THE DEFAULT FOR A COMMAND ABOUT TO EXEC, unless the shell's own
// rule says the ignore is the command's to inherit - see
// `signal_state::ignore_reaches_command`. The interactive host ignores SIGPIPE
// for itself, and SIG_IGN survives execve, so without this `yes | head -1` typed
// at the prompt said `yes: stdout: Broken pipe` where zsh and bash say nothing.
// Answers true when it changed the disposition, with the old one in `was`, so a
// caller whose exec can fail can put it back.
//
// STILL NEEDED BESIDE #233's CATCH. A caught SIGPIPE is reset to SIG_DFL by
// execve on its own, and a subshell puts the catch back over the host's ignore -
// but the host forks a plain command straight to here, and `exec` replaces the
// host itself, both still holding the host's SIG_IGN.
//
// NOT GATED ON THE TERMINAL, unlike `reset_job_control_signals`: the rule is
// computed from the shell's own records rather than assumed from interactivity,
// so in a non-interactive shell - where the kernel already holds exactly what
// those records say - it changes nothing.
static bool default_pipe_for_command(const signal_state& signals, struct sigaction& was) noexcept {
	if (signals.ignore_reaches_command(SIGPIPE))
		return false;
	struct sigaction dfl{};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	dfl.sa_flags = 0;
	return ::sigaction(SIGPIPE, &dfl, &was) == 0;
}

// zsh's `ARGV0=name cmd` (#347): the name is the command's argv[0] and stays out
// of its environment. Null, with nothing in `kept`, for any other prefix.
[[gnu::noinline]] char* tree_walking_executor::take_argv0(
	std::span<const std::string_view> prefix, tl::vector<std::string_view>& kept) {
	static constexpr std::string_view kName = "ARGV0=";
	const auto names = [](std::string_view a) { return a.starts_with(kName); };
	if (std::none_of(prefix.begin(), prefix.end(), names) || !_state.like_zsh()) [[likely]]
		return nullptr;
	for (const std::string_view a : prefix)
		if (!names(a))
			kept.push_back(a);
		else if (_argv0_override == nullptr)  // not `ARGV0=a exec -a b cmd`
			_argv0_text.assign(a.substr(kName.size()));
	return const_cast<char*>(_argv0_text.c_str());
}

tree_walking_executor::exec_plan
tree_walking_executor::plan_exec(const char* name,
                                 const tl::arena_array<std::string_view>* assignments,
                                 bool standard_path_wanted) {
	exec_plan plan;
	plan.written = _state.variable_generation();
	std::span<const std::string_view> prefix =
		assignments != nullptr
			? std::span<const std::string_view>{assignments->data(), assignments->size()}
			: std::span<const std::string_view>{};
	tl::vector<std::string_view> kept;
	if (!prefix.empty()) {
		plan.argv0 = take_argv0(prefix, kept);
		if (plan.argv0 != nullptr) [[unlikely]]
			prefix = {kept.data(), kept.size()};
	}
	// `man` in colours (#539). In front, so that `LESS_TERMCAP_md=x man ls` wins.
	tl::vector<tl::string> colors;
	tl::vector<std::string_view> colored;
	if (_state.pack_is_on(alias_packs::kColoredManPages)) [[unlikely]] {
		const std::string_view command{name};
		if (const auto* const host = _state.host_of_packs();
		    host != nullptr && (command == "man" || command == "dman" || command == "debman")) {
			host->man_colors(host->self, colors);
			for (const tl::string& one : colors)
				colored.push_back(one.view());
			for (const std::string_view one : prefix)
				colored.push_back(one);
			prefix = {colored.data(), colored.size()};
		}
	}
	// `x=1 cmd` exports x to cmd only, laid over the block rather than written to
	// the table, so the shell's own state is untouched by construction - and the
	// cache with it: a prefix costs an overlay, never a rebuild.
	plan.envp = _state.environment_block(prefix);
	if (standard_path_wanted) {
		plan.path = standard_path();
		return plan;
	}
	// A prefix that assigns PATH searches its value, and misses the table, which
	// was filled under another (#254).
	if (_state.prefix_value(prefix, "PATH", plan.path))
		return plan;
	if (!_state.lookup("PATH", plan.path))
		plan.path = "/usr/bin:/bin";
	plan.remembered = _state.commands().find(name, plan.path);
	learn_script_verdict(std::strchr(name, '/') != nullptr ? name : plan.remembered, plan.envp);
	return plan;
}

// WHETHER THE FILE ABOUT TO RUN IS A LESH SCRIPT, asked here in the shell the
// first time a pathname is run, so the answer is in the table every forked
// child inherits and the child execs without asking (#330). The spawn lane's
// search learns for itself; this is what the fork lane has instead.
void tree_walking_executor::learn_script_verdict(const char* file, char** envp) {
	if (file == nullptr || _state.fresh_shell_host() == nullptr ||
	    _state.not_lesh_scripts().known_other(file))
		return;
	char* args[] = {const_cast<char*>(file), nullptr};
	fresh_invocation inv;
	(void)classify_script(_state, file, args, envp, inv, true);
}

// `A=1 nosuch`: the handler, like a command, has A in its environment.
[[gnu::cold]] bool tree_walking_executor::export_prefix(
	const tl::arena_array<std::string_view>& expanded) {
	for (const std::string_view a : expanded) {
		const size_t eq = a.find('=');
		const std::string_view name = a.substr(0, eq);
		if (eq != std::string_view::npos && !_state.set_exported(name, a.substr(eq + 1))) {
			shell_state::report_readonly({}, name);
			return false;
		}
	}
	return true;
}

// The handler with the command's words. zsh's `$0` in it is the command's name.
[[gnu::cold]] int tree_walking_executor::call_not_found_handler(
	const shell_state::function_definition& handler, const tl::arena_array<char*>& argv) {
	tl::arena_array<char*> words{_pool, argv.size() + 1};
	words.push(const_cast<char*>(_state.not_found_function()));
	for (char* word : argv)
		words.push(word);
	if (words[words.size() - 1] != nullptr)
		words.push(nullptr);
	int status = 0;
	(void)try_run_function(*handler.tree, words, status, &handler, argv[0]);
	return status;
}

void tree_walking_executor::become_command(tl::arena_array<char*>& argv, exec_plan plan,
                                           const tl::arena_array<std::string_view>* assignments,
                                           const tree* t, node_index command,
                                           bool standard_path_wanted) {
	// Nothing in the signal resets allocates (fork_guard.h). The redirections
	// below may - an operand is expanded here, in the child - so the guard is
	// released short of them.
	fork_child_guard guard;
	// The interactive defaults are this SHELL's, and SIG_IGN is the one disposition
	// that survives execve - so an interactive shell that ignores SIGTERM would hand
	// every command it runs a disposition it cannot be killed by, and a lesh child
	// would then read that as "ignored on entry" and refuse to trap it (#37). That
	// is every `target=child` case in sigquit5/sigterm5-p.tst, 120 assertions per
	// file. Dropped in the child, after the fork, so the shell itself keeps them.
	_state.signals().drop_interactive_defaults();

	// And the stop signals, which are the same thought about a different set and so
	// sit beside it - but NOT inside it, because #158 decision 4 is explicit that
	// this is a separate child-only reset: `drop_interactive_defaults` keeps #37's
	// rule that an inherited SIG_IGN stands, and these ignores are self-inflicted by
	// `ignore_background_write_signals` rather than inherited, so they must always
	// drop. The two sets are disjoint (INT/QUIT/TERM against TTOU/TTIN/TSTP), so the
	// order between them says nothing.
	//
	// HERE BECAUSE THIS IS THE EXEC PATH, and that is the whole of the #160 fix.
	// This function is the ONE place a process becomes a command - `spawn`'s child
	// reaches it for a simple command, `run_pipeline_stage` reaches it for a stage
	// that execs in place - so a reset here runs once per process that needs it,
	// which is every one of them, rather than once per process group. It also
	// EXCLUDES exactly the right process by construction: a compound stage
	// (`{ ...; } | cat`) never becomes a command, so it never reaches this line and
	// keeps its SIGTTOU ignore - which it needs for the same reason a foreground
	// `( )` needs it, because it goes on running shell code and will hand the
	// terminal to a command of its own and take it back afterwards.
	//
	// AFTER THE HANDOFF, ALWAYS, and the ordering is #158 decision 4's: a child's
	// own `tcsetpgrp` from a background group is only legal while the inherited
	// SIGTTOU ignore still stands. The handoff happens on the fork path - in
	// `spawn` for a simple command, in `run_pipeline` for a stage - and every path
	// to here passes through one of those first.
	reset_job_control_signals(_state.tty_fd());
	// But a `trap '' TSTP` in a `( )` is the command's to inherit, as in bash.
	if (_state.in_subshell() &&
	    _state.signals().disposition_of(SIGTSTP) == disposition::ignore) [[unlikely]]
		(void)::signal(SIGTSTP, SIG_IGN);
	// And SIGPIPE, by #37's rule rather than the always-drop one above: a user's
	// `trap '' PIPE` and an ignore inherited on entry reach the command, the
	// host's own ignore does not. Per process that execs, for the same reason.
	struct sigaction pipe_was{};
	(void)default_pipe_for_command(_state.signals(), pipe_was);
	guard.release();

	// Redirections are applied AFTER the pipeline's fds, so an explicit
	// `> file` on a pipeline stage overrides the pipe - which is what POSIX
	// requires and what `a | b > out` means.
	if (t != nullptr && !apply_redirections(*t, command, nullptr))
		_exit(redirection_error_status());
	fork_command_from_writers();

	// A redirection operand can WRITE a variable - `cmd >${x=f}` with x exported
	// - and the command sees the write, as it did when the prefix and the
	// environment were both applied here. The plan was read before it, so it is
	// read again; the rare case pays, in this child, what every command used to.
	if (_state.variable_generation() != plan.written)
		plan = plan_exec(argv[0], assignments, standard_path_wanted);
	// zsh's command_not_found_handler and bash's command_not_found_handle: a
	// name no search found runs it, in this child, which is a subshell from
	// here on; its status is the command's.
	if (const shell_state::function_definition* handler = _state.not_found_handler();
	    handler != nullptr && std::strchr(argv[0], '/') == nullptr) [[unlikely]] {
		const int failure = search_and_exec(argv.data(), plan.envp, plan.path, _state.own_path(),
		                                    plan.remembered, &_state, plan.argv0 != nullptr ? plan.argv0 : _argv0_override);
		// bash finds no command with an empty name, and runs it for one.
		if (failure != ENOENT && (argv[0][0] != '\0' ||
		                          _state.current_emulation().shell != emulation::bash))
			_exit(report_exec_failure(argv[0], failure));
		// What it runs stays in the job's group, which has the terminal
		// (join_job).
		_state.set_forms_process_groups(false);
		_state.enter_subshell();
		if (!_state.like_zsh()) {
			_state.fork_is_the_subshell();  // bash's BASH_SUBSHELL does not count it
			(void)own_jobs();
			_outer_jobs = nullptr;
		}
		_exit_trap_ran = false;
		int status = 0;
		if (assignments != nullptr && !export_prefix(*assignments))
			status = 1;
		else
			status = call_not_found_handler(*handler, argv);
		// An EXIT trap the handler set runs in bash only for its `exit`.
		if (int from_trap = 0;
		    (_exit_requested || _state.like_zsh()) && run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		_exit(status);
	}
	exec_or_die(argv.data(), plan.envp, plan.path, _state.own_path(), plan.remembered, &_state,
	            plan.argv0 != nullptr ? plan.argv0 : _argv0_override);
}

// Expands the value of a NAME=value assignment, returning the whole thing with
// the value expanded and the name untouched.
//
namespace {

// True when an assignment's value is its own expansion (#326): none of the bytes
// expansion or quote removal acts on in one - no `$`, backquote, backslash,
// quote or tilde. No field splitting, pathname or brace expansion happens in an
// assignment, so a `*` or a `{` is a byte like any other there. `x=1` is the most
// common command in a script, and it no longer builds an expander.
bool is_plain_assignment_value(std::string_view value) noexcept {
	char before = ':';
	for (const char c : value) {
		if (c == '$' || c == '`' || c == '\\' || c == '\'' || c == '"' || c == '~')
			return false;
		// zsh's `=cmd`, first or after a `:` (#342).
		if (c == '=' && before == ':')
			return false;
		before = c;
	}
	return true;
}

} // namespace

tree_walking_executor::assignment_parts
tree_walking_executor::expand_assignment_parts_of(const tree& t, node_index word,
                                                 tl::arena_blocks& blocks) {
	const std::string_view text = t.text_of(t[word]);
	assignment_parts parts = expand_assignment_parts(text, blocks);
	if (!parts.valid || (t.token_at(t[word].first_token).flags & syntax::flag_process_sub) == 0)
		return parts;
	// The value again, this time with its substitution started: the pass
	// above found its bytes plain, and expanded nothing.
	expander ex = make_expander();
	parts.value = ex.expand_assignment_with_process_subs(text.substr(text.find('=') + 1));
	(void)expansion_failed(ex);
	ex.hand_blocks_to(blocks);
	return parts;
}

tree_walking_executor::assignment_parts
tree_walking_executor::expand_assignment_parts(std::string_view text, tl::arena_blocks& blocks) {
	const size_t eq = tl::find_byte(text, '=');
	if (eq == std::string_view::npos)
		return {};
	assignment_parts parts;
	parts.valid = true;
	const std::string_view raw_value = text.substr(eq + 1);
	if (is_plain_assignment_value(raw_value)) {
		parts.value = raw_value;
	} else {
		expander ex = make_expander();
		parts.value = ex.expand_value(raw_value, value_context::assignment);
		(void)expansion_failed(ex);
		// The CALLER's owner: the value is applied, and traced under `set -x`,
		// after `ex` has gone (#226).
		ex.hand_blocks_to(blocks);
	}
	// The NAME's line continuations are removed too, and here rather than in the
	// expander: the expander is handed the value alone. `fo\<newline>o=bar` assigns
	// to `foo`, and copying the name verbatim created a variable whose name held a
	// backslash and a newline (quote-p.tst's 'line continuation in assignment').
	const std::string_view raw_name = text.substr(0, eq);
	if (tl::find_byte(raw_name, '\\') == std::string_view::npos) {
		parts.name = raw_name;
		return parts;
	}
	char* name = blocks.take(raw_name.size(), 1);
	size_t written = 0;
	for (size_t i = 0; i < raw_name.size(); ++i) {
		if (raw_name[i] == '\\' && i + 1 < raw_name.size() && raw_name[i + 1] == '\n') {
			++i;
			continue;
		}
		name[written++] = raw_name[i];
	}
	parts.name = {name, written};
	return parts;
}

std::string_view tree_walking_executor::join_assignment(const assignment_parts& parts,
                                                        tl::arena_blocks& blocks) {
	char* joined = blocks.take(parts.name.size() + 1 + parts.value.size(), 1);
	std::memcpy(joined, parts.name.data(), parts.name.size());
	joined[parts.name.size()] = '=';
	if (!parts.value.empty())
		std::memcpy(joined + parts.name.size() + 1, parts.value.data(), parts.value.size());
	return {joined, parts.name.size() + 1 + parts.value.size()};
}

// The value is expanded, not stored raw: `x="a b"` assigns `a b` without the
// quotes, and `x=$y` assigns y's value. Storing the source text meant a later
// `echo $x` printed the quotes.
std::string_view tree_walking_executor::expand_assignment(std::string_view text,
                                                          tl::arena_blocks& blocks) {
	const assignment_parts parts = expand_assignment_parts(text, blocks);
	return parts.valid ? join_assignment(parts, blocks) : text;
}

// False when the assignment was REFUSED because the name is readonly, having
// reported it. POSIX 2.8.1 calls that a variable assignment error and makes it
// fatal to a non-interactive shell, which is why the result travels rather than
// being dropped here: `readonly a=1; a=2; echo not reached` must print nothing.
//
// Handed the name and the value apart (#326): joining them to `NAME=value` only
// to find the `=` again was a copy and a scan per assignment.
bool tree_walking_executor::apply_assignment_parts(const assignment_parts& parts) {
	if (is_positional_name(parts.name)) [[unlikely]]
		return _state.assign_positional(parts.name, parts.value, false);
	if (!parts.valid || _state.set(parts.name, parts.value))
		return true;
	shell_state::report_readonly({}, parts.name);
	return false;
}

// Splits NAME=value, expands the value, and applies it.
bool tree_walking_executor::apply_assignment(std::string_view text) {
	// shell_state copies the value it is handed (ADR-0007) - so this statement
	// is the whole of the expanded value's life and the owner is a local.
	tl::arena_blocks blocks{_pool};
	return apply_assignment_parts(expand_assignment_parts(text, blocks));
}

bool tree_walking_executor::apply_assignments(const tl::arena_array<std::string_view>& assignments,
                                              bool persist, bool exports) {
	const shell_state::creation_hold passing{
		_state, persist ? shell_state::creation::scalar : shell_state::creation::quiet};
	for (const auto& a : assignments) {
		const size_t eq = a.find('=');
		if (eq == std::string_view::npos)
			continue;
		// The old value is read BEFORE the new one lands, and only when it will be
		// needed: a persisting prefix has nothing to put back by definition.
		if (!persist)
			_prefix_saves.push_back(_state.save_value(a.substr(0, eq)));
		// Applied one at a time, in order, because `a=1 b=$a cmd` must see a's new
		// value - dash does the same.
		if (!apply_assignment(a) || _expansion_error)
			return false;
		if (exports) {
			const std::string_view name = a.substr(0, eq);
			if (!persist)
				_prefix_saves.back().unexport = !_state.is_exported(name);
			_state.mark_exported(name);
		}
	}
	return true;
}

// The builtins before which bash's prefix is a binding of its own: those that
// take a binding away, make one or keep it.
[[gnu::cold]] static bool binds_prefix(std::string_view name) noexcept {
	return name == "unset" || name == "local" || name == "declare" || name == "typeset" ||
	       name == "export" || name == "readonly";
}

bool tree_walking_executor::bind_prefix(const tl::arena_array<std::string_view>& assignments) {
	for (const auto& a : assignments) {
		tl::arena_blocks blocks{_pool};
		const assignment_parts parts = expand_assignment_parts(a, blocks);
		if (_expansion_error)
			return false;
		if (parts.valid && !_state.make_temporary(parts.name, parts.value)) {
			shell_state::report_readonly({}, parts.name);
			return false;
		}
	}
	return true;
}

// zsh's reserved declarations, which no function shadows.
[[gnu::cold]] static bool takes_assignments(std::string_view name) noexcept {
	return name == "export" || name == "readonly";
}

bool tree_walking_executor::prefix_persists(bool special, const command_prefix& cmd) const noexcept {
	// posixbuiltins is on in bash only in its posix mode.
	return special && !cmd.present && special_builtins_fatal();
}

void tree_walking_executor::restore_saved_prefix(size_t mark) {
	// A name the command itself made readonly cannot be put back, and POSIX says a
	// readonly variable stays readonly - so the refusal is the correct outcome here
	// rather than an error to report twice.
	//
	// By index: a restore runs write hooks and nothing that pushes, but an index
	// is what stays right if that ever changes.
	// Newest first, so a name given twice gets its first value back.
	for (size_t i = _prefix_saves.size(); i > mark; --i)
		_state.restore_value(std::move(_prefix_saves[i - 1]));
	_prefix_saves.truncate(mark);
}

namespace {

// An extended assignment's NAME: its head up to the subscript, the `+` or the
// `=` (#283).
std::string_view extended_name(std::string_view head) noexcept {
	size_t i = 0;
	while (i < head.size() && head[i] != '[' && head[i] != '+' && head[i] != '=')
		++i;
	return head.substr(0, i);
}

// Where the `]` of a list element `[key]=value` closes, one past it, or 0 when
// the element does not have that shape (#365).
uint32_t keyed_element(std::string_view text) noexcept {
	if (text.size() < 3 || text[0] != '[')
		return 0;
	const uint32_t close = syntax::subscript_end(text, 0, false);
	return close > 1 && close < text.size() && text[close] == '=' ? close : 0;
}

// The same with zsh's `[key]+=value` too, which appends to the element: one
// past the `]`, or 0.
uint32_t keyed_or_appending(std::string_view text) noexcept {
	if (text.size() < 3 || text[0] != '[')
		return 0;
	const uint32_t close = syntax::subscript_end(text, 0, false);
	if (close <= 1 || close >= text.size())
		return 0;
	if (text[close] == '=')
		return close;
	return text[close] == '+' && close + 1 < text.size() && text[close + 1] == '=' ? close : 0;
}

// Whether a list has an element of either shape. Asked only of a list the
// parser marked extended_bracket.
// How `([k]=v)` expands v: zsh's has no tilde after a colon.
value_context keyed_value_context(const shell_state& state) noexcept {
	return state.like_zsh() ? value_context::redirection_operand : value_context::assignment;
}

bool has_keyed_element(const syntax::tree& t, const syntax::node& list) noexcept {
	for (uint32_t i = 0; i < list.children_count; ++i)
		if (keyed_or_appending(t.text_of(t[t.child_of(list, i)])) != 0)
			return true;
	return false;
}

} // namespace

bool tree_walking_executor::expand_hash_list(const tree& t, const node& list, expander& ex,
                                             tl::arena_array<std::string_view>& pairs) {
	const int keyed = expand_keyed_list(t, list, ex, pairs);
	for (uint32_t i = 0; keyed == 0 && i < list.children_count; ++i)
		(void)ex.expand_word(t, t.child_of(list, i), pairs);
	return keyed >= 0;
}

int tree_walking_executor::expand_keyed_list(const tree& t, const node& list, expander& ex,
                                             tl::arena_array<std::string_view>& pairs) {
	uint32_t keyed = 0;
	for (uint32_t i = 0; i < list.children_count; ++i)
		keyed += keyed_element(t.text_of(t[t.child_of(list, i)])) != 0 ? 1 : 0;
	if (keyed == 0)
		return 0;
	if (keyed != list.children_count) {
		report("bad [key]=value syntax for associative array");
		return -1;
	}
	// A key is a word with its quotes removed and nothing split or globbed, a
	// value an assignment's: zsh 5.9 and bash agree on both.
	for (uint32_t i = 0; i < list.children_count; ++i) {
		const std::string_view text = t.text_of(t[t.child_of(list, i)]);
		const uint32_t close = keyed_element(text);
		pairs.push(ex.expand_value(text.substr(1, close - 2), value_context::redirection_operand));
		pairs.push(ex.expand_value(text.substr(close + 1), keyed_value_context(_state)));
	}
	return 1;
}

// zsh 5.9's keyed elements in a list (bash has them too). On an Array, a
// `[i]=v` element sets element i - arithmetic, 0-based under ksharrays - and
// a plain word the element after the last one set, so `(a [3]=c d)` is
// `(a '' c d)`; `[i]+=v` appends to the element's text. `name+=(...)` starts
// from the Array as it is, the words after its end. Only the plain words are
// split and globbed, and a value is an assignment's. On a hash every element
// must be keyed, and `[k]+=v` appends to the key's value.
bool tree_walking_executor::apply_keyed_list(const tree& t, const node& list,
                                             std::string_view name, bool append, expander& ex,
                                             tl::arena_blocks& blocks,
                                             tl::arena_array<std::string_view>& elements) {
	if (_state.is_hash(name)) {
		bool appending = false;
		for (uint32_t i = 0; i < list.children_count; ++i) {
			const std::string_view text = t.text_of(t[t.child_of(list, i)]);
			const uint32_t close = keyed_or_appending(text);
			if (close == 0) {
				if (_state.opts().on(zsh_opt::opt::zshdiagnostics)) {
					report_zsh({}, "bad [key]=value syntax for associative array");
					_expansion_error = true;
					no_match_failed();
					return true;
				}
				report("bad [key]=value syntax for associative array");
				return false;
			}
			appending = appending || text[close] == '+';
		}
		if (!appending) {
			if (!expand_hash_list(t, list, ex, elements))
				return false;
			if (expansion_failed(ex))
				return true;
			const std::span<const std::string_view> pairs{elements.data(), elements.size()};
			if (!(append ? _state.append_array(name, pairs) : _state.set_array(name, pairs))) {
				shell_state::report_readonly({}, name);
				return false;
			}
			return true;
		}
		tl::arena_array<std::string_view> pairs{_pool, 8};
		for (uint32_t i = 0; i < list.children_count; ++i) {
			const std::string_view text = t.text_of(t[t.child_of(list, i)]);
			const uint32_t close = keyed_or_appending(text);
			const bool plus = text[close] == '+';
			pairs.push(ex.expand_value(text.substr(1, close - 2), value_context::redirection_operand));
			pairs.push(ex.expand_value(text.substr(close + (plus ? 2 : 1)), keyed_value_context(_state)));
		}
		if (expansion_failed(ex))
			return true;
		if (!append && !_state.set_array(name, {})) {
			shell_state::report_readonly({}, name);
			return false;
		}
		for (uint32_t i = 0; i < list.children_count; ++i) {
			const std::string_view text = t.text_of(t[t.child_of(list, i)]);
			const bool plus = text[keyed_or_appending(text)] == '+';
			if (!_state.set_key(name, pairs[2 * i], pairs[2 * i + 1], plus)) {
				shell_state::report_readonly({}, name);
				return false;
			}
		}
		return true;
	}

	if (_state.opts().on(zsh_opt::opt::basharrays))
		return apply_indexed_list(t, list, name, append, ex, blocks, elements);
	if (append && !_state.close_gaps(name)) {
		shell_state::report_readonly({}, name);  // too large to fill its gaps (#349)
		return false;
	}
	// The Array as it stands, copied: the write below replaces what views of
	// it would point at.
	const auto own = [&](std::string_view v) {
		if (v.empty())
			return v;
		char* const at = blocks.take(v.size(), 1);
		std::memcpy(at, v.data(), v.size());
		return std::string_view{at, v.size()};
	};
	if (append) {
		parameter_value v;
		if (_state.lookup_value(name, v)) {
			if (v.is_array) {
				for (uint32_t i = 0; i < v.elements.count; ++i)
					elements.push(own(v.elements[i]));
			} else {
				elements.push(own(v.scalar));
			}
		}
	}
	const bool ksh = _state.opts().on(zsh_opt::opt::ksharrays);
	size_t next = elements.size();
	const auto put = [&](size_t at, std::string_view value) {
		while (elements.size() <= at)
			elements.push(std::string_view{});
		elements[at] = value;
	};
	tl::arena_array<std::string_view> words{_pool, 4};
	for (uint32_t i = 0; i < list.children_count; ++i) {
		const node_index child = t.child_of(list, i);
		const std::string_view text = t.text_of(t[child]);
		const uint32_t close = keyed_or_appending(text);
		if (close == 0) {
			words.truncate(0);
			(void)ex.expand_word(t, child, words);
			for (const std::string_view w : words)
				put(next++, w);
			continue;
		}
		int64_t first = 0;
		int64_t last = 0;
		bool range = false;
		if (ex.evaluate_subscript(text.substr(1, close - 2), first, last, range) !=
		    expansion_status::ok) {
			(void)expansion_failed(ex);
			return true;
		}
		const int64_t written = first;
		first = zsh_opt::subscript_index(first, ksh);
		if (first <= 0 || range) {
			if (!_state.opts().on(zsh_opt::opt::zshdiagnostics)) {
				report("bad subscript for direct array assignment: %lld",
				       static_cast<long long>(written));
				return false;
			}
			report_zsh({}, "bad subscript for direct array assignment: %lld",
			           static_cast<long long>(written));
			_expansion_error = true;
			no_match_failed();
			return true;
		}
		const bool plus = text[close] == '+';
		std::string_view value =
			ex.expand_value(text.substr(close + (plus ? 2 : 1)), keyed_value_context(_state));
		const auto at = static_cast<size_t>(first - 1);
		if (plus && at < elements.size() && !elements[at].empty()) {
			const std::string_view old = elements[at];
			char* const joined = blocks.take(old.size() + value.size(), 1);
			std::memcpy(joined, old.data(), old.size());
			if (!value.empty())
				std::memcpy(joined + old.size(), value.data(), value.size());
			value = {joined, old.size() + value.size()};
		}
		put(at, value);
		next = at + 1;
	}
	check_csh_null_glob(ex);
	if (expansion_failed(ex))
		return true;
	if (!_state.set_array(name, std::span<const std::string_view>{elements.data(), elements.size()})) {
		shell_state::report_readonly({}, name);
		return false;
	}
	return true;
}

// bash's `(a [3]=c d)` (#349): every value is expanded, the Array emptied unless
// the list is appended, and then each subscript is evaluated and its element
// written, in order - so `[1]=${b[0]}` reads the old Array and a subscript the
// new one. A subscript before the start ends it there, with what was written.
bool tree_walking_executor::apply_indexed_list(const tree& t, const node& list,
                                               std::string_view name, bool append, expander& ex,
                                               tl::arena_blocks& blocks,
                                               tl::arena_array<std::string_view>& elements) {
	tl::arena_array<std::string_view> texts{_pool, 8};  // the element, or empty for a plain word
	for (uint32_t i = 0; i < list.children_count; ++i) {
		const node_index child = t.child_of(list, i);
		const std::string_view text = t.text_of(t[child]);
		const uint32_t close = keyed_or_appending(text);
		if (close == 0)
			(void)ex.expand_word(t, child, elements);
		else
			elements.push(ex.expand_value(text.substr(close + (text[close] == '+' ? 2 : 1)),
			                              keyed_value_context(_state)));
		while (texts.size() < elements.size())
			texts.push(close == 0 ? std::string_view{} : text);
	}
	check_csh_null_glob(ex);
	if (expansion_failed(ex))
		return true;
	// Copied: a value may be a view of the Array emptied here.
	for (std::string_view& v : elements) {
		if (v.empty())
			continue;
		char* const at = blocks.take(v.size(), 1);
		std::memcpy(at, v.data(), v.size());
		v = {at, v.size()};
	}
	if (!(append ? _state.append_array(name, {}) : _state.set_array(name, {}))) {
		shell_state::report_readonly({}, name);
		return false;
	}
	uint64_t next = static_cast<uint64_t>(_state.element_index(name, -1)) + 1;
	for (uint32_t i = 0; i < elements.size(); ++i) {
		const std::string_view text = texts[i];
		const uint32_t close = text.empty() ? 0 : keyed_or_appending(text);
		int64_t written = 0;
		int64_t last = 0;
		bool range = false;
		if (close != 0 && ex.evaluate_subscript(text.substr(1, close - 2), written, last, range) !=
		                      expansion_status::ok) {
			(void)expansion_failed(ex);
			return true;
		}
		if (_state.put_listed(name, close == 0 ? nullptr : &written, elements[i],
		                      close != 0 && text[close] == '+', next))
			continue;
		shell_state::report_readonly({}, close == 0 ? name : text);
		return false;
	}
	return true;
}

// An array operand of `typeset` and its kin (#285), expanded as the same
// assignment before a command would be - the list's words as arguments, a
// subscript evaluated, a value as an assignment's - into a record the builtin
// assigns from in its turn. argv gets the bare name in its place.
bool tree_walking_executor::expand_declaration_operand(
	const tree& t, node_index n, expander& ex, tl::arena_array<std::string_view>& fields,
	tl::vector<shell_state::declaration_operand>& operands) {
	const node& self = t[n];
	const std::string_view head = t.text_of_token(t.token_at(self.first_token));
	const std::string_view name = extended_name(head);
	shell_state::declaration_operand operand;
	operand.index = fields.size();
	operand.list = (self.aux & syntax::extended_list) != 0;
	operand.append = (self.aux & syntax::extended_append) != 0;
	size_t eq = name.size();
	if (eq < head.size() && head[eq] == '[') {
		const uint32_t close = syntax::subscript_end(head, static_cast<uint32_t>(eq), false);
		const std::string_view subscript = head.substr(eq + 1, close - eq - 2);
		eq = close;
		operand.subscripted = true;
		if (_state.is_hash(name)) [[unlikely]] {
			// `typeset h[key]=v` on a hash: a key, not arithmetic (#365).
			operand.hash_key = true;
			operand.key.assign(ex.hash_key(
				subscript.starts_with("(e)") ? subscript.substr(3) : subscript, false));
			if (ex.fatal_error())
				return true;
		} else if (ex.evaluate_subscript(subscript, operand.first, operand.last, operand.range) !=
		           expansion_status::ok) {
			return true;  // reported, and caught with the other expansion failures
		}
	}
	if (operand.list) {
		tl::arena_array<std::string_view> elements{_pool, 8};
		// `([k]=v ...)` is a hash's pairs (#365), whatever the builtin then
		// makes of the name; a list mixing both shapes is read as words.
		bool mixed = false;
		const bool bash = _state.opts().on(zsh_opt::opt::basharrays);
		{
			uint32_t keyed = 0;
			for (uint32_t i = 0; i < self.children_count; ++i) {
				const std::string_view text = t.text_of(t[t.child_of(self, i)]);
				keyed += keyed_element(text) != 0 ? 1 : 0;
				mixed = mixed || (bash && keyed_element(text) == 0 && keyed_or_appending(text) != 0);
			}
			mixed = mixed || (keyed != 0 && keyed != self.children_count);
		}
		if (!mixed && expand_keyed_list(t, self, ex, elements) == 1)
			operand.keyed = true;
		if (mixed) [[unlikely]] {
			// `(a [3]=c d)`: an Array's, each plain word a pair of its own.
			operand.mixed = true;
			tl::arena_array<std::string_view> words{_pool, 4};
			for (uint32_t i = 0; i < self.children_count; ++i) {
				const node_index child = t.child_of(self, i);
				const std::string_view text = t.text_of(t[child]);
				const uint32_t close = bash ? keyed_or_appending(text) : keyed_element(text);
				if (close != 0) {
					const bool plus = text[close] == '+';
					elements.push(ex.expand_value(text.substr(1, close - 2),
					                              value_context::redirection_operand));
					elements.push(ex.expand_value(text.substr(close + (plus ? 2 : 1)),
					                              keyed_value_context(_state)));
					operand.plain.push_back(plus ? 2 : 0);
					continue;
				}
				words.truncate(0);
				(void)ex.expand_word(t, child, words);
				for (const std::string_view w : words) {
					elements.push(std::string_view{});
					elements.push(w);
					operand.plain.push_back(1);
				}
			}
		}
		for (uint32_t i = 0; !operand.keyed && !operand.mixed && i < self.children_count; ++i)
			(void)ex.expand_word(t, t.child_of(self, i), elements);
		operand.values.reserve(elements.size());
		for (const std::string_view e : elements)
			operand.values.emplace_back(e);
	} else {
		operand.values.emplace_back(ex.expand_value(head.substr(eq + 1), value_context::assignment));
	}
	fields.push(name);
	operands.push_back(std::move(operand));
	return true;
}

// An assignment as `set -x` shows it, in `blocks`: `head` then the values,
// `f=( a b )` for a list, each quoted as a traced word is outside POSIX's sh.
[[gnu::cold, gnu::noinline]] std::string_view tree_walking_executor::traced_list(std::string_view head,
                                                    std::span<const std::string_view> values,
                                                    tl::arena_blocks& blocks, bool list) {
	const bool quoted = _state.current_emulation().shell != emulation::sh;
	tl::string shown{head};
	if (list)
		shown.append("( ");
	for (const std::string_view v : values) {
		if (quoted)
			put_trace_word(shown, v, _state.current_emulation().shell);
		else
			shown.append(v);
		if (list)
			shown.push_back(' ');
	}
	if (list)
		shown.push_back(')');
	char* line = blocks.take(shown.size() == 0 ? 1 : shown.size(), 1);
	std::memcpy(line, shown.data(), shown.size());
	return {line, shown.size()};
}

bool tree_walking_executor::apply_extended_assignment(const tree& t, node_index n,
                                                      tl::arena_blocks& blocks,
                                                      tl::arena_array<std::string_view>& traced) {
	const node& self = t[n];
	const std::string_view head = t.text_of_token(t.token_at(self.first_token));
	const std::string_view name = extended_name(head);
	const bool append = (self.aux & syntax::extended_append) != 0;
	// The `=` after the name and its subscript: `f[i=1]=v` has one inside.
	size_t eq = name.size();
	std::string_view subscript;
	if (eq < head.size() && head[eq] == '[') {
		const uint32_t close = syntax::subscript_end(head, static_cast<uint32_t>(eq), false);
		subscript = head.substr(eq + 1, close - eq - 2);
		eq = close;
	}
	if (append)
		++eq;
	if ((self.aux & syntax::extended_subscript) != 0 && subscript.empty() && _state.like_zsh())
		[[unlikely]] {
		report_zsh({}, "not an identifier: %.*s[]", static_cast<int>(name.size()), name.data());
		_expansion_error = true;
		zsh_expansion_failed(false);
		return true;
	}
	expander ex = make_expander();
	if ((self.aux & syntax::extended_subscript) != 0)
		return apply_element_assignment(t, n, head, name, subscript, eq, ex, blocks, traced);
	if ((self.aux & syntax::extended_list) != 0) {
		ex.take_list_words();
		// Every word of the list expanded as a command's argument is - split,
		// globbed, quote-removed - into ONE run of fields, then copied in whole.
		tl::arena_array<std::string_view> elements{_pool, 8};
		// zsh's keyed elements, `([k]=v w [k]+=v ...)`, out of line: the parser
		// marked a list with a word that opens with `[`.
		if ((self.aux & syntax::extended_bracket) != 0 && has_keyed_element(t, self)) [[unlikely]] {
			if (!apply_keyed_list(t, self, name, append, ex, blocks, elements))
				return false;
			if (_expansion_error)
				return true;
		} else {
			// A hash's `([k]=v ...)` (#365) is pairs, each half one value; out of
			// line, so the indexed path is the size it was.
			if (_state.is_hash(name)) [[unlikely]] {
				if (!expand_hash_list(t, self, ex, elements))
					return false;
			} else {
				for (uint32_t i = 0; i < self.children_count; ++i)
					(void)ex.expand_word(t, t.child_of(self, i), elements);
			}
			check_csh_null_glob(ex);
			// Checked BEFORE anything lands, as a scalar assignment's is.
			if (expansion_failed(ex))
				return true;
			const std::span<const std::string_view> list{elements.data(), elements.size()};
			if (!(append ? _state.append_array(name, list) : _state.set_array(name, list))) {
				shell_state::report_readonly({}, name);
				return false;
			}
		}
		if (_state.opts().trace)
			traced.push(traced_list(head, {elements.data(), elements.size()}, blocks));
		return true;
	}
	// `NAME+=value`: one more element of an Array, or more text on a scalar.
	const std::string_view written = head.substr(eq + 1);
	const std::string_view value = is_plain_assignment_value(written)
	                                   ? written
	                                   : ex.expand_value(written, value_context::assignment);
	if (expansion_failed(ex))
		return true;
	bool ok = false;
	if (is_positional_name(name)) [[unlikely]] {
		ok = _state.assign_positional(name, value, true);
	} else if (_state.is_hash(name) && !_state.opts().on(zsh_opt::opt::ksharrays)) [[unlikely]] {
		// zsh's `h+=str` makes h the scalar `str`, as `h=str` does.
		ok = _state.set(name, value);
	} else if (_state.is_array(name)) {
		// Under ksharrays `f+=v` is `f[0]+=v`, as `$f` is `${f[0]}` (#345),
		// and bash's `h+=v` is `h[0]+=v` (#365).
		const std::string_view one[] = {value};
		ok = !_state.opts().on(zsh_opt::opt::ksharrays) ? _state.append_array(name, one)
		     : _state.is_hash(name)                     ? _state.set_key(name, "0", value, true)
		                                                : _state.append_element(name, 1, value);
	} else {
		ok = _state.append_scalar(name, value);
	}
	if (!ok) {
		shell_state::report_readonly({}, name);
		return false;
	}
	if (_state.opts().trace)
		traced.push(traced_list(head.substr(0, eq + 1), {&value, 1}, blocks, false));
	return true;
}

// What apply_element_assignment does with a hash (#365): the subscript is a
// key, never arithmetic, and `(e)` takes the rest as written, zsh's way to say
// `*` is a key.
bool tree_walking_executor::apply_key_assignment(const tree& t, node_index n, expander& ex,
                                                 tl::arena_blocks& blocks,
                                                 tl::arena_array<std::string_view>& traced) {
	// Read off the node again rather than passed in: the fewer arguments,
	// the less the call costs the indexed path it sits in.
	const node& self = t[n];
	const std::string_view head = t.text_of_token(t.token_at(self.first_token));
	const std::string_view name = extended_name(head);
	const bool append = (self.aux & syntax::extended_append) != 0;
	const bool list = (self.aux & syntax::extended_list) != 0;
	const uint32_t close = syntax::subscript_end(head, static_cast<uint32_t>(name.size()), false);
	const std::string_view subscript = head.substr(name.size() + 1, close - name.size() - 2);
	const size_t eq = close + (append ? 1 : 0);
	// A search - `(i)`, `(R)`, `(ne:2:)` - names no key to write; zsh calls it a
	// slice too. Letters that are no flags are the key's own text.
	bool search = false;
	if (subscript.starts_with('(') && !_state.opts().on(zsh_opt::opt::basharrays)) [[unlikely]] {
		const std::string_view flags = subscript.substr(1, subscript.find(')') - 1);
		search = flags.find_first_of("iIrRkK") != std::string_view::npos &&
		         flags.find_first_not_of("iIrRkKewfpnb:0123456789-") == std::string_view::npos;
	}
	if (list || subscript == "@" || subscript == "*" || search) {
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "%.*s: attempt to set slice of associative array",
			           static_cast<int>(name.size()), name.data());
		else
			report("%.*s: attempt to set slice of associative array",
			       static_cast<int>(name.size()), name.data());
		return false;
	}
	const std::string_view key =
		ex.hash_key(subscript.starts_with("(e)") ? subscript.substr(3) : subscript, false);
	if (expansion_failed(ex))
		return true;
	const std::string_view value =
		ex.expand_value(head.substr(eq + 1), value_context::assignment);
	if (expansion_failed(ex))
		return true;
	if (!_state.set_key(name, key, value, append)) {
		shell_state::report_readonly({}, name);
		return false;
	}
	if (_state.opts().trace) {
		// `h[key]=value`, with the key as it landed.
		tl::string head_text{name};
		head_text.push_back('[');
		head_text.append(key);
		head_text.append(append ? "]+=" : "]=");
		traced.push(traced_list(head_text.view(), {&value, 1}, blocks, false));
	}
	return true;
}

// What zsh refuses of a subscript's write: a list, assigned or appended, into a
// scalar or a number, and an append into a number's characters. False, having
// said so.
[[gnu::cold]] bool tree_walking_executor::refuse_element_list(std::string_view name, bool list) {
	parameter_value now;
	if (!_state.lookup_value(name, now) || now.is_array)
		return true;
	const bool numeric = (_state.attributes(name) & shell_state::attr_integer) != 0;
	if (!list && !numeric)
		return true;
	const bool zsh = _state.opts().on(zsh_opt::opt::zshdiagnostics);
	if (list) {
		if (zsh)
			report_zsh({}, "%.*s: attempt to assign array value to non-array",
			           static_cast<int>(name.size()), name.data());
		else
			report("%.*s: attempt to assign array value to non-array",
			       static_cast<int>(name.size()), name.data());
	} else if (zsh) {
		report_zsh({}, "attempt to add to slice of a numeric variable");
	} else {
		report("%.*s: attempt to add to slice of a numeric variable",
		       static_cast<int>(name.size()), name.data());
	}
	return false;
}

// zsh's `f[i]+=(...)`: the list goes in AFTER element `at`, counted back from
// the end when negative; one before the start inserts at the start.
[[gnu::cold]] bool tree_walking_executor::insert_elements(std::string_view name, int64_t at,
                                                          std::span<const std::string_view> with) {
	parameter_value now;
	const int64_t count = _state.lookup_value(name, now) && now.is_array
	                          ? _state.element_index(name, -1) + 1
	                          : 0;
	const int64_t end = at < 0 ? count + at + 1 : at;
	const int64_t after = end > 0 ? end : 0;
	// `a > b` is an insertion before `a`, which splice writes nothing over.
	return _state.splice(name, after + 1, after, with);
}

// `f[@]=...` and `f[*]+=...`: the name as a whole, as zsh has them.
[[gnu::cold]] bool tree_walking_executor::apply_whole_assignment(
	const tree& t, node_index n, std::string_view head, std::string_view name, size_t eq,
	expander& ex, tl::arena_blocks& blocks, tl::arena_array<std::string_view>& traced) {
	const node& self = t[n];
	const bool append = (self.aux & syntax::extended_append) != 0;
	const bool list = (self.aux & syntax::extended_list) != 0;
	if (list && !refuse_element_list(name, true))
		return false;
	tl::arena_array<std::string_view> values{_pool, 8};
	if (list) {
		for (uint32_t i = 0; i < self.children_count; ++i)
			(void)ex.expand_word(t, t.child_of(self, i), values);
	} else {
		values.push(ex.expand_value(head.substr(eq + 1), value_context::assignment));
	}
	if (expansion_failed(ex))
		return true;
	const std::span<const std::string_view> with{values.data(), values.size()};
	parameter_value now;
	const bool scalar = _state.lookup_value(name, now) && !now.is_array;
	bool ok = false;
	if (scalar && !list)
		ok = append ? _state.append_scalar(name, values[0]) : _state.set(name, values[0]);
	else if (append && !list && now.is_array && _state.opts().on(zsh_opt::opt::ksharrays))
		ok = _state.append_element(name, 1, values[0]);  // as `f+=v` is there
	else
		ok = append ? _state.append_array(name, with) : _state.set_array(name, with);
	if (!ok) {
		shell_state::report_readonly({}, name);
		return false;
	}
	if (_state.opts().trace)
		traced.push(traced_list(head.substr(0, eq + 1), with, blocks, list));
	return true;
}

// `f[i]=v`, `f[i]+=v`, `f[a,b]=v`, `f[i]=(...)` and `f[a,b]=(...)` (#283 step
// 4). The subscript is evaluated first, then the value, as zsh orders them, and
// nothing is written until both have expanded.
bool tree_walking_executor::apply_element_assignment(const tree& t, node_index n,
                                                     std::string_view head, std::string_view name,
                                                     std::string_view subscript, size_t eq,
                                                     expander& ex, tl::arena_blocks& blocks,
                                                     tl::arena_array<std::string_view>& traced) {
	const node& self = t[n];
	const bool append = (self.aux & syntax::extended_append) != 0;
	const bool list = (self.aux & syntax::extended_list) != 0;
	if (_state.is_hash(name)) [[unlikely]]
		return apply_key_assignment(t, n, ex, blocks, traced);
	// `f[@]` and `f[*]` are the whole name: `f[@]+=x` is `f+=x`.
	if ((subscript == "@" || subscript == "*") && !_state.opts().on(zsh_opt::opt::basharrays))
		[[unlikely]]
		return apply_whole_assignment(t, n, head, name, eq, ex, blocks, traced);
	int64_t first = 0;
	int64_t last = 0;
	bool range = false;
	// Flags (#368, #394) find their positions in what the name holds now,
	// past ksharrays already - so does arithmetic read with them, which a
	// parenthesis anywhere routes there; plain arithmetic is shifted below.
	const bool flagged = subscript.find('(') != std::string_view::npos &&
	                     !_state.opts().on(zsh_opt::opt::basharrays);
	const expansion_status where =
		flagged ? ex.flagged_write_subscript(name, subscript, first, last, range)
		        : ex.evaluate_subscript(subscript, first, last, range);
	if (where != expansion_status::ok) {
		(void)expansion_failed(ex);
		return true;
	}
	if (list && _state.opts().on(zsh_opt::opt::basharrays)) [[unlikely]] {
		report("%.*s: cannot assign list to array member",
		       static_cast<int>(name.size() + subscript.size() + 2), head.data());
		return false;
	}
	if (append && !refuse_element_list(name, list)) [[unlikely]]
		return false;
	tl::arena_array<std::string_view> values{_pool, 8};
	if (list) {
		for (uint32_t i = 0; i < self.children_count; ++i)
			(void)ex.expand_word(t, t.child_of(self, i), values);
	} else {
		values.push(ex.expand_value(head.substr(eq + 1), value_context::assignment));
	}
	if (expansion_failed(ex))
		return true;
	const std::span<const std::string_view> with{values.data(), values.size()};
	const bool ksh = _state.opts().on(zsh_opt::opt::ksharrays);  // 0-based (#345)
	if (!flagged) {
		first = zsh_opt::subscript_index(first, ksh);
		last = zsh_opt::subscript_index(last, ksh);
	}
	if (first == 0 && !ksh) [[unlikely]] {
		// A range from 0 starts at 1, as zsh's does: `s[0,3]=x` replaces the
		// first three characters. Alone, 0 is the first element only under
		// kshzerosubscript, and otherwise refused.
		if (range ? last != 0 : _state.opts().on(zsh_opt::opt::kshzerosubscript))
			first = 1;
		if (!range)
			last = first;
	}
	bool ok = false;
	if (append && list) [[unlikely]]
		ok = insert_elements(name, range ? last : first, with);
	else if (append)
		// zsh's `f[a,b]+=v` appends to the element the range ends at.
		ok = _state.append_element(name, range ? last : first, values[0]);
	else if (list || range)
		ok = _state.splice(name, first, range ? last : first, with, list);
	else
		ok = _state.set_element(name, first, values[0]);
	if (!ok) {
		// Asked after the write, which knew it: an Array's costs no lookup.
		if (list && !append && !refuse_element_list(name, true))
			return false;
		// bash words a bad subscript with the element: `a[-9]: bad array subscript`.
		shell_state::report_readonly(
			{}, _state.opts().on(zsh_opt::opt::basharrays) && !_state.is_readonly(name)
			        ? head.substr(0, name.size() + subscript.size() + 2)
			        : name);
		return false;
	}
	if (_state.opts().trace) {
		// The head as written, then what landed: `f[2]=v`, `f[2]=( a b )`.
		if (list)
			traced.push(traced_list(head.substr(0, eq + 1), {values.data(), values.size()}, blocks));
		else
			traced.push(traced_list(head.substr(0, eq + 1), {values.data(), 1}, blocks, false));
	}
	return true;
}

// zsh's GLOB_ASSIGN: `name=pattern` globs, and more than one word makes the
// name an Array. One word replaces the name, attributes and all - `integer
// x; x=*2` leaves x a plain scalar, as zsh does. -1 when `text` has no
// pattern and is an ordinary assignment; otherwise the status, 0 for done.
[[gnu::cold]] int tree_walking_executor::glob_assignment(std::string_view text,
                                                         tl::arena_blocks& blocks,
                                                         tl::arena_array<std::string_view>& traced) {
	const size_t eq = text.find('=');
	if (eq == std::string_view::npos)
		return -1;
	const std::string_view name = text.substr(0, eq);
	const std::string_view value = text.substr(eq + 1);
	if (value.find_first_of("*?[") == std::string_view::npos)
		return -1;
	expander ex = make_expander();
	tl::arena_array<std::string_view> fields{_pool, 8};
	(void)ex.expand_globbed_target(value, fields);
	if (expansion_failed(ex))
		return _no_match ? 1 : kExpansionError;
	bool ok = false;
	if (fields.size() == 1) {
		ok = _state.unset(name) && _state.set(name, fields[0]);
	} else {
		ok = _state.set_array(name, {fields.data(), fields.size()});
	}
	if (!ok) {
		shell_state::report_readonly({}, name);
		return assignment_error();
	}
	if (_state.opts().trace)
		traced.push(traced_list(text.substr(0, eq + 1), {fields.data(), fields.size()}, blocks,
		                        fields.size() != 1));
	return 0;
}

int tree_walking_executor::apply_assignments_in_order(const tree& t, node_index n,
                                                      tl::arena_blocks& blocks,
                                                      tl::arena_array<std::string_view>& traced) {
	const node& self = t[n];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		const node_kind kind = t[child].kind;
		if (kind == node_kind::assignment) {
			if (_state.opts().on(zsh_opt::opt::globassign)) [[unlikely]] {
				if (const int globbed = glob_assignment(t.text_of(t[child]), blocks, traced);
				    globbed >= 0) {
					if (globbed != 0)
						return globbed;
					continue;
				}
			}
			const assignment_parts parts = t.has_process_subs()
				? expand_assignment_parts_of(t, child, blocks)
				: expand_assignment_parts(t.text_of(t[child]), blocks);
			// Checked BEFORE the assignment lands: dash leaves x unset after
			// `sh -u -c 'x=${y}'` rather than assigning the empty string it never
			// managed to expand.
			if (_expansion_error)
				return _no_match ? 1 : kExpansionError;
			if (!apply_assignment_parts(parts))
				return assignment_error();
			// Joined only for `set -x`, the one reader of `traced` (#326).
			if (_state.opts().trace) {
				if (_state.current_emulation().shell == emulation::sh) {
					traced.push(join_assignment(parts, blocks));
				} else {
					// zsh's and bash's `z=''`, `y='p q'`.
					tl::string shown{parts.name};
					shown.push_back('=');
					put_trace_word(shown, parts.value, _state.current_emulation().shell);
					char* line = blocks.take(shown.size(), 1);
					std::memcpy(line, shown.data(), shown.size());
					traced.push({line, shown.size()});
				}
			}
		} else if (kind == node_kind::extended_assignment) {
			if (!apply_extended_assignment(t, child, blocks, traced))
				return assignment_error();
			if (_expansion_error)
				return _no_match ? 1 : kExpansionError;
		}
	}
	return 0;
}

// `NAME+=value` in front of a command, as the plain assignment it amounts to;
// empty for an Array or a hash, or when no command follows.
[[gnu::cold, gnu::noinline]] std::string_view tree_walking_executor::appended_prefix(
	const tree& t, node_index n, tl::arena_blocks& blocks) {
	const std::string_view head = t.text_of_token(t.token_at(t[n].first_token));
	const std::string_view name = extended_name(head);
	if (is_positional_name(name) || _state.is_array(name))
		return {};
	const bool integer = (_state.attributes(name) & shell_state::attr_integer) != 0;
	tl::string text{name};
	// By name, so a float adds its double; nothing when it is unset.
	text += integer ? "=$((${" : "=${";
	text.append(name);
	if (integer) {
		text += "+";
		text.append(name);
	}
	text += integer ? "}+(" : "-}";
	text.append(head.substr(name.size() + 2));
	if (integer)
		text += ")))";
	char* const kept = blocks.take(text.size(), 1);
	std::memcpy(kept, text.data(), text.size());
	return {kept, text.size()};
}

// bash's `a=(1 2) cmd` gives the command the text `(1 2)`; `a[1]=x cmd` gives
// it nothing, and is named.
[[gnu::cold, gnu::noinline]] std::string_view tree_walking_executor::bash_prefix(
	const tree& t, node_index n, tl::arena_blocks& blocks) {
	const node& self = t[n];
	const std::string_view head = t.text_of_token(t.token_at(self.first_token));
	const std::string_view name = extended_name(head);
	if ((self.aux & syntax::extended_subscript) != 0) {
		const size_t end = syntax::subscript_end(head, static_cast<uint32_t>(name.size()), false);
		report("`%.*s': not a valid identifier", static_cast<int>(end), head.data());
		return {};
	}
	tl::string text{name};
	text.append("=(");
	for (uint32_t i = 0; i < self.children_count; ++i) {
		if (i != 0)
			text.push_back(' ');
		text.append(t.text_of(t[t.child_of(self, i)]));
	}
	text.push_back(')');
	char* const kept = blocks.take(text.size(), 1);
	std::memcpy(kept, text.data(), text.size());
	return {kept, text.size()};
}

int tree_walking_executor::refuse_extended_prefix(const tree& t, node_index n) {
	if (!_saw_extended_assignment)
		return 0;
	const node& self = t[n];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		if (t[child].kind != node_kind::extended_assignment ||
		    (t[child].aux & syntax::extended_operand) != 0)
			continue;
		const std::string_view name =
			extended_name(t.text_of_token(t.token_at(t[child].first_token)));
		report("%.*s: an array assignment cannot prefix a command",
		       static_cast<int>(name.size()), name.data());
		break;
	}
	return assignment_error();
}


bool tree_walking_executor::expand_prefix(const tl::arena_array<std::string_view>& assignments,
                                          tl::arena_array<std::string_view>& expanded,
                                          tl::arena_blocks& blocks) {
	// `a=1 b=$a cmd` reads the new `a`: each value is set for the ones after it,
	// and put back once all are read.
	const shell_state::creation_hold passing{_state, shell_state::creation::quiet};
	const size_t mark = _prefix_saves.size();
	for (size_t i = 0; i < assignments.size(); ++i) {
		const std::string_view text = expand_assignment(assignments[i], blocks);
		expanded.push(text);
		// A fatal expansion error - `set -u` on an unset parameter, or `${x?}` - stops
		// the command rather than exporting the empty string it could not expand.
		if (_expansion_error)
			break;
		if (i + 1 == assignments.size() ||
		    assignments[i + 1].find_first_of("$`") == std::string_view::npos)
			continue;
		// `expanded` holds every value so far, set or not.
		for (size_t k = _prefix_saves.size() - mark; k <= i; ++k) {
			const size_t eq = expanded[k].find('=');
			_prefix_saves.push_back(_state.save_value(expanded[k].substr(0, eq)));
			if (!_state.set(expanded[k].substr(0, eq), expanded[k].substr(eq + 1)))
				(void)shell_state::take_readonly_report();
		}
	}
	restore_prefix(mark);
	return !_expansion_error;
}

// A variable assignment error, applied where POSIX 2.8.1 puts it: the shell exits
// when it is not interactive, and reports and carries on when it is. One function
// because every assignment site - a bare `x=1`, a command prefix, a `for` variable,
// `exec`'s prefix, a function call's prefix - must not decide it separately.
//
// EXCEPT UNDER errorabort (#285, #329, owner 2026-12-19): zsh's
// error abort, status 1, contained by the nearest `eval`, dot script or
// subshell. See abort_to_eval.
[[gnu::cold]] int tree_walking_executor::assignment_error() {
	// zsh's error abort takes every refused write, not only a readonly one:
	// `eval 'a[0]=x'` is status 1 and the script goes on.
	(void)shell_state::take_readonly_report();
	if (shell_state::take_integer_report())
		return discard_to_top(1);
	if (_state.opts().on(zsh_opt::opt::errorabort)) {
		_arithmetic_abort = false;
		return abort_to_eval();
	}
	if (!_state.interactive() || _state.is_command_string())
		_exit_requested = true;
	return kExpansionError;
}

// `zsh -f` abandons a script after a refused readonly write and exits 1; an
// `eval` returns 1 and its caller carries on, a dot script returns 126, a
// `( )` or `$( )` exits 1, and a prompt abandons the line, all measured on zsh
// 5.9. ONE UNWIND: `_exit_requested` already stops every list, loop, function,
// `eval` and dot script, and a forked child exits on it, so the abort is that
// flag plus `_aborting`, which run_eval_builtin, run_dot_script and run_input
// read to stop it (contain_abort). The success path pays nothing.
[[gnu::cold]] int tree_walking_executor::abort_to_eval() {
	// Already on the way out from inside a math function: no abort, an exit.
	if (_exit_from_math >= 0 && _exit_requested)
		return _exit_from_math;
	if (stack_room::take_ended())
		return unwind_for_stack();
	_exit_requested = true;
	_aborting = true;
	_state.set_last_status(1);
	return 1;
}

// The shell holds more than its share of memory (#493), and nothing refused it
// on the way: the command that did it fails as an expansion error of this
// preset does. The text of a layered `$( )` that did is the substitution's to
// fail for: the body ends here, and `capture`'s caller finds the limit passed.
[[gnu::cold, gnu::noinline]] void tree_walking_executor::memory_limit_passed(const char* what) {
	if (_state.layer_depth() != 0 && _state.captured_output() != nullptr) {
		_exit_requested = true;
		_state.set_last_status(128 + SIGPIPE);
		return;
	}
	(void)tl::memory_limit::take();
	if (_expansion_error)
		return;  // the command failed of it, or of something else, and said so
	constexpr const char* kWords = "%stoo large: the shell may hold %llu MiB of memory";
	if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, kWords, what, tl::memory_limit::mebibytes());
	else
		report(kWords, what, tl::memory_limit::mebibytes());
	if (_state.opts().on(zsh_opt::opt::errorabort)) {
		(void)abort_to_eval();
		return;
	}
	_state.set_last_status(kExpansionError);
	if (!_state.interactive() || _state.is_command_string())
		_exit_requested = true;
	else
		abandon_line(kExpansionError);
}

[[gnu::cold]] int tree_walking_executor::discard_to_top(int status) {
	if (_state.in_subshell() || _state.is_command_string()) {
		_exit_requested = true;
		return _state.is_command_string() ? 1 : status;
	}
	abandon_line(status);
	return status;
}

// One `set -x` trace line.
//
// PS4 is expanded on every line - option-p.tst's `$PS4` case sets it to
// `${foo#X} ` and requires the expansion, not the literal - and defaults to
// `+ `, whose trailing space is part of the default rather than added here.
//
// `prefix` holds ALREADY-EXPANDED `NAME=value` assignments; `argv` the expanded
// words. Tracing is what the expansion is for: `+ echo bar` is the point, not
// `+ echo $foo`.
//
// zsh's PS4 is a PROMPT (#395): `+%N:%i> ` names the function and its line,
// and PROMPT_SUBST, when set, expands `$` in it first as in any prompt. Under
// POSIX's sh promptpercent is off, and PS4 is the parameter expansion it was.
namespace {

// The length of the valid UTF-8 sequence at `at`, or 0 when there is none.
size_t utf8_run(std::string_view s, size_t at) noexcept {
	const auto lead = static_cast<unsigned char>(s[at]);
	const size_t n = lead >= 0xf5 ? 0 : lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc2 ? 2 : 0;
	if (n == 0 || at + n > s.size())
		return 0;
	for (size_t i = 1; i < n; ++i)
		if ((static_cast<unsigned char>(s[at + i]) & 0xc0) != 0x80)
			return 0;
	return n;
}

} // namespace

void tree_walking_executor::trace_prefix(tl::string& line) {
	static constexpr int kPromptPercent = zsh_opt::row("promptpercent");
	static_assert(kPromptPercent >= 0);
	std::string_view raw;
	if (!_state.lookup("PS4", raw)) {
		line.append("+ ");
	} else if (_state.zsh_option_on(static_cast<size_t>(kPromptPercent))) {
		expand_prompt(_state, raw, prompt_expansion::full, line);
	} else {
		// A separate expander with NO runner: a command substitution in PS4 would
		// otherwise recurse into tracing itself.
		expander ex{_pool, _state, nullptr, false, &_state, &_state, false,
		            zsh_opt::option_flags{_state.opts().flags}};
		line.append(ex.expand_value(raw, value_context::assignment));
	}
	// bash says the first character once more for each `eval`, dot script, trap
	// and `$( )` the command is in.
	if (_state.current_emulation().shell != emulation::bash || line.empty())
		return;
	const size_t one = std::max<size_t>(utf8_run(line.view(), 0), 1);
	const tl::string once{line.view()};
	line.clear();
	using kind = shell_state::call_frame::kind;
	for (const shell_state::call_frame* f = &_state.call_frame_now(); f != nullptr; f = f->outer)
		if (f->what == kind::eval || f->what == kind::file || f->what == kind::trap ||
		    f->what == kind::command_subst)
			line.append(once.view().substr(0, one));
	line.append(once.view());
}

// A word as zsh's and bash's xtrace write it (zsh's quotedzputs): bare when
// nothing in it is special, `''` when empty, `$'...'` when it holds a byte no
// terminal prints (`\C-A`, `\M-\C-@`), single quotes otherwise - a quote
// inside as `'\''`, and no empty `''` left at either end by one there.
[[gnu::cold, gnu::noinline]] void put_trace_word(tl::string& out, std::string_view w, emulation shell) {
	if (w.empty()) {
		out.append("''");
		return;
	}
	bool special = false;
	bool unprintable = false;
	for (size_t i = 0; i < w.size(); ++i) {
		const auto u = static_cast<unsigned char>(w[i]);
		if (u >= 0x80) {
			const size_t n = utf8_run(w, i);
			unprintable = unprintable || n == 0;
			i += n == 0 ? 0 : n - 1;
		} else if (u < 0x20 || u == 0x7f) {
			unprintable = true;
		} else if (shell == emulation::bash
		               ? std::strchr("$^*()|{}[]`<>?;&!\\'\" ", static_cast<char>(u)) != nullptr ||
		                     (u == '#' && i == 0) ||
		                     (u == '~' && (i == 0 || w[i - 1] == '=' || w[i - 1] == ':'))
		               : std::strchr("#$^*()=|{}[]`<>?~;&\\'\" ", static_cast<char>(u)) != nullptr ||
		                     (u == '!' && zsh_opt::bang_is_special())) {
			special = true;
		}
	}
	if (unprintable && shell == emulation::bash && modifier::append_ansi_c_quoted(w, out))
		return;
	if (unprintable) {
		out.append("$'");
		for (size_t i = 0; i < w.size(); ++i) {
			auto u = static_cast<unsigned char>(w[i]);
			if (u >= 0x80) {
				if (const size_t n = utf8_run(w, i); n != 0) {
					out.append(w.substr(i, n));
					i += n - 1;
					continue;
				}
				out.append("\\M-");
				u &= 0x7f;
			}
			if (u == '\n') {
				out.append("\\n");
			} else if (u == '\t') {
				out.append("\\t");
			} else if (u == '\\' || u == '\'') {
				out.push_back('\\');
				out.push_back(static_cast<char>(u));
			} else if (u < 0x20 || u == 0x7f) {
				out.append("\\C-");
				out.push_back(u == 0x7f ? '?' : static_cast<char>(u + 0x40));
			} else {
				out.push_back(static_cast<char>(u));
			}
		}
		out.push_back('\'');
		return;
	}
	if (!special) {
		out.append(w);
		return;
	}
	const bool rc = shell != emulation::bash && zsh_opt::rc_quotes();
	tl::string quoted;
	quoted.push_back('\'');
	for (const char c : w) {
		if (c == '\'')
			quoted.append(rc ? "''" : "'\\''");
		else
			quoted.push_back(c);
	}
	quoted.push_back('\'');
	std::string_view shown = quoted.view();
	if (!rc && w.front() == '\'')
		shown.remove_prefix(2);
	if (!rc && w.back() == '\'' && shown.size() >= 2)
		shown.remove_suffix(2);
	out.append(shown);
}

// stderr, per POSIX, and written whole so a trace line cannot be interleaved
// with a child's output half-way through.
void tree_walking_executor::write_trace(std::string_view line) {
	const int fd = _state.trace_fd() >= 0 ? _state.trace_fd() : _xtrace_fd;
	if (fd == STDERR_FILENO) [[likely]] {
		std::fwrite(line.data(), 1, line.size(), stderr);
		return;
	}
	while (!line.empty()) {
		const ssize_t wrote = ::write(fd, line.data(), line.size());
		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return;
		line.remove_prefix(static_cast<size_t>(wrote));
	}
}

[[gnu::cold, gnu::noinline]] bool tree_walking_executor::trace_assignment(tl::string& line, const char* word,
                                                                         size_t index, const tree& t,
                                                                         node_index n) {
	const std::string_view text = _state.argument(word);
	const emulation shell = _state.current_emulation().shell;
	for (const shell_state::declaration_operand& op : _state.declaration_operands()) {
		if (op.index != index || op.text != word)
			continue;
		if (!op.list) {  // `a[2]=x`
			tl::string name{text};
			name.push_back('[');
			if (op.hash_key)
				name.append(op.key.view());
			else
				name.append(tl::decimal{op.first}.view());
			name.push_back(']');
			put_trace_word(line, name.view(), shell);
			line.push_back('=');
			if (!op.values.empty() && !op.values[0].empty())
				put_trace_word(line, op.values[0].view(), shell);
			return true;
		}
		line.append(text).append(op.append ? "+=( " : "=( ");
		for (size_t i = 0; i < op.values.size(); ++i) {
			const bool key = (op.keyed || op.mixed) && i % 2 == 0;
			if (key && op.mixed && op.plain[i / 2] == 1)
				continue;
			line.append(key ? "[" : "");
			put_trace_word(line, op.values[i].view(), shell);
			line.append(key ? "]=" : " ");
		}
		line.push_back(')');
		return true;
	}
	const size_t eq = text.find('=');
	if (eq == std::string_view::npos)
		return false;
	// Written as one: `"x=1"` is a word.
	const node& command = t[n];
	uint32_t i = 0;
	while (i < command.children_count && !t.text_of(t[t.child_of(command, i)]).starts_with(text.substr(0, eq + 1)))
		++i;
	if (i == command.children_count)
		return false;
	line.append(text.substr(0, eq + 1));
	put_trace_word(line, text.substr(eq + 1), shell);
	return true;
}

void tree_walking_executor::trace_command(const tl::arena_array<std::string_view>& prefix,
                                          char* const* argv, const tree* t, node_index n) {
	tl::string line;
	trace_prefix(line);
	// zsh and bash quote a word that needs it; POSIX's sh and dash do not.
	const bool quoted = _state.current_emulation().shell != emulation::sh;
	bool first = true;
	for (const auto& p : prefix) {
		if (!first)
			line += ' ';
		line.append(p);
		first = false;
	}
	bool declares = false;
	if (t != nullptr && _state.like_zsh() && (syntax::declares_arrays(argv[0]) || syntax::posix_declaration(argv[0])))
		for (uint32_t i = 0; i < (*t)[n].children_count; ++i)
			if (const node& word = (*t)[t->child_of((*t)[n], i)]; word.kind == node_kind::word) {
				declares = t->text_of(word) == argv[0];
				break;
			}
	for (size_t i = 0; argv != nullptr && argv[i] != nullptr; ++i) {
		if (!first)
			line += ' ';
		if (declares && i != 0 && trace_assignment(line, argv[i], i, *t, n))
			continue;
		if (quoted)
			put_trace_word(line, _state.argument(argv[i]), _state.current_emulation().shell);
		else
			line += argv[i];
		first = false;
	}
	// zsh ends a line of assignments alone with a space after the last.
	if (const emulation e = _state.current_emulation().shell;
	    argv == nullptr && !first && (e == emulation::zsh || e == emulation::lesh))
		line += ' ';
	line += '\n';
	write_trace(line.view());
}

// `exec [--] [command [argument...]]`.
//
// This cannot be a builtins.cpp builtin. A builtin is handed argv and returns a
// status, and exec's whole contract is that on success it NEVER returns - the
// shell is gone. It also needs its redirections applied WITHOUT saving them,
// which is the one place that distinction is observable: `exec >log` is how a
// script redirects itself for the rest of its life. So it lives here beside
// `eval`, `.` and `wait`, which are in the executor for the same kind of reason.
//
// `demoted` is true when the command was written `command exec ...`, which POSIX
// says makes a special builtin behave like a regular one - so its errors stop
// being fatal to the shell. exec-p.tst's 'redirection error on exec' case checks
// exactly that, by requiring the shell to survive and report 1..125.
//
// Returns only when there was no command to become, or the exec failed.
[[gnu::noinline]] int tree_walking_executor::run_exec(const tree& t, node_index n,
                                    tl::arena_array<char*>& argv,
                                    const tl::arena_array<std::string_view>& assignments,
                                    bool demoted) {
	const bool fatal = !demoted && !_state.interactive();
	if (argv[1] == nullptr && !has_redirections(t, n))
		_ran_nothing = {&t, n};

	// `exec cmd` inside a layered `$( )` (#331 phase 4): the body forks
	// before the redirections, and the child replaces itself. `exec` with
	// redirections alone stays in the layer, which keeps them to its boundary.
	if (lazy_layer() && argv[1] != nullptr &&
	    !(std::string_view{argv[1]} == "--" && argv[2] == nullptr) &&
	    fork_out_of_layer(shell_state::unscoped::exec_command)) [[unlikely]]
		return 0;

	// Flush BEFORE redirecting. A builtin writes through stdio, so bytes queued
	// earlier still sit in the FILE* buffer and would otherwise land in the file
	// `exec` has just opened - the same trap the builtin path documents.
	flush_command_streams();
	// nullptr for `restore`: exec's redirections OUTLIVE the command, whether or
	// not a command follows. That is the whole difference from every other
	// builtin, all of which save and put their fds back.
	//
	// INSIDE A LAYER (#331) they outlive the command and no more than the
	// layer: what they displaced is kept until its boundary, as ksh93 keeps
	// its IOSUBSHELL saves, and the parent's descriptors come back there.
	bool redirected = false;
	const size_t process_subs_mark = _process_subs.size();
	if (in_layer()) [[unlikely]] {
		tl::arena_array<saved_fd> displaced{_pool, 0};
		redirected = apply_redirections(t, n, &displaced);
		for (const saved_fd& entry : displaced)
			_layer_fds.push_back(entry);
	} else {
		redirected = apply_redirections(t, n, nullptr);
	}
	if (!redirected) {
		// POSIX: a redirection error on a SPECIAL builtin is fatal to a
		// non-interactive shell. Verified against dash, which exits 2 for both
		// `exec <missing` and `exec >&3` on a closed fd, and survives with status 2
		// under `command exec`. The EXIT trap still runs, which is why this sets
		// the flag rather than calling _exit.
		if (fatal && special_builtins_fatal())
			_exit_requested = true;
		return redirection_error_status();
	}
	// `exec 2> >(cat)` (#466): the shell holds the pipe from here on, so its
	// reader ends after the shell and nothing waits for it, as in zsh.
	for (size_t i = process_subs_mark; i < _process_subs.size(); ++i)
		_process_subs[i].waited = false;
	// The writers of `exec >a >b` belong to the shell from here on: its fds hold
	// their pipes for as long as it runs, so nothing waits for them.
	_orphan_count = 0;

	// POSIX XBD 12.2 guideline 10: `--` ends the options, and exec has none, so it
	// is simply skipped. dash does NOT do this - `dash -c 'exec -- echo hi'` says
	// `exec: --: not found` - and fails both `-- separator` cases in exec-p.tst.
	// Divergence recorded rather than copied: dash is behind the standard here.
	size_t first = 1;
	// zsh's and bash's `exec -c -l -a NAME`: clear the environment, `-` before
	// argv[0], argv[0] NAME. POSIX's exec has no options, so the sh preset runs
	// a command called `-a`.
	exec_options opts;
	if (_state.current_emulation().shell != emulation::sh) [[unlikely]] {
		if (!read_exec_options(argv, first, opts)) {
			if (_state.current_emulation().shell == emulation::bash)
				return 2;
			if (fatal)
				_exit_requested = true;
			return 1;
		}
	} else if (argv[1] != nullptr && std::string_view{argv[1]} == "--") {
		first = 2;
	}

	if (argv[first] == nullptr) {
		// No command: the redirections were the whole point. The assignments persist
		// because exec is a special builtin, and they persist UNEXPORTED - dash
		// leaves `FOO=bar exec` visible to the shell but absent from `env`.
		//
		// Unless `command exec` demoted it, and then they are restored like any
		// regular builtin's: `x=1 command exec; echo $x` prints nothing in dash
		// where `x=1 exec; echo $x` prints 1.
		//
		// zsh without posixbuiltins keeps them only when exec redirected
		// nothing: `x=1 exec >log` leaves x as it was (A04redirect:625).
		const bool keep = !demoted && (special_builtins_fatal() ||
		                               _state.current_emulation().shell == emulation::sh ||
		                               !has_redirections(t, n));
		const size_t restore_vars = _prefix_saves.size();
		const bool refused = !apply_prefix(assignments, keep);
		restore_prefix(restore_vars);
		return refused ? assignment_error() : 0;
	}

	// A command REPLACES THE PROCESS, and a layer is not one (#331). A lazy
	// layer forked above; run_in_layer's only records it.
	if (_state.note_unscoped(shell_state::unscoped::exec_command))
		return 0;

	// Drop `exec` and any `--` by shifting the rest down; the arena owns the
	// strings and the trailing nullptr moves with them.
	for (size_t i = 0; i + first < argv.size(); ++i)
		argv[i] = argv[i + first];
	argv.truncate(argv.size() - first);

	// An assignment prefixing exec belongs to the new image's ENVIRONMENT, not
	// just to shell state: `FOO=bar exec env` prints FOO=bar in dash. There is no
	// "afterwards" to restore it for, so this is exported outright.
	{
		expander ex{_pool, _state, &_runner, true, &_state, &_state, false,
		            zsh_opt::option_flags{_state.opts().flags}};
		for (const auto& a : assignments) {
			const size_t eq = a.find('=');
			if (eq == std::string_view::npos)
				continue;
			const std::string_view name = a.substr(0, eq);
			if (!_state.set_exported(
					name, ex.expand_value(a.substr(eq + 1), value_context::assignment))) {
				shell_state::report_readonly({}, name);
				return assignment_error();
			}
		}
	}

	// zsh's exec runs a function or a builtin too, without posixbuiltins, and
	// the shell is then gone as after an external: no EXIT trap, no zshexit.
	if (opts.name == nullptr && _state.like_zsh() && !_state.opts().on(zsh_opt::opt::posixbuiltins) &&
	    (_state.lookup_function(argv[0]) != nullptr ||
	     classify_builtin(_state, argv[0]) != builtin_kind::none)) {
		if (_state.signals().disposition_of(kExitTrap) == disposition::handler)
			_state.signals().reset(kExitTrap);
		tl::vector<std::string_view> words;
		for (size_t i = 1; argv[i] != nullptr; ++i)
			words.push_back(argv[i]);
		const int status = call_hook_function(argv[0], words);
		if (_state.interactive()) {
			_exit_requested = true;
			return status;
		}
		flush_command_streams();
		_exit(_exit_requested ? _state.last_status() : status);
	}

	std::string_view path_value;
	if (!_state.lookup("PATH", path_value))
		path_value = "/usr/bin:/bin";
	// Nothing after this point runs on success: execve replaces the image. Flush
	// first or anything still buffered dies with it.
	std::fflush(nullptr);
	// In a last stage the terminal is the other stages', and nobody gives it to this
	// process once it is the command (#523).
	const bool in_stage = _stage_job != nullptr && !_stage_job->in_child;
	if (in_stage) [[unlikely]] {
		_stage_terminal_taken = true;
		reclaim_terminal();
	}
	// Same reason as in become_command, and here it matters even more: there is no
	// fork, so this process IS the one being replaced. `exec "$TESTEE"` from an
	// interactive shell must hand over a killable SIGTERM (#52).
	_state.signals().drop_interactive_defaults();
	struct sigaction pipe_was{};
	const bool pipe_dropped = default_pipe_for_command(_state.signals(), pipe_was);
	char* empty_environment[] = {nullptr};
	// The process of the shell itself, `( )` in it or not, is a level less; a
	// fork is not. bash counts its `exec` the same.
	const bool leaves = (_state.like_zsh() || _state.current_emulation().shell == emulation::bash) &&
	                    ::getpid() == _state.process_id_value();
	if (leaves)
		_state.step_shell_level(-1);
	// The command is there for good, so it gets the line editing back if it can (#500).
	if (const int tty = _state.tty_fd(); leaves && _state.line_editing_withheld() && tty >= 0 &&
	                                     !_state.keeps_line_editing_off(tty))
		(void)::tcsetattr(tty, TCSADRAIN, _state.shell_modes());
	char* const argv0 = renamed_argv0(argv[0], opts);
	_state.cooperation().on_exec();
	const int failure = search_and_exec(argv.data(),
	                                   opts.clear_environment ? empty_environment
	                                                          : _state.environment_block(),
	                                   path_value, _state.own_path(), nullptr, nullptr, argv0);
	// The exec did not happen, and an interactive shell reports and carries on - so
	// the dispositions dropped for an image that never arrived have to come back.
	_state.signals().restore_interactive_defaults();
	if (in_stage) [[unlikely]]
		give_stage_terminal_back();
	if (leaves)
		_state.step_shell_level(1);
	if (pipe_dropped)
		(void)::sigaction(SIGPIPE, &pipe_was, nullptr);

	// zsh's handler, whose status is then exec's. In a child, so a prompt keeps
	// its shell, as it does below.
	if (failure == ENOENT && _state.like_zsh() && std::strchr(argv[0], '/') == nullptr)
		if (const shell_state::function_definition* const handler = _state.not_found_handler();
		    handler != nullptr) {
			const int status = run_in_foreground_child(
				t, n, [&] { return call_not_found_handler(*handler, argv); });
			if (fatal)
				_exit_requested = true;
			return status;
		}

	// dash's shape, minus the line number lesh does not track:
	// `dash: 1: exec: ./_no_such_command_: not found`. exec-p.tst only requires
	// stderr to be non-empty (test_O -d), so this is not compared anywhere - but a
	// message that names the builtin is what makes the failure findable, and
	// `not found` rather than strerror's `No such file or directory` is what every
	// other shell prints for a command search that came up empty.
	if (failure == ENOENT && _state.opts().on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, std::strchr(argv[0], '/') == nullptr ? "command not found: %s"
		                                                    : "no such file or directory: %s", argv[0]);
	else
		report("exec: %s: %s", argv[0],
	       failure == ENOENT ? "not found" : std::strerror(failure));
	// POSIX: 127 when the command was not found, 126 when it was found but could
	// not be executed. Confirmed against dash: `exec ./_no_such_command_` is 127,
	// `exec ./mode-000-file` and `exec /tmp` are both 126 with `Permission denied`.
	const int status = failure == ENOENT ? 127 : 126;
	// The failure exits a NON-INTERACTIVE shell. An interactive one reports and
	// survives, which is exec-p.tst's 'executing non-existing command (relative,
	// interactive)' case - dash fails that one by exiting anyway.
	if (fatal && ((_state.opts().shopts & shopt::kExecFail) == 0 || _state.in_subshell()))
		_exit_requested = true;
	return status;
}

// `exec`'s options in zsh and bash, from argv[1] on: `-c`, `-l`, `-a NAME` or
// `-aNAME`, clustered or not, up to the first word that is not one or `--`.
// `first` is left at the command. False, having said why, for an option exec
// does not have or an `-a` with no name.
[[gnu::noinline]] bool tree_walking_executor::read_exec_options(const tl::arena_array<char*>& argv, size_t& first,
                                              exec_options& opts) {
	size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view arg{argv[i]};
		if (arg == "--") {
			++i;
			break;
		}
		// zsh's `-` before a command: a login shell's name for it.
		if (arg == "-" && _state.like_zsh()) {
			opts.login = opts.name == nullptr;
			++i;
			break;
		}
		if (arg.size() < 2 || arg[0] != '-')
			break;
		for (size_t k = 1; k < arg.size(); ++k) {
			const char c = arg[k];
			if (c == 'c') {
				opts.clear_environment = true;
			} else if (c == 'l') {
				opts.login = true;
			} else if (c == 'a') {
				if (k + 1 < arg.size()) {
					opts.name = argv[i] + k + 1;
				} else if (argv[i + 1] != nullptr) {
					opts.name = argv[++i];
				} else {
					report("exec: argument expected: -a");
					return false;
				}
				break;
			} else {
				report("exec: bad option: -%c", c);
				return false;
			}
		}
	}
	first = i;
	return true;
}

// The argv[0] `exec`'s options ask for, or null for the command's own.
[[gnu::noinline]] char* tree_walking_executor::renamed_argv0(char* name, const exec_options& opts) {
	if (opts.name == nullptr && !opts.login)
		return nullptr;
	_argv0_text.clear();
	if (opts.login)
		_argv0_text += '-';
	_argv0_text.append(opts.name != nullptr ? std::string_view{opts.name} : std::string_view{name});
	return _argv0_text.data();
}

tree_walking_executor::command_prefix
tree_walking_executor::read_command_options(char* const* argv) const noexcept {
	command_prefix opts;
	size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view arg{argv[i]};
		// POSIX XBD 12.2 guideline 10: `--` ends the options, so `command -- -v`
		// runs a command called `-v` rather than describing one.
		if (arg == "--" || (opts.describe != '\0' && ends_options(_state, argv[i]))) {
			++i;
			break;
		}
		if (arg.size() < 2 || arg[0] != '-')
			break;
		for (const char c : arg.substr(1)) {
			if (c == 'p') {
				opts.standard_path = true;
			} else if (c == 'v' || c == 'V') {
				// -V wins over -v whatever order they arrive in, which is what dash
				// answers for BOTH `command -v -V cat` and `command -V -v cat`. "Last
				// one wins" would disagree with dash on the first of those.
				if (opts.describe != 'V')
					opts.describe = c;
			} else if (opts.bad_option == '\0') {
				opts.bad_option = c;
			}
		}
	}
	opts.operand = i;
	return opts;
}

tree_walking_executor::command_prefix
tree_walking_executor::take_command_prefix(tl::arena_array<char*>& argv) {
	command_prefix opts;
	_argv0_override = nullptr;
	// zsh's precommand modifiers before a `command` (#A01): `-` runs the
	// command with `-` before its argv[0], `builtin` runs a builtin, never a
	// function. bash has `builtin` too; the sh preset has neither.
	if ((argv[0][0] == '-' || argv[0][0] == 'b') &&
	    _state.current_emulation().shell != emulation::sh) [[unlikely]] {
		take_zsh_modifiers(argv, opts);
	}
	// A loop, not one test: `command command echo hi` is two prefixes, and each
	// one demotes what follows it.
	// strcmp, not a string_view: it stops at the first byte that differs, where
	// the view measured every command name to the end first. And only past a
	// first `c` (#402): almost every command is not `command`, and the first
	// byte answers that without a library call.
	while (argv.size() > 1 && argv[0][0] == 'c' && std::strcmp(argv[0], "command") == 0) {
		// A FUNCTION named `command` shadows the builtin: POSIX's search order puts
		// functions ahead of regular builtins, and `command` is regular. Stripping
		// the prefix regardless made `command() { echo F; }; command XXX` try to run
		// XXX, which is builtins-p.tst's 'function overrides non-special command
		// command'.
		//
		// Only the FIRST prefix is subject to it. Once one has been stripped,
		// function lookup is bypassed for everything after it - `command` included.
		if (!opts.present && _state.has_function("command"))
			return opts;
		const command_prefix here = read_command_options(argv.data());
		opts.standard_path = opts.standard_path || here.standard_path;
		if (here.bad_option != '\0') {
			opts.bad_option = here.bad_option;
			return opts;
		}
		// The describing form reports on its operand rather than running it, so argv
		// is left intact and `present` stays false: nothing was stripped, and a
		// function named `command` still shadows the builtin the way it would for
		// any other regular builtin.
		if (here.describe != '\0') {
			opts.describe = here.describe;
			opts.operand = here.operand;
			return opts;
		}
		// Drop `command` and its options by shifting the rest down; the arena owns
		// the strings and the trailing nullptr moves with them. When there was
		// nothing after the options this leaves argv holding only that nullptr,
		// which is the caller's signal that there is no command to run.
		for (size_t i = 0; i + here.operand < argv.size(); ++i)
			argv[i] = argv[i + here.operand];
		argv.truncate(argv.size() - here.operand);
		opts.present = true;
		opts.external = _state.like_zsh() && !_state.opts().on(zsh_opt::opt::posixbuiltins);
		// zsh's `command` names a program, and `command command x` the one of that name.
		if (argv.empty() || argv[0] == nullptr || opts.external)
			return opts;
		// bash's `command builtin NAME`.
		if (argv.size() > 2 && argv[0][0] == 'b' &&
		    _state.current_emulation().shell == emulation::bash) [[unlikely]]
			take_zsh_modifiers(argv, opts);
	}
	return opts;
}

// `-` and `builtin` off the front of argv, as take_command_prefix strips
// `command`.
[[gnu::noinline]] void tree_walking_executor::take_zsh_modifiers(tl::arena_array<char*>& argv,
                                               command_prefix& opts) {
	for (;;) {
		const std::string_view word{argv[0]};
		if (word != "-" && word != "builtin")
			return;
		// Alone it is a command that does nothing in zsh.
		if (argv.size() <= 2) {
			if (argv.size() == 2 && reads_modifiers() && !_state.has_function(word))
				argv.truncate(0);
			return;
		}
		if (word == "-" && _state.current_emulation().shell == emulation::bash)
			return;
		// A function named `builtin` or `-` comes first in zsh (its run-help tests).
		if (!opts.present && _state.like_zsh() && _state.has_function(word)) [[unlikely]]
			return;
		if (word == "builtin" && _state.current_emulation().shell == emulation::bash &&
		    std::strcmp(argv[1], "--") == 0) {
			for (size_t i = 1; i + 1 < argv.size(); ++i)
				argv[i] = argv[i + 1];
			argv.truncate(argv.size() - 1);
			continue;
		}
		// zsh's `builtin - NAME`: the `-` lets go of the `builtin`.
		const bool lets_go = word == "builtin" && std::strcmp(argv[1], "-") == 0 && _state.like_zsh();
		// `builtin NAME` naming no builtin is left for the `builtin` builtin to
		// refuse, through this command's redirections.
		if (word == "builtin" && !lets_go && classify_builtin(_state, argv[1]) == builtin_kind::none)
			return;
		for (size_t i = 0; i + 1 < argv.size(); ++i)
			argv[i] = argv[i + 1];
		argv.truncate(argv.size() - 1);
		if (lets_go) {
			opts.present = false;  // of a `builtin` before it as well
			continue;
		}
		if (word == "-") {
			_argv0_text.assign("-");
			_argv0_text.append(argv[0]);
			_argv0_override = _argv0_text.data();
			continue;
		}
		// `builtin NAME`: a function of that name is bypassed.
		opts.present = true;
	}
}

bool tree_walking_executor::command_path(std::string_view name, tl::string& out) const {
	if (name.find('/') != std::string_view::npos) {
		const tl::nul_terminated path{name};
		struct stat st {};
		if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || access(path.c_str(), X_OK) != 0)
			return false;
		out.assign(name);
		return true;
	}
	// The command table first, as zsh's: `hash foo=/bin/cat` makes `=foo` that.
	std::string_view path_value;
	if (!_state.lookup("PATH", path_value))
		path_value = "/usr/bin:/bin";
	if (const char* hashed = _state.commands().find(name, path_value)) {
		out.assign(std::string_view{hashed});
		return true;
	}
	return search_path_for(name, false, out);
}

bool tree_walking_executor::search_path_for(std::string_view name, bool standard,
                                           tl::string& out) const {
	std::string_view path_value = standard_path();
	if (!standard && !_state.lookup("PATH", path_value))
		path_value = "/usr/bin:/bin";
	size_t at = 0;
	while (at <= path_value.size()) {
		const size_t colon = path_value.find(':', at);
		const std::string_view dir = path_value.substr(
			at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		// An EMPTY entry means the current directory, the same rule the command
		// search itself follows.
		tl::string candidate{dir.empty() ? std::string_view{"."} : dir};
		candidate += '/';
		candidate.append(name);
		if (access(candidate.c_str(), X_OK) == 0) {
			out = absolute_pathname(_state, candidate);
			return true;
		}
		if (colon == std::string_view::npos)
			break;
		at = colon + 1;
	}
	return false;
}

// `command -v name` and `command -V name`: how the shell would resolve a name,
// without running it.
//
// In the executor rather than in builtins.cpp because the answer needs the
// RESERVED WORDS, which live in the parser and are reached through
// syntax::is_reserved_word, and because `command` is already the executor's for
// its running form. The functions it consults are shell state's now (#106), which
// is the one ingredient this no longer has to be here for.
//
// THE ORDER is the one dash reports: a reserved word beats everything, then an
// alias, then a function, then a builtin, then PATH. Verified - `alias if=xyz;
// command -v if` prints `if`, and `alias cat=xyz; command -v cat` prints the
// alias rather than /bin/cat.
//
// Implementing only `-v` and letting `-V` and `-p` be taken for command names was
// the state this file's 14/49 came from, and one of those 14 passed only because
// `lesh: -V: No such file or directory` happens to be a non-zero status
// ('describing non-existent command (-V)' checks nothing else).
[[gnu::noinline]] int tree_walking_executor::describe_command(const command_prefix& opts,
                                           char* const* argv) {
	// No operand at all: nothing to report, and nothing wrong either. dash answers
	// 0 for a bare `command -v`.
	// zsh's `command -v` is a form of its `whence`: every operand, its words,
	// and 1 for a name it can't find.
	if (_state.like_zsh()) {
		whence_options o;
		o.mode = opts.describe == 'V' ? 'v' : 'd';
		if (opts.standard_path)
			o.path = standard_path();
		return whence_names(_state, o, argv + opts.operand).status;
	}
	if (argv[opts.operand] == nullptr)
		return 0;
	// Only the FIRST operand is described - POSIX gives the option one
	// command_name, and dash ignores the rest of `command -v cat ls`.
	const std::string_view name{argv[opts.operand]};
	const int width = static_cast<int>(name.size());
	const bool verbose = opts.describe == 'V';
	if (_state.current_emulation().shell == emulation::bash) {
		// bash describes every operand, `-V` as `type` does.
		if (verbose)
			return utility::describe_names(_state, "command", argv + opts.operand);
		if (argv[opts.operand + 1] != nullptr) {
			int status = 1;
			for (char* const* at = argv + opts.operand; *at != nullptr; ++at) {
				char* const one[] = {*at, nullptr};
				command_prefix alone = opts;
				alone.operand = 0;
				if (describe_command(alone, one) == 0)
					status = 0;
			}
			return status;
		}
	}

	if (syntax::is_reserved_word(name)) {
		std::printf(verbose ? "%.*s is a shell keyword\n" : "%.*s\n", width, name.data());
		return 0;
	}
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (std::string_view value; (!bash || _state.opts().on(zsh_opt::opt::aliases)) &&
	                            _state.find_alias(name, value)) {
		if (verbose) {
			std::printf("%.*s is an alias for %.*s\n", width, name.data(),
			            static_cast<int>(value.size()), value.data());
		} else {
			// POSIX writes an alias as a command line that represents its definition,
			// which is what command-p.tst's 'describing alias (-v)' relies on: it
			// unaliases the name and `eval`s this line to get the alias back. The
			// `alias` keyword is what makes it that command line - without it the
			// text is `abc='xyz'`, which on re-input assigns a VARIABLE. The listing
			// form omits the keyword because the `alias` builtin is the context
			// there; dash prints both exactly this way.
			if (!bash)
				std::fputs("alias ", stdout);
			print_alias(_state, name, value);
		}
		return 0;
	}
	if (_state.has_function(name)) {
		std::printf(verbose ? "%.*s is a shell function\n" : "%.*s\n", width, name.data());
		return 0;
	}
	tl::string found;
	if (const builtin_kind kind = classify_builtin(_state, name); kind != builtin_kind::none) {
		// A regular built-in UTILITY is written as the pathname the search finds for
		// it and everything else as its own name; see builtin_report in builtins.h.
		// The name is the fallback when the search comes up empty, because the name
		// is still the truth about what would run.
		// POSIX's answer; zsh and bash name every builtin by its name.
		const bool as_path = builtin_report_of(name) == builtin_report::pathname &&
		                     _state.current_emulation().shell == emulation::sh &&
		                     search_path_for(name, opts.standard_path, found);
		if (!verbose) {
			if (as_path)
				std::printf("%s\n", found.c_str());
			else
				std::printf("%.*s\n", width, name.data());
			return 0;
		}
		if (kind == builtin_kind::special)
			std::printf("%.*s is a special shell builtin\n", width, name.data());
		else if (as_path)
			// The pathname is repeated inside the -V line because command-p.tst's
			// 'output of describing non-special built-in (-V)' greps the -V output for
			// the whole of the -v output.
			std::printf("%.*s is a shell builtin (%s)\n", width, name.data(), found.c_str());
		else
			std::printf("%.*s is a shell builtin\n", width, name.data());
		return 0;
	}

	if (name.find('/') != std::string_view::npos) {
		// A name containing a slash is used as given rather than searched for - but
		// POSIX still requires it WRITTEN as an absolute pathname, which is the one
		// place dash prints the operand back unchanged and fails command-p.tst's
		// 'output of describing external command (-v, with slash)'.
		const tl::string as_given{name};
		if (access(as_given.c_str(), X_OK) == 0)
			found = absolute_pathname(_state, name);
	} else if (!name.empty()) {
		(void)search_path_for(name, opts.standard_path, found);
	}
	if (found.empty()) {
		// The -v form is SILENT about a name it cannot find: command-p.tst's
		// 'describing non-existent command (-v)' requires stdout AND stderr empty.
		//
		// The -V form reports on STANDARD OUTPUT, with no `lesh:` in front of it,
		// which is where dash puts it and why: "not found" is one of the ANSWERS to
		// the question -V asks, not a diagnostic about failing to answer. dash
		// prefixes its real diagnostics with `dash: <line>:` and prints this one
		// bare. POSIX leaves the format unspecified either way.
		if (_state.current_emulation().shell == emulation::bash)
			return 1;
		if (verbose)
			std::printf("%.*s: not found\n", width, name.data());
		// 127, dash's answer, not 1: the question was what would run, and nothing
		// would - which is the status a command search that came up empty reports.
		return 127;
	}
	if (verbose)
		std::printf("%.*s is %s\n", width, name.data(), found.c_str());
	else
		std::printf("%s\n", found.c_str());
	return 0;
}

// `eval`'s operands, joined with blanks. A function of its own for a debug
// build's stack: see run_found_command.
inline int tree_walking_executor::run_eval_operands(char* const* argv) {
	size_t operand = first_operand(argv);
	const char* const first = argv[operand];
	// zsh drops a lone `-` before the operands.
	if (operand == 1 && first != nullptr && first[0] == '-' && first[1] == '\0' &&
	    _state.like_zsh()) [[unlikely]]
		++operand;
	tl::string joined;
	for (size_t i = operand; argv[i] != nullptr; ++i) {
		if (i > operand)
			joined += ' ';
		joined.append(_state.argument(argv[i]));
	}
	if (first != nullptr && first[0] == '-' && first[1] != '\0' && first[1] != '-' &&
	    _state.current_emulation().shell == emulation::bash) [[unlikely]] {
		report("eval: -%c: invalid option", first[1]);
		return 2;
	}
	return run_eval_builtin(joined);
}

// The builtins the EXECUTOR implements instead of builtins.cpp, which is what
// `builtin_home::executor` marks in the registry.
//
// One function rather than five blocks inside run_simple_command, because a
// PIPELINE STAGE needs the same ones: `echo hi | eval cat` went to
// try_run_builtin, which has no entry for `eval`, and the false return was
// discarded - the stage printed nothing and reported success, which is the same
// defect as the unimplemented `test` in #35. `echo hi | command cat` printed
// nothing for the same reason until `command` arrived here. Returns false when
// the name is none of them.
[[gnu::noinline]] bool tree_walking_executor::run_executor_builtin(
		const tree& t, node_index n, tl::arena_array<char*>& argv,
		const tl::arena_array<std::string_view>& assignments, const command_prefix& cmd,
		const builtin_lookup& builtin, int& status) {
	// Which one, from the command's one registry lookup (#326) rather than six
	// compares of the name on every command that is none of them. The caller
	// has already asked whether it is one at all.
	const executor_builtin which = builtin.in_executor;
	// Inside a layered `$( )` (#331 phase 4): `eval`, `.`, `functions`,
	// `autoload` and `emulate` run in the layer and their commands are asked one by one;
	// `exec` decides for itself; the rest - `wait` for the parent's jobs,
	// `command -v` and `fc` writing fd 1 directly - fork here.
	// `command -v` misses nothing where no capture is open (#439): its fd 1
	// is the forked child's. zsh's form writes into the capture.
	if (lazy_layer() && which != executor_builtin::exec && which != executor_builtin::eval &&
	    which != executor_builtin::dot && which != executor_builtin::functions &&
	    which != executor_builtin::autoload &&
	    which != executor_builtin::emulate && which != executor_builtin::mapfile &&
	    which != executor_builtin::jobs &&
	    !(which == executor_builtin::command &&
	      (_state.captured_output() == nullptr || _state.like_zsh())) &&
	    fork_out_of_layer(shell_state::unscoped::output))
		[[unlikely]] {
		status = 0;
		return true;
	}

	// `exec` replaces this process, so no table of functions could hold it. Until it
	// landed it was classified with no handler anywhere, so try_run_builtin found
	// nothing and returned success: `exec echo hi; echo notreached` printed only
	// `notreached`. A stub that silently succeeds is worse than an absent builtin -
	// the same mistake `command` made earlier on #31, which cost 19 of 49
	// assertions in command-p.tst.
	//
	// It comes before the redirection scaffolding below because it is the one
	// builtin whose redirections must NOT be put back: `exec >log` redirects the
	// shell for the rest of its life.
	if (which == executor_builtin::exec) {
		// zsh's `builtin exec` is `exec`: what fails ends the shell (#511).
		status = run_exec(t, n, argv, assignments, cmd.present && !reads_modifiers());
		return true;
	}

	// `command` in its DESCRIBING form, `eval`, `.`, `wait`, `fc` and `emulate`.
	// Only the running form of `command` is stripped from argv before this point,
	// so a `command` arriving here is asking about a name rather than to run one.

	// POSIX 2.9.1 order: the redirections, then the assignments, then the command -
	// so `x=1 eval 'echo $x'` can read x, and `command -v foo >out` writes to the
	// file. Shared by all four rather than written out per builtin, which is how
	// `wait` came to perform no redirections at all.
	//
	// THE PREFIX REACHED NONE OF THEM. try_run_executor_builtin was handed the
	// assignments and passed them on to `exec` alone, so `x=1 eval 'echo $x'`
	// printed a blank line and `x=1 . /dev/null` left x unset - dash prints 1 for
	// both. `eval` and `.` are SPECIAL builtins, so their prefix PERSISTS rather
	// than being restored, which is the difference from the regular-builtin path
	// and from a function call; `command eval ...` demotes them and the prefix is
	// restored after all.
	const bool special = builtin.kind == builtin_kind::special;
	tl::arena_array<saved_fd> saved{_pool, 4};
	flush_command_streams();
	// zsh traces what `eval` and `.` run on the stderr the builtin was given
	// BEFORE its own redirections: `. ./f 2>log` leaves log without f's trace,
	// where a function's or a `{ }`'s trace follows the redirection (#395).
	const int caller_xtrace_fd = _xtrace_fd;
	int own_xtrace_fd = -1;
	if (_state.opts().trace && has_redirections(t, n)) [[unlikely]] {
		own_xtrace_fd = fcntl(_xtrace_fd, F_DUPFD_CLOEXEC, 10);
		if (own_xtrace_fd >= 0)
			_xtrace_fd = own_xtrace_fd;
	}
	const bool ok = apply_redirections(t, n, &saved);
	const size_t restore_vars = _prefix_saves.size();
	bool refused = false;
	const bool persists = prefix_persists(special, cmd);
	const bool bound = !assignments.empty() && !persists &&
	                   (which == executor_builtin::eval || which == executor_builtin::dot) &&
	                   _state.current_emulation().shell == emulation::bash;
	if (bound) [[unlikely]] {
		_state.begin_prefix();
		refused = !ok || !bind_prefix(assignments);
	} else if (ok) {
		refused = !apply_prefix(assignments, persists);
	}
	if (!ok) {
		// POSIX 2.8.1 makes a redirection error on a SPECIAL builtin fatal to a
		// non-interactive shell. dash agrees: `dash -c 'eval : </missing; echo
		// reached'` exits 2 without printing `reached`, while a regular builtin in
		// the same position reports 2 and carries on. `command eval ...` demotes it,
		// which is what cmd.present records.
		status = redirection_error_status();
		if (special && !cmd.present && !_state.interactive() && special_builtins_fatal())
			_exit_requested = true;
	} else if (refused) {
		// Reported by apply_prefix; the status and the shell's fate are decided
		// after the restores below, so a refusal cannot skip them.
	} else if (which == executor_builtin::eval) {
		// `eval` and `.` re-enter the FRONT END from inside execution, which is why
		// they live here at all - giving every builtin a back-reference to the
		// executor to serve two of them would be the wrong trade. This is the cycle
		// the ports in #11 were designed to survive: parsing inside execution, with
		// the parse seeing the same aliases and the execution seeing the same state.
		//
		// POSIX: the arguments are joined with spaces and read as shell input.
		status = run_eval_operands(argv.data());
	} else if (which == executor_builtin::dot) {
		const size_t operand = first_operand(argv.data());
		if (zsh_refuses_count(_state, argv[0], argv.data() + operand, 1, SIZE_MAX)) {
			status = 1;
		} else if (argv[operand] == nullptr) {
			report(".: filename argument required");
			status = kDotNotFound;
			if (!cmd.present && !_state.interactive() && special_builtins_fatal())
				_exit_requested = true;
		} else if (!run_dot_script(argv[operand], status, argv.data() + operand + 1,
		                           argv[0][0] == 's')) {
			// `.` is a SPECIAL builtin, so failing to FIND or READ the script is fatal
			// to a non-interactive shell - the rule #34 established for a redirection
			// failure and #35 extended to `readonly`. `. _no_such_file_; echo not
			// reached` printed `not reached`. Only the search failure, never a non-zero
			// status the script itself reported: `. ./exits3` answering 3 must leave
			// the caller running. `command .` demotes it, which cmd.present records,
			// and `source` is a regular builtin.
			if (special && !cmd.present && !_state.interactive())
				_exit_requested = true;
		}
	} else if (which == executor_builtin::command) {
		// Reported HERE and not where the prefix was read, so it goes through the
		// command's own redirections: `command -z cat 2>/dev/null` is silent in dash,
		// and reporting it before apply_redirections above let the message out.
		if (cmd.bad_option != '\0' && _state.like_zsh()) {
			// zsh reads the word as the command.
			report_zsh({}, "command not found: -%c", cmd.bad_option);
			status = 127;
		} else if (cmd.bad_option != '\0') {
			report("command: illegal option -- %c", cmd.bad_option);
			// 2, as for any other builtin's usage error, and what dash answers.
			status = 2;
		} else {
			status = describe_command(cmd, argv.data());
		}
	} else if (which == executor_builtin::emulate) {
		status = run_emulate(
			_state, argv.data(),
			[](void* self, std::string_view source) {
				return static_cast<tree_walking_executor*>(self)->run_eval_builtin(source);
			},
			this);
	} else if (which == executor_builtin::mapfile) {
		status = run_mapfile(
			_state, argv.data(),
			[](void* self, std::string_view source) {
				return static_cast<tree_walking_executor*>(self)->run_source(source);
			},
			this);
	} else if (which == executor_builtin::zregexparse) {
		status = run_zregexparse(
			_state, argv.data(),
			[](void* self, std::string_view source, int& result) {
				auto& ex = *static_cast<tree_walking_executor*>(self);
				result = ex.run_source(source);
				ex._state.set_last_status(result);
				return ex._flow == control_flow::normal && !ex._exit_requested;
			},
			this);
	} else if (which == executor_builtin::zpty) {
		status = run_zpty(
			_state, argv.data(),
			[](void* self) { return static_cast<tree_walking_executor*>(self)->fork_child(); },
			[](void* self, std::string_view source) {
				static_cast<tree_walking_executor*>(self)->run_pty_command(source);
			},
			this);
	} else if (which == executor_builtin::disown) {
		status = run_disown(argv.data());
	} else if (which == executor_builtin::jobs) {
		status = run_jobs(argv.data());
	} else if (which == executor_builtin::fg || which == executor_builtin::bg) {
		status = run_fg_bg(argv.data(), which == executor_builtin::bg);
	} else if (which == executor_builtin::autoload) {
		status = run_autoload(argv.data());
	} else if (which == executor_builtin::functions) {
		status = run_functions(
			_state, argv.data(),
			[](void* self, std::string_view source) {
				return static_cast<tree_walking_executor*>(self)->run_source(source);
			},
			this);
	} else if (which == executor_builtin::fc) {
		// `fc -s` and `fc -e` run what they found as `eval` runs its operands.
		status = run_fc(
			_state, argv.data(),
			[](void* self, std::string_view source) {
				return static_cast<tree_walking_executor*>(self)->run_source(source);
			},
			this);
	} else {
		status = run_wait(argv.data());
		if (std::exchange(_trap_ended_wait, false)) [[unlikely]]
			status = _state.last_status();
		end_wait();
	}
	flush_command_streams();
	restore_fds(saved);
	if (own_xtrace_fd >= 0) [[unlikely]] {
		::close(own_xtrace_fd);
		_xtrace_fd = caller_xtrace_fd;
	}
	restore_prefix(restore_vars);
	if (bound) [[unlikely]]
		_state.end_prefix();
	if (refused && ok)
		status = assignment_error();
	return true;
}

// `wait` needs the executor's record of background jobs, so it lives here
// alongside eval and . rather than in builtins.cpp.
int tree_walking_executor::run_wait(char* const* argv) {
	if (_state.current_emulation().shell == emulation::bash && argv[1] != nullptr &&
	    argv[1][0] == '-' && argv[1][1] != '\0' && argv[1][1] != '-') [[unlikely]]
		return run_wait_with_options(argv);
	// `--` ends the options here too, and `wait` is the seventh utility of that
	// shape: POSIX gives it operands and no options, so `wait -- 1` waits for pid 1
	// and `wait --` waits for everything (#63). Reading argv[1] directly sent the
	// separator itself to std::atoi.
	const size_t first = first_operand(argv);
	const bool heard = _state.traps_sigchld();
	if (heard) [[unlikely]] {
		const uint32_t before = _trap_news;
		if (!_state.like_zsh())
			poll_jobs(own_jobs());
		if (_trap_news != before)
			await_sigchld();  // for sh, which counts signals
		_wait_began = _trap_news;
	}
	if (argv[first] == nullptr) {
		// POSIX: with no operands, `wait` waits for ALL known children and its
		// status is ZERO - not the last child's. Reporting the last one made
		// `false & wait` fail, and under `set -e` that would exit the shell.
		//
		// FOR THE END, not for a stop (#161): XCU `wait` waits for termination.
		job_table* const table = own_jobs();
		// Under job control one that has stopped is not waited for, and bash
		// says so.
		const bool controlled = _state.forms_process_groups();
		const bool bash = _state.current_emulation().shell == emulation::bash;
		if (table != nullptr && controlled)
			poll_jobs(table);
		for (size_t i = 0; table != nullptr && i < table->size();) {
			job& one = *table->all()[i];
			if (controlled && one.phase() == job_phase::stopped) {
				if (bash)
					report("wait: warning: job %u[%d] stopped", one.number,
					       static_cast<int>(one.processes[0].pid));
				++i;
				continue;
			}
			int signo = 0;
			const uint32_t number = one.number;
			(void)wait_for_job(*table, one, signo, /*by_pid=*/false);
			if (hung_up()) [[unlikely]]
				return 128 + SIGHUP;  // the jobs are told on the way out
			if (signo != 0)
				return 128 + signo;  // the rest stay waitable
			if (table->numbered(number) != nullptr)
				++i;  // it has stopped
			if (heard && !chld_trap_after_reap()) [[unlikely]]
				return 128 + SIGCHLD;
		}
		if (table != nullptr && bash)
			table->forget_ended();
		return 0;
	}
	// With operands the status is the LAST operand's, and a child killed by a
	// signal reports 128 + the signal number.
	int status = 0;
	for (size_t i = first; argv[i] != nullptr; ++i) {
		int signo = 0;
		status = wait_for_operand(argv[i], signo);
		if (hung_up()) [[unlikely]]
			return 128 + SIGHUP;
		if (signo != 0)
			return status;
		if (heard && !chld_trap_after_reap()) [[unlikely]]
			return 128 + SIGCHLD;
		if (status == 127 && argv[i][0] == '%' && _state.like_zsh())
			return status;
	}
	return status;
}

// One operand of `wait`: a job by `%n` or by the pid of one of its processes,
// or a process that ended before this asked.
int tree_walking_executor::wait_for_operand(const char* operand, int& signo) {
	job_table* const table = own_jobs();
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (operand[0] == '%') {
		job* const one = job_named(table, "wait", operand);
		if (one == nullptr)
			return _state.like_zsh() || bash ? 127 : 2;
		if (_state.like_zsh()) {
			let_go_on(*one);
		} else if (one->phase() == job_phase::stopped && _state.forms_process_groups()) {
			// bash and dash answer at once.
			if (bash)
				report("warning: wait_for_job: job %u is stopped", one->number);
			return one->status();
		}
		return wait_for_job(*table, *one, signo, /*by_pid=*/false);
	}
	// Refused before the call, as `kill` refuses it, at dash's status 2: 0 or a
	// clamped number would name processes the script never did (#45).
	const numeric_result parsed = parse_integer(operand, numeric_site::wait_pid_operand);
	if (parsed.status != numeric_parse::ok) {
		if (_state.like_zsh()) {
			report_zsh("wait", "job not found: %s", operand);
			return 127;
		}
		if (bash) {
			report("wait: `%s': not a pid or valid job spec", operand);
			return 1;
		}
		return report_bad_number(_state, "wait", operand, parsed.status);
	}
	const pid_t target = static_cast<pid_t>(parsed.value);
	if (table != nullptr) {
		if (job* const one = table->with_process(target); one != nullptr) {
			if (_state.like_zsh())
				let_go_on(*one);
			return wait_for_job(*table, *one, signo, /*by_pid=*/true);
		}
		if (int status = 0; table->recall(target, /*keep=*/!_state.like_zsh(), status))
			return status;
	}
	// zsh's disowned job (`&|`, `&!`) is no job of this shell's to wait
	// for, though it is still a child: it is reaped with the next job.
	if (!_disowned.empty() && std::ranges::find(_disowned, target) != _disowned.end()) [[unlikely]] {
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh("wait", "pid %d is not a child of this shell", static_cast<int>(target));
		else
			report("wait: pid %d is not a child of this shell", static_cast<int>(target));
		return 127;
	}
	// A child that is no job: bash's `$!` after a process substitution.
	int wait_status = 0;
	// 0 is zsh's `$!` before any job, and waitpid's word for any child.
	const pid_t reaped = target == 0 ? -1 : reap_for_wait(target, &wait_status, signo);
	if (signo != 0)
		return 128 + signo;  // still a child, still waitable
	if (reaped > 0) {
		if (!_state.like_zsh())
			jobs_to_add_to().remember(target, status_from_wait(wait_status));
		return status_from_wait(wait_status);
	}
	if (hung_up()) [[unlikely]]
		return 128 + SIGHUP;
	// POSIX DEFINES the answer for a pid that is not a child: status 127.
	// No diagnostic, because this is a specified result rather than a
	// failure - dash is silent here too. zsh and bash say it.
	if (_state.like_zsh()) {
		if (!_state.opts().on(zsh_opt::opt::posixbuiltins))
			report_zsh("wait", "pid %d is not a child of this shell", static_cast<int>(target));
	} else if (bash)
		report("wait: pid %d is not a child of this shell", static_cast<int>(target));
	return 127;
}

int exit_descriptor(std::span<const pid_t> pids) noexcept {
#if defined(__APPLE__)
	const int kq = ::kqueue();
	if (kq < 0)
		return -1;
	for (const pid_t pid : pids) {
		struct kevent64_s change{};
		EV_SET64(&change, static_cast<uint64_t>(pid), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, 0, 0, 0);
		if (::kevent64(kq, &change, 1, nullptr, 0, 0, nullptr) != 0) {
			::close(kq);
			return -1;
		}
	}
	return kq;
#elif defined(__linux__) && defined(SYS_pidfd_open)
	return pids.size() == 1 ? static_cast<int>(::syscall(SYS_pidfd_open, pids[0], 0)) : -1;
#else
	(void)pids;
	return -1;
#endif
}

// POSIX XCU 2.11: a signal with a trap that arrives while `wait` blocks makes
// it return at once, with a status above 128, and the trap runs after it. So
// does Ctrl-C at a prompt, with no trap. That signal, or 0 once the child has
// exited - or was never one - and the reap does not block. A CHLD trap has rules of
// its own: see chld_trap_in_wait.
//
// NOT IN waitpid (#472). A signal that lands just before it is lost to it, and
// an interactive host parks the wait and hears of a child only. What is waited
// for is a descriptor, which a signal takes away (interruptible_wait) and a host
// can poll. Where there is none to be had, waitpid it is, the handlers without
// SA_RESTART.
[[gnu::noinline]] int tree_walking_executor::await_exit(pid_t pid) {
	signal_state& sigs = _state.signals();
	const bool heard = hears_children();
	struct held_signal {  // see chld_trap_in_wait
		tree_walking_executor& shell;
		~held_signal() {
			if (std::exchange(shell._held_sigchld, false)) [[unlikely]]
				shell._state.signals().note_pending(SIGCHLD);
			if (hung_up()) [[unlikely]]
				shell.note_status_at_end();
		}
	} const held{*this};
	if (pid <= 0 || (!sigs.any_signal_handler() && !sigs.interrupts_command(SIGINT)))
		return 0;
	const auto arrival = [&sigs, this]() {
		if (g_stage_news != 0) [[unlikely]]
			look_while_waiting();
		if (sigs.any_pending())
			for (int s = 1; s < kMaxSignal; ++s)
				if (s != SIGCHLD && sigs.pending(s) &&
				    (sigs.disposition_of(s) == disposition::handler || sigs.interrupts_command(s))) {
					sigs.note_in_builtin();
					return s;
				}
		return 0;
	};
	if (const int signo = arrival(); signo != 0 || !still_running(pid))
		return signo;
	if (heard) [[unlikely]]
		if (const wait_news news = chld_trap_in_wait(pid, false); news != wait_news::goes_on)
			return news == wait_news::ends ? SIGCHLD : 0;
	// Under job control a stop ends the wait too, which a SIGCHLD announces.
	const int until = WEXITED | (_state.forms_process_groups() ? WSTOPPED : 0);
	const int fd = exit_descriptor({&pid, 1});
	int signo = 0;
	if (fd < 0) [[unlikely]] {
		sigs.set_restart(false);
		siginfo_t info{};
		while ((signo = arrival()) == 0 && !hung_up() &&
		       ::waitid(P_PID, static_cast<id_t>(pid), &info, until | WNOWAIT) == -1 &&
		       errno == EINTR) {
			if (heard) [[unlikely]]
				if (const wait_news news = chld_trap_in_wait(pid, true); news != wait_news::goes_on) {
					signo = news == wait_news::ends ? SIGCHLD : 0;
					break;
				}
		}
		sigs.set_restart(true);
		return signo;
	}
	while (still_running(pid, until)) {
		{
			const interruptible_wait wait{fd};
			if ((signo = arrival()) != 0 || hung_up())
				break;
			// One that came since the last look is not slept over.
			if (!heard || !sigs.pending(SIGCHLD)) [[likely]] {
				before_blocking();
				const int watched[] = {fd};
				_state.cooperation().await_deadline(-1, watched);
			}
		}
		if (heard) [[unlikely]]
			if (const wait_news news = chld_trap_in_wait(pid, true); news != wait_news::goes_on) {
				signo = news == wait_news::ends ? SIGCHLD : 0;
				break;
			}
	}
	::close(fd);
	return signo;
}

// zsh and bash run a CHLD trap for another child at once, and `wait` goes on.
// dash's `wait` ends with 128+SIGCHLD when another child has ended or stopped, and
// bash's under `set -o posix` for the child it waits for as well; the trap runs
// after it. `over`: `pid` has ended.
auto tree_walking_executor::chld_trap_in_wait(pid_t pid, bool blocked) -> wait_news {
	const auto ended = [pid] { return still_running(pid) ? wait_news::goes_on : wait_news::over; };
	const emulation shell = _state.current_emulation().shell;
	const bool posix = shell == emulation::bash && bash_posix();
	if (shell == emulation::sh || posix) {
		if (posix && !blocked)
			return ended();
		// Held until the wait is over: the next one is to cut it.
		if (_state.signals().pending(SIGCHLD)) {
			_state.signals().discard_pending(SIGCHLD);
			_held_sigchld = true;
		}
		const uint32_t before = _trap_news;
		poll_jobs(own_jobs());
		_held_sigchld |= _trap_news != before;  // the reap may take a signal away
		if (posix && !still_running(pid))
			return wait_news::ends;
		const wait_news now = ended();
		return now == wait_news::goes_on && _trap_news != _wait_began ? wait_news::ends : now;
	}
	// The trap of `pid` itself comes after the reap.
	if (!_state.signals().pending(SIGCHLD) || !still_running(pid))
		return ended();
	return run_chld_trap_in_wait() ? ended() : wait_news::ends;
}

bool tree_walking_executor::chld_trap_after_reap() {
	const emulation shell = _state.current_emulation().shell;
	if (_trap_news == 0 || shell == emulation::sh || !hears_children() ||
	    (shell == emulation::bash && bash_posix()))
		return true;
	return run_chld_trap_in_wait();
}

// False when the trap ends the wait: `exit`, a TRAPCHLD that returns non-zero, and
// `return` in bash. In zsh `return`, and in both `break` and `continue`, come after
// the wait.
bool tree_walking_executor::run_chld_trap_in_wait() {
	if (run_traps_and_wait_on() == shell_state::trap_in_wait::goes_on)
		return true;
	if (_state.like_zsh() && !_exit_requested && _flow != control_flow::normal &&
	    _flow != control_flow::interrupted) {
		_held_flow = std::exchange(_flow, control_flow::normal);
		_held_level = _flow_level;
		return true;
	}
	_trap_ended_wait = true;
	return false;
}

// zsh looks for ended children where a CHLD trap waits for a program: the jobs that
// ended by then run it no more, and those that end after that do. (It looks behind a
// compound command in the trap as well, which is not followed here.)
bool tree_walking_executor::drop_news_in_trap() noexcept {
	if (!std::exchange(_trap_waited, false))
		return false;
	poll_jobs(own_jobs());
	_trap_news = 0;
	return true;
}

void tree_walking_executor::note_child_for_trap(int status, int flags) noexcept {
	if (_trap_running[static_cast<size_t>(SIGCHLD)] && (flags & WNOHANG) == 0) {
		_trap_waited = true;
		_state.signals().note_pending(SIGCHLD);
	}
	if (_state.current_emulation().shell != emulation::bash || _state.layer_depth() != 0 ||
	    (!WIFEXITED(status) && !WIFSIGNALED(status)))
		return;
	++_trap_news;
	_state.signals().note_pending(SIGCHLD);
}

void tree_walking_executor::note_job_for_trap(const job& one, job_phase was) noexcept {
	if (_state.layer_depth() != 0)
		return;
	if (_state.current_emulation().shell == emulation::sh) {
		++_trap_news;
	} else if (_state.like_zsh() && one.phase() != was && one.phase() != job_phase::running) {
		++_trap_news;
		_state.signals().note_pending(SIGCHLD);
	}
}

void tree_walking_executor::sigchld_trap_set() {
	poll_jobs(own_jobs());
	_trap_news = 0;
	_state.signals().discard_pending(SIGCHLD);
}

// `wait`'s reap: 0 with `signo` set when a signal ended it, and the child is not
// reaped then.
[[gnu::noinline]] pid_t tree_walking_executor::reap_for_wait(pid_t pid, int* status, int& signo) {
	signo = await_exit(pid);
	return signo != 0 ? 0 : reap_now(pid, 0, status);
}

// bash's `wait -n`: the first of these jobs to end, one that has ended already
// before any other. `ended` is its last pid, 0 when there was none to wait for
// or a signal came first.
int tree_walking_executor::wait_for_any(std::span<const uint32_t> of, pid_t& ended) {
	ended = 0;
	job_table* const table = own_jobs();
	if (of.empty() || table == nullptr)
		return 127;
	signal_state& sigs = _state.signals();
	for (;;) {
		if (hung_up()) [[unlikely]] {
			note_status_at_end();
			return 128 + hung_up_by();
		}
		// A pipeline is over when every stage is; the first one still running
		// stands for it.
		tl::vector<pid_t> running;
		for (const uint32_t number : of) {
			job* const one = table->numbered(number);
			if (one == nullptr)
				continue;
			poll_job(*one);
			const auto busy = std::ranges::find_if(one->processes, [](const job_process& p) {
				return p.now != job_phase::ended;
			});
			if (busy == one->processes.end()) {
				ended = one->processes.back().pid;
				int signo = 0;
				return wait_for_job(*table, *one, signo, /*by_pid=*/true);
			}
			running.push_back(busy->pid);
		}
		if (running.empty())
			return 127;
		if (sigs.any_pending())
			for (int s = 1; s < kMaxSignal; ++s)
				if (s != SIGCHLD && sigs.pending(s) &&
				    (sigs.disposition_of(s) == disposition::handler || sigs.interrupts_command(s)))
					return 128 + s;
		if (sigs.pending(SIGCHLD) && hears_children() && !bash_posix()) [[unlikely]] {
			if (!run_chld_trap_in_wait())
				return 128 + SIGCHLD;
			continue;
		}
		// None to be had when one ended meanwhile, which the next look sees, and
		// for several children on Linux, which are looked at every 10 ms.
		const int fd = exit_descriptor({running.data(), running.size()});
		before_blocking();
		if (fd < 0) {
			_state.cooperation().await_deadline(10, {});
			continue;
		}
		{
			const interruptible_wait wait{fd};
			const int watched[] = {fd};
			_state.cooperation().await_deadline(-1, watched);
		}
		::close(fd);
	}
}

// bash's `wait [-fn] [-p var] [id...]`. `-f` waits for the end rather than a
// stop, which is all `wait` here does.
int tree_walking_executor::run_wait_with_options(char* const* argv) {
	bool any = false;
	const char* name = nullptr;
	size_t i = 1;
	for (; argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] != '\0'; ++i) {
		if (std::strcmp(argv[i], "--") == 0) {
			++i;
			break;
		}
		for (const char* c = argv[i] + 1; *c != '\0'; ++c) {
			if (*c == 'n') {
				any = true;
			} else if (*c == 'p') {
				name = c[1] != '\0' ? c + 1 : argv[++i];
				if (name == nullptr) {
					report("wait: -p: option requires an argument");
					return 2;
				}
				break;
			} else if (*c != 'f') {
				report("wait: -%c: invalid option", *c);
				return 2;
			}
		}
	}
	if (name != nullptr) {
		if (!shell_name::is(name)) {
			report("wait: `%s': not a valid identifier", name);
			return 1;
		}
		if (!_state.unset(name)) {
			shell_state::report_readonly("wait", name);
			return 1;
		}
	}
	const char* const plain[] = {"wait", nullptr};
	pid_t ended = 0;
	int status = 0;
	if (!any) {
		if (argv[i] == nullptr)
			return run_wait(const_cast<char* const*>(plain));
		// The last operand is the one whose status and pid are asked for.
		size_t last = i;
		while (argv[last + 1] != nullptr)
			++last;
		// Its pid is asked before the wait, which forgets the job.
		job_table* const table = own_jobs();
		job* named = nullptr;
		if (argv[last][0] == '%') {
			if (table != nullptr)
				(void)table->find(argv[last], job_style::bash, named);
			if (named != nullptr)
				ended = named->processes.back().pid;
		} else if (const numeric_result parsed =
		               parse_integer(argv[last], numeric_site::wait_pid_operand);
		           parsed.status == numeric_parse::ok) {
			ended = static_cast<pid_t>(parsed.value);
		}
		status = run_wait(argv + i - 1);
		if (status == 127)
			ended = 0;
	} else {
		tl::vector<uint32_t> of;
		job_table* const table = own_jobs();
		if (argv[i] == nullptr && table != nullptr)
			for (const tl::unique<job>& one : table->all())
				of.push_back(one->number);
		for (; argv[i] != nullptr; ++i) {
			if (argv[i][0] == '%') {
				if (const job* const one = job_named(table, "wait", argv[i]); one != nullptr)
					of.push_back(one->number);
				continue;
			}
			const numeric_result parsed = parse_integer(argv[i], numeric_site::wait_pid_operand);
			const auto pid = static_cast<pid_t>(parsed.value);
			const job* const one = table != nullptr && parsed.status == numeric_parse::ok
			                           ? table->with_process(pid)
			                           : nullptr;
			if (one != nullptr) {
				of.push_back(one->number);
			} else if (table != nullptr && parsed.status == numeric_parse::ok &&
			           table->recall(pid, /*keep=*/true, status)) {
				// One already waited for ended before any other.
				if (name != nullptr)
					(void)_state.set(name, tl::decimal{pid});
				return status;
			} else {
				report("wait: `%s': not a pid or valid job spec", argv[i]);
			}
		}
		status = wait_for_any({of.data(), of.size()}, ended);
	}
	if (name != nullptr && ended != 0)
		(void)_state.set(name, tl::decimal{ended});
	return status;
}

// `x=1 2>/dev/null` in zsh: the assignments are made, and complain, under the
// redirections. POSIX's shells only try those, in a child.
int tree_walking_executor::assign_redirected(const tree& t, node_index n, tl::arena_blocks& blocks,
                                             uint64_t substitutions_before) {
	const process_sub_scope process_subs{*this};
	tl::arena_array<saved_fd> saved{_pool, 4};
	flush_command_streams();
	tl::arena_array<std::string_view> traced{_pool, 4};
	int status = redirection_error_status();
	const bool redirected = apply_redirections(t, n, &saved);
	if (redirected)
		status = apply_assignments_in_order(t, n, blocks, traced);
	flush_command_streams();
	restore_fds(saved);
	if (!redirected || status != 0)
		return status;
	if (_state.opts().trace)
		trace_command(traced, nullptr);
	return _substitutions != substitutions_before ? _state.last_status() : 0;
}

// A command that names a function: its redirections and its prefix around the
// call. False when the function is gone by the time it is called.
inline bool tree_walking_executor::run_function_command(
	const tree& t, node_index n, tl::arena_array<char*>& argv,
	const tl::arena_array<std::string_view>& assignments,
	const shell_state::function_definition* function, int& status) {
	tl::arena_array<saved_fd> saved{_pool, 4};
	// Flushed only around a call that moves an fd (#324): the body's own
	// commands flush what they write, so without a redirection the bytes are
	// already where they belong.
	const bool redirected = has_redirections(t, n);
	if (redirected)
		flush_command_streams();
	const bool ok = apply_redirections(t, n, &saved);
	// POSIX: an assignment prefixing a FUNCTION call affects the current
	// environment for the duration of the call, and whether it persists
	// afterwards is unspecified. dash and bash both restore, and so does the
	// conformance suite's expectation: `foo=2; foo=3 f` shows 3 inside f and 2
	// after. Applying them AFTER the call - which is what this did - both hid
	// them from the function and made them permanent.
	const size_t restore_vars = _prefix_saves.size();
	// A refused prefix assignment must not skip the restores below - an early
	// return here would leave the redirections applied to the shell's own fds.
	// The pre-check above makes this unreachable; leaving the path correct is
	// cheaper than relying on that.
	bool refused = false;
	const bool bound = ok && !assignments.empty() &&
	                   _state.current_emulation().shell == emulation::bash;
	if (bound) {
		_state.begin_prefix();
		refused = !bind_prefix(assignments);
		if (!refused)
			_call_notes |= call_prefix;
	} else if (ok && !assignments.empty()) {
		refused = !apply_prefix(assignments, /*persist=*/false, /*exports=*/true);
	}
	// The lookup above is still good when nothing ran between it and here: a
	// redirection or a prefix can run a `$( )` that redefines the function
	// and rehashes the table, so with either the call looks it up again.
	const bool nothing_ran = !redirected && assignments.empty();
	bool ran = false;
	if (ok && !refused)
		ran = try_run_function(t, argv, status, nothing_ran ? function : nullptr);
	restore_prefix(restore_vars);
	if (bound) {
		_call_notes &= static_cast<uint8_t>(~call_prefix);
		_state.end_prefix();
	}
	if (redirected)
		flush_command_streams();
	restore_fds(saved);
	if (!ok) {
		status = redirection_error_status();
		return true;
	}
	if (refused) {
		status = assignment_error();
		return true;
	}
	return ran;
}

int tree_walking_executor::run_simple_command(const tree& t, node_index n) {
	// A command with NO WORDS AT ALL is not a command: it is what is left when an
	// alias substituted to nothing but blanks, and POSIX leaves `$?` alone for it.
	// `set +e; false; b` with `alias b=' '` reports 1 in dash, where returning 0
	// here reported success for a line that never ran anything. Distinct from a word
	// that EXPANDS to nothing - `$unset` alone is a command that ran and succeeded.
	if (t[n].children_count == 0)
		return _state.last_status();

	// POSIX 2.9.1: a command with no command name completes with the status of the
	// LAST command substitution it performed, and only zero when it performed none.
	// So `x=$(exit 3); echo $?` prints 3. Counting substitutions is how "performed
	// none" is told apart from "performed one that happened to succeed" - reading
	// $? alone cannot distinguish them.
	const uint64_t substitutions_before = _substitutions;

	// Declared BEFORE `argv` so it is destroyed after it: the words argv points at
	// are this owner's, and every expansion below - the prefix, the assignments -
	// puts its overflow blocks here too, because all of them are read until this
	// command is over and none of them after (#226).
	tl::arena_blocks blocks{_pool};
	tl::arena_array<char*> argv{_pool, 8};
	const operand_scope operands_of_this_command{_state, argv};
	tl::arena_array<std::string_view> assignments{_pool, 4};
	_expansion_error = false;
	_no_match = false;
	bool has_command = build_argv(t, n, argv, blocks, &assignments);
	// An expansion that failed fatally - `set -u` on an unset parameter, or
	// `${x?}` - must not go on to run anything. build_argv has already arranged
	// for a non-interactive shell to stop; all that is left is the status, which
	// dash reports as 2, and zsh's nomatch as 1.
	if (_expansion_error)
		return _no_match ? 1 : kExpansionError;

	const bool redirected_only = !has_command && has_redirections(t, n);
	// zsh's `>file` and `<file` with no command run $NULLCMD and $READNULLCMD.
	if (redirected_only && _noglob_alone) [[unlikely]]
		return no_command_to_redirect();
	if (redirected_only && wants_null_command(t, n)) [[unlikely]] {
		if (!push_null_command(t, n, argv, blocks))
			return abort_to_eval();
		has_command = true;
	}

	if (!has_command) {
		// The redirections come first, and only their success lets the assignments
		// through: dash leaves x UNSET after `x=1 </missing` and sets it after
		// `x=1 </dev/null`. Forking is skipped when there is nothing to redirect,
		// because a bare `x=1` is the most common command in any script.
		//
		// The values expand with the redirections in place in dash, so a here-doc
		// is `x=$(cat)`'s input, and in zsh when an assignment comes first. bash
		// assigns first, and keeps that when a redirection fails (#471).
		const bool bash = redirected_only && _state.current_emulation().shell == emulation::bash;
		if (redirected_only && !bash &&
		    (_state.like_zsh() ? t[t.child_of(t[n], 0)].kind != node_kind::redirect
		                       : has_assignment_child(t, n)))
			return assign_redirected(t, n, blocks, substitutions_before);
		if (redirected_only && !bash) {
			const int status = run_redirections_only(t, n);
			if (status != 0)
				return status;
		}
		// Assignments with no command persist in the shell: `x=1` is how a variable
		// gets set. Previously these were parsed and silently dropped.
		//
		// The values are expanded HERE, not in build_argv, so a substitution inside
		// one is counted by the check below.
		//
		// Expanded and applied one at a time, in order, because `a=1 b=$a` must see
		// a's new value - dash does the same - and the expanded text is kept so
		// `set -x` can print the values the assignments took without expanding a
		// second time, which would run a command substitution in one of them twice.
		tl::arena_array<std::string_view> traced{_pool, 4};
		if (const int refused = apply_assignments_in_order(t, n, blocks, traced); refused != 0)
			return refused;
		if (bash) [[unlikely]] {
			const int status = run_redirections_only(t, n);
			if (status != 0)
				return status;
		}
		if (_state.opts().trace)
			trace_command(traced, nullptr);
		if (_keeps_last_argument) [[unlikely]]
			note_last_argument(argv);
		if (!redirected_only)
			_ran_nothing = {&t, n};
		return _substitutions != substitutions_before ? _state.last_status() : 0;
	}

	// `command name args...` runs a command bypassing FUNCTION lookup. Stripping
	// the prefix here and carrying a flag is simpler than threading a mode through
	// the search, and it is the executor that owns the search order anyway.
	//
	// Implementing only `-v` and letting every other use silently succeed made
	// `command echo hi` do nothing - a stub that succeeds is worse than an absent
	// builtin, which is the mistake #24 explicitly warned about and I made anyway.
	// `-V` and `-p` were then taken for command NAMES, which is the same failure
	// one step further out: `command -p ls` reported `-p: No such file or
	// directory`.
	// An option `command` does not have leaves argv ALONE, `command` still at the
	// front, so the diagnostic is written by try_run_executor_builtin with this
	// command's redirections applied. dash is silent for `command -z cat
	// 2>/dev/null`.
	// An Array cannot be a command's temporary (#283, D6): refused before
	// anything runs, as a readonly prefix is below.
	if (const int refused = refuse_extended_prefix(t, n); refused != 0)
		return refused;
	const command_prefix cmd = take_command_prefix(argv);
	if (_keeps_last_argument) [[unlikely]]
		note_last_argument(argv);
	// A readonly name in an assignment PREFIX is a variable assignment error, and
	// POSIX makes it fatal BEFORE the command runs: `readonly a=1; a=2 echo prefix`
	// prints nothing at all in dash. Asked here, ahead of every dispatch path,
	// because each applies the prefix somewhere else - a builtin's is applied in
	// this process, an external command's in the CHILD, where a refusal could no
	// longer exit the shell, and a regular builtin's not at all yet.
	for (size_t i = 0; i < assignments.size(); ++i) {
		const std::string_view a = assignments[i];
		const size_t eq = a.find('=');
		if (eq == std::string_view::npos || !_state.is_readonly(a.substr(0, eq)))
			continue;
		// REPORTED THROUGH THIS COMMAND'S OWN REDIRECTIONS, which is the rule
		// `command`'s bad-option path states thirty lines up: reported where the
		// command runs, not where the prefix was read. `readonly r=1;
		// r=2 : 2>/dev/null` leaked `r: is read only` to the terminal, where dash is
		// silent because the message goes through the `2>/dev/null` (#73). One rule,
		// two places, and only one of them had it.
		//
		// The redirections are PERFORMED and not merely consulted - dash creates and
		// truncates the file before it reports - and then put straight back, because
		// this command is not going to run. The speculative-open hazard the function
		// lookup below documents does not apply: there is no second, real open
		// afterwards for a FIFO's reader to have gone away before.
		tl::arena_array<saved_fd> saved{_pool, 4};
		const bool redirected = apply_redirections(t, n, &saved);
		// A redirection that FAILED has already said so, and dash reports that and
		// never mentions the variable. Reporting both would invent a second
		// diagnostic the reference shell does not write - and fd 2 is in an unknown
		// state at that point anyway.
		if (redirected)
			shell_state::report_readonly({}, a.substr(0, eq));
		// Before restore_fds, or the message sits in the FILE* buffer and is flushed
		// after the fds are back - onto the terminal, which is the leak this fixes.
		flush_command_streams();
		restore_fds(saved);
		// bash runs the command without the refused one (#469).
		if (redirected && _state.current_emulation().shell == emulation::bash) {
			(void)shell_state::take_readonly_report();
			if (bash_posix() && !_state.interactive()) [[unlikely]]
				return posix_error(1);
			for (size_t k = i + 1; k < assignments.size(); ++k)
				assignments[k - 1] = assignments[k];
			assignments.truncate(assignments.size() - 1);
			--i;
			continue;
		}
		// zsh applies an EXTERNAL command's prefix in the child it forked, so
		// the refusal fails that command, status 1, and nothing is abandoned:
		// `r=2 /bin/echo; echo after` prints `after` in `zsh -f`. zsh's
		// `command` always names an external command, so `r=2 command true`
		// is one too. A builtin's or a function's prefix is refused in the
		// shell, and aborts.
		if (_state.opts().on(zsh_opt::opt::errorabort) && !argv.empty() && argv[0] != nullptr &&
		    (cmd.present || (classify_builtin(_state, argv[0]) == builtin_kind::none &&
		                     !_state.has_function(argv[0]))) &&
		    shell_state::take_readonly_report())
			return 1;
		// Either way the shell's fate is the same and so is the status: an
		// assignment error and a redirection error are both 2, and both are fatal
		// to a non-interactive shell.
		return assignment_error();
	}

	// `command`, `command -p` and `command --` with nothing after them are commands
	// that do nothing and succeed; dash reports 0 for all three. AFTER the readonly
	// check above, not before it: `readonly a=a; a=b command` is still an assignment
	// error that kills a non-interactive shell, which is three of error-p.tst's
	// assertions and the regression that returning early here caused.
	if (argv.empty() || argv[0] == nullptr) {
		if (reads_modifiers() && has_redirections(t, n))
			return no_command_to_redirect();
		_ran_nothing = {&t, n};
		return 0;
	}

	// The registry's answer for this name, ONCE (#326): the search below asks
	// whether it is special, whether it is a builtin at all, which executor
	// builtin it is, whether it writes and which handler runs it.
	builtin_lookup builtin = find_builtin(_state, argv[0]);
	if (cmd.external) [[unlikely]]
		builtin = {};
	else if (builtin.extension) [[unlikely]]
		settle_extension(builtin, argv.data(), {assignments.data(), assignments.size()}, cmd);

	if (builtin.kind == builtin_kind::none && std::string_view{argv[0]} == "rm") [[unlikely]]
		if (const int refused = refuse_rm_star(t, n, blocks); refused != 0)
			return refused;

	// `set -x` traces the command once, HERE - before the search order decides
	// whether this is a function, a builtin or a PATH lookup, so every one of them
	// is traced exactly once and none of the paths below has to remember to.
	//
	// A `NAME=value` prefix is NOT shown. dash prints it, but printing it here
	// would mean expanding the value in this process purely to trace it, and the
	// value is expanded in the CHILD for an external command - so a command
	// substitution in the prefix would run twice under `-x` and once without it.
	// A trace that changes what the command does is worse than a trace that omits
	// a field. Moving that expansion into the parent is its own change.
	if (_state.opts().trace) {
		const tl::arena_array<std::string_view> no_prefix{_pool, 1};
		trace_command(no_prefix, argv.data(), &t, n);
	}

	// A function shadows an external command but NOT a special builtin, per
	// POSIX's command search order: special builtins, then functions, then regular
	// builtins, then PATH.
	//
	// The function must be looked up BEFORE the redirections are applied. Applying
	// them to find out whether one exists, then undoing them, is not free: opening
	// a file creates it and truncates it, and opening a FIFO BLOCKS until the other
	// end appears and then hands that reader an immediate EOF when the speculative
	// fd is closed. The re-open on the real path then waits for a reader that has
	// already gone, so `echo foo >fifo & cat fifo` lost its output and
	// `cat fifo & echo foo >fifo` hung outright - a deadlock built out of a lookup.
	const shell_state::function_definition* function =
		!cmd.present && (builtin.kind != builtin_kind::special ||
		                 (_special_shadowed && !takes_assignments(argv[0])))
			? _state.lookup_function(argv[0])
			: nullptr;
	if (function != nullptr) {
		int status = 0;
		if (run_function_command(t, n, argv, assignments, function, status))
			return status;
	}

	// `command`, `eval`, `.`, `exec` and `wait` live in the executor rather than in
	// builtins.cpp; see try_run_executor_builtin.
	{
		int status = 0;
		if (try_run_executor_builtin(t, n, argv, assignments, cmd, builtin, status))
			return status;
	}
	return run_found_command(t, n, blocks, argv, assignments, cmd, builtin);
}

// A simple command that is no function and none of the executor's own builtins.
// A function of its own so that a debug build, which gives every local of a
// function its own bytes, does not keep these for each function call and `eval`
// that is running (#485).
int tree_walking_executor::run_found_command(const tree& t, node_index n, tl::arena_blocks& blocks,
                                             tl::arena_array<char*>& argv,
                                             tl::arena_array<std::string_view>& assignments,
                                             const command_prefix& cmd,
                                             const builtin_lookup& builtin) {
	// `cat` at the terminal and `tail -f` are jobs, as the externals are (#275):
	// Ctrl-Z stops a child, and nothing would continue the shell. They change
	// nothing in the shell, so a child does what it would have done.
	if (builtin.extension && hands_over_terminal()) [[unlikely]] {
		const waits_for what = extension_waits(_state, argv.data());
		// And in the last stage of a pipeline while the stages before it run, whose
		// group has the terminal and its keys (#523).
		if (what == waits_for::time ||
		    (what == waits_for::standard_input && !redirects_input(t, n) &&
		     (::isatty(STDIN_FILENO) != 0 || live_stage() != nullptr)))
			return run_in_foreground_child(t, n, [&] {
				if (!apply_redirections(t, n, nullptr))
					return redirection_error_status();
				if (!apply_prefix(assignments, /*persist=*/true))
					return assignment_error();
				// A program's lines come as they are written. This stream may
				// have met a file first, and kept its buffering.
				if (::isatty(STDOUT_FILENO) != 0)
					(void)std::setvbuf(stdout, nullptr, _IOLBF, 0);
				builtin_result ran{};
				(void)run_builtin(_state, builtin, argv.data(), ran, cmd.present);
				return ran.status;
			});
		offer_stop_to_reader(t, n, argv[0]);
	}

	// A builtin runs in THIS process - `cd` in a forked child would change the
	// child's directory and exit, achieving nothing. So dispatch happens before
	// the fork, not after.
	if (builtin.kind != builtin_kind::none) {
		// Inside a layered `$( )`, one whose effects or output the layer cannot
		// carry is where the body forks (#331 phase 4).
		if (lazy_layer() && !builtin_fits_layer(builtin, argv.data()) &&
		    fork_out_of_layer(shell_state::unscoped::output)) [[unlikely]]
			return 0;
		// A builtin runs in THIS process, so its redirections must be undone
		// afterwards or they would leak into the shell's own fds. dash does the
		// same save-and-restore; the alternative is forking, which would defeat
		// the point of a builtin.
		tl::arena_array<saved_fd> saved{_pool, 4};
		// Flush BEFORE redirecting and again before restoring. A builtin writes
		// through stdio, so its bytes sit in the FILE* buffer: without the first
		// flush, output queued earlier lands in the redirected file, and without
		// the second, the builtin's own output is flushed after the fds are put
		// back and appears on the terminal instead of in the file. The redirection
		// was correct all along; the buffering was not.
		//
		// NONE OF IT for a builtin the registry calls silent, run with no
		// redirection (#324): no fd moves, and it puts nothing in stdout's buffer
		// for the flush to place or the error check to find. `:`, `[`, `return`
		// and `break` are most of a tight loop's commands, and this was ~18% of it.
		// `local x=1` is silent too (#326): see builtin_output::declares.
		const bool stdio =
			may_write_output(builtin.output, argv.data()) || has_redirections(t, n);
		if (stdio) {
			flush_command_streams();
			// Cleared so the check after the call reports THIS builtin's write
			// failure and not one inherited from something earlier.
			std::clearerr(stdout);
		}
		const opener outer =
			std::exchange(_opens_for, builtin.extension ? opener::command : opener::shell);
		const bool ok = apply_redirections(t, n, &saved);
		_opens_for = outer;
		builtin_result result{};
		// POSIX: assignments preceding a SPECIAL builtin persist afterwards; before a
		// regular one they apply only for its duration. Not cosmetic - it is why
		// `x=1 export y` leaves x set and `x=1 cd /tmp` does not.
		//
		// A `command` prefix DEMOTES the special builtin to a regular one, and the
		// assignment follows the demotion: `a=a; a=b command :; echo $a` prints `a`
		// in dash and printed `b` here, which is command-p.tst's 'assignment on
		// special built-in is temporary'.
		// POSIX 2.9.1 performs the assignments AFTER the redirections and BEFORE the
		// command, so the builtin can READ them. They used to be applied after the
		// call, and only in the persisting case, under a note saying no builtin read a
		// variable set that way. `read` does: every field-splitting case in
		// read-p.tst is `IFS=' -' read a b c`, and with the prefix invisible twelve of
		// them split on the default IFS and joined the whole line into one variable.
		const size_t restore_vars = _prefix_saves.size();
		// A refused prefix assignment must not skip the restores below, so it is a
		// flag rather than an early return. The readonly pre-check above makes it
		// unreachable; leaving the path correct is cheaper than relying on that.
		bool refused = false;
		bool bound = false;
		if (ok && !assignments.empty()) {
			const bool persists = prefix_persists(builtin.kind == builtin_kind::special, cmd);
			bound = !persists && _state.current_emulation().shell == emulation::bash &&
			        binds_prefix(argv[0]);
			if (bound) [[unlikely]] {
				_state.begin_prefix(/*declares=*/true);
				refused = !bind_prefix(assignments);
			} else {
				refused = !apply_prefix(assignments, persists);
			}
		}
		if (ok && !refused) {
			say_private_input(builtin, argv[0], t, n);
			if (!run_builtin(_state, builtin, argv.data(), result, cmd.present)) {
				// A CLASSIFIED name with no implementation. The registry guard in
				// builtins.cpp makes this a compile error, and this branch is what
				// happens if the guard is ever removed: 127 and a diagnostic rather
				// than the silent success that made `test 1 = 2` report 0 (#35). The
				// return value used to be discarded with a `(void)`, which is what let
				// that through.
				report("%s: not implemented", argv[0]);
				result.status = 127;
			}
		} else if (!ok) {
			withdraw_stop();
			result.status = redirection_error_status();
			// POSIX 2.8.1: a redirection error on a SPECIAL builtin exits a
			// non-interactive shell; on a regular one it does not. Verified against
			// dash, which exits 2 for `: </missing` and reports 2 and continues for
			// `echo x </missing`. `command : </missing` is demoted to regular and
			// survives, which is what bypass_functions records.
			if (!cmd.present && !_state.interactive() && builtin.kind == builtin_kind::special &&
			    special_builtins_fatal())
				_exit_requested = true;
		}
		if (stdio) {
			flush_command_streams();
			// zsh keeps the builtin's status for a closed descriptor and fails
			// it for any other write error, a broken pipe above all.
			if (const int error = ok ? drop_unwritable_output(argv[0], t, n) : 0; error != 0)
				result.status = _state.current_emulation().shell == emulation::sh ||
				                        _state.current_emulation().shell == emulation::bash ||
				                        error != EBADF
				                    ? 1
				                    : result.status;
		}
		// zsh: a `break` with no loop around it is its error abort.
		if (result.flow != control_flow::normal &&
		    (result.flow == control_flow::break_loop || result.flow == control_flow::continue_loop) &&
		    _loop_depth == 0 && _hidden_loops == 0 && _state.like_zsh()) [[unlikely]] {
			report_zsh(argv[0], "not in while, until, select, or repeat loop");
			result = {1, control_flow::exit_shell, 1, failure_kind::aborts};
		}
		restore_fds(saved);
		restore_prefix(restore_vars);
		if (bound) [[unlikely]]
			_state.end_prefix(/*keep_locals=*/true);
		if (refused)
			result.status = assignment_error();

		if (result.flow == control_flow::normal) [[likely]]
			return result.status;
		if (result.flow == control_flow::went_to_a_job) {
			if (_stage_job != nullptr && _stage_job->cut_by == SIGTSTP) [[unlikely]]
				return _stage_job->status;
			note_interrupt_after_handoff(_reader.wait_status);
			return foreground_result(t, n, _reader.pid, _reader.wait_status);
		}
		if (result.flow == control_flow::exit_shell) {
			if (result.failure == failure_kind::aborts) {
				result.status = abort_to_eval();
			} else if (result.failure == failure_kind::discards) {
				result.status = discard_to_top(result.status);
			} else {
				_exit_requested = true;
				_exit_called = true;
				_exit_from_math = -1;
			}
		} else if ((result.flow == control_flow::break_loop ||
		            result.flow == control_flow::continue_loop) &&
		           _loop_depth == 0 && _hidden_loops == 0) {
			// A `break` or `continue` with NO ENCLOSING LOOP. POSIX leaves it
			// unspecified, and dash makes it a silent no-op that the commands after it
			// carry on from: `break; echo x` prints x, and so does `{ break; echo x; }`
			// - where lesh printed nothing at all, having unwound a brace group that
			// no loop was waiting behind. zsh diagnoses it and stops the input
			// instead; ADR-0001 makes dash authoritative for the POSIX floor, and
			// nothing in the conformance suite asserts either answer.
			//
			// Deliberately silent, and that is worth stating because this project's
			// repeated lesson is the opposite - `command`, `test`, `set -o pipefail`,
			// `kill -l EXITSTATUS`, `kill` with no operand and `unalias -a` each
			// silently succeeded and each cost a debugging session. The difference is
			// that those did nothing where POSIX required something; this one does
			// nothing where POSIX requires nothing and the reference shell does
			// nothing either, and a diagnostic here would be lesh inventing an error
			// the floor does not have.
			//
			// A shell like zsh took zsh's answer above, and bash says it.
			if (_state.current_emulation().shell == emulation::bash) {
				report("%s: only meaningful in a `for', `while', or `until' loop", argv[0]);
				return 0;
			}
		} else {
			// break, continue and return unwind through the enclosing construct.
			_flow = result.flow;
			_flow_level = result.level;
		}
		return result.status;
	}

	return run_external_command(t, n, blocks, argv, assignments, cmd);
}

// What an extension builtin's name is for this call: the external's to answer
// (#436), or a function of lesh's own (#418), defined here unless the shell has
// one of that name. `command` runs no function, so to it the name is an external.
[[gnu::noinline]] void tree_walking_executor::settle_extension(
	builtin_lookup& found, char** argv, std::span<const std::string_view> assignments,
	const command_prefix& cmd) {
	if (extension_declines(_state, argv, assignments, cmd.standard_path)) {
		found = {};
		return;
	}
	if (!extension_is_own_function(_state, argv[0]))
		return;
	found = {};
	if (!cmd.present && !_state.has_function(argv[0]))
		(void)load_function(argv[0], {}, false, true);
}

[[gnu::noinline]] int tree_walking_executor::run_external_command(
	const tree& t, node_index n, tl::arena_blocks& blocks, tl::arena_array<char*>& argv,
	tl::arena_array<std::string_view>& assignments, const command_prefix& cmd) {
	if (_timed != nullptr) [[unlikely]]
		timed_process(t, n);
	// zsh's autocd: at an interactive shell, a one-word command that names no
	// command but a directory is `cd` to it. One bit test when it is off. Before
	// the layer's spawn (#437): inside a layered `$( )` the `cd` is the layer's,
	// which puts the directory back when the body ends, as the subshell's exit did.
	if (_state.opts().on(zsh_opt::opt::autocd)) [[unlikely]] {
		int status = 0;
		if (!cmd.present && assignments.empty() && argv[1] == nullptr &&
		    !has_redirections(t, n) && run_autocd(argv[0], status))
			return status;
	}

	// zsh's pathdirs: `dir/cmd` not here is looked for below each of $path.
	if (std::strchr(argv[0], '/') != nullptr) [[unlikely]] {
		tl::string found;
		if (path_dirs_find(_state, argv[0], X_OK, found)) {
			char* const kept = blocks.take(found.size() + 1, 1);
			std::memcpy(kept, found.c_str(), found.size() + 1);
			argv[0] = kept;
		}
	}

	// AN EXTERNAL COMMAND INSIDE A LAYERED `$( )` is spawned from the layer
	// with the capture on its fd 1, and the body goes on (#331 phase 5). What
	// the spawn lane cannot carry is where the body forks (phase 4): the child
	// goes on from here and, when this is the body's last command, becomes it.
	if (lazy_layer()) [[unlikely]] {
		if (const int status = spawn_in_layer(argv, assignments, blocks, cmd, t, n);
		    status != kLaneRefused)
			return status;
		if (fork_out_of_layer(shell_state::unscoped::process))
			return 0;
	}
	// The prefix values are expanded HERE, in the shell that read the command, and
	// not in the child that will be replaced by it. POSIX 2.9.1 performs every
	// expansion before the command runs, and the child had no command runner to
	// reach - so a command substitution in a prefix value expanded to nothing and
	// `x=$(echo z) sh -c 'echo $x'` exported x empty (#31).
	tl::arena_array<std::string_view> expanded{_pool, 4};
	if (!expand_prefix(assignments, expanded, blocks))
		return kExpansionError;

	// `foreground`: this is the one call site that has the shell waiting on the
	// child with nothing between them, so it is the one that hands over the
	// terminal (#158 decision 3). A background job forks through run_async and a
	// substitution through run_substitution, and both cleared the saved tty on the
	// way past `enter_subshell`, so neither can reach this even though both end up
	// in this function one process further down.
	//
	// "THIS SHELL" INCLUDES A FOREGROUND `( )` SINCE #160, and that is the point of
	// the exception `enter_subshell` makes for one: the subshell kept the fd, so the
	// command inside it reaches this line with a live terminal and `(nvim .)` takes
	// the screen. Everything below - the handoff, the per-job reclaim, the
	// interrupt note - then runs in the subshell exactly as it runs here, because
	// a subshell waiting on a foreground child IS this situation.
	// THE COMMAND HASH TABLE IS FILLED HERE, in the shell, before the fork
	// (#254): the child inherits the answer and execs it directly, and the next
	// run of the same name searches nothing. Not for `command -p`, whose search
	// is the standard path's, and not when a prefix assigns PATH - that child
	// searches a value the table was not filled under, and misses by itself.
	if (!cmd.standard_path && std::strchr(argv[0], '/') == nullptr &&
	    !assigns_path(expanded)) {
		// A layer's lookups are its own: `(ls)` leaves the parent's table as
		// it was (ksh93u+m's B12).
		_state.note_command_hash_write();
		(void)_state.commands().remember(argv[0], _state.search_path(), true);
	}
	// The last command of a `( )`, a `&`, a forked `$( )` or a compound pipeline
	// stage REPLACES
	// that child instead of forking from it (#306), in both spawn lanes: it is
	// what makes `$!` the command's own pid. Its redirections are applied by
	// become_command, here, as the forked child applied them.
	// Not with a process substitution pending (#400): see may_replace_child.
	if (argv[0][0] == '%' || _jobs != nullptr) [[unlikely]]
		if (const int resumed = resume_by_name(argv.data()); resumed >= 0)
			return resumed;
	if (may_replace_child(t, n)) {
		if ((_state.like_zsh() || _state.current_emulation().shell == emulation::bash) &&
		    ::getpid() == _state.process_id_value())
			_state.step_shell_level(-1);
		std::fflush(nullptr);
		become_command(argv, plan_exec(argv[0], &expanded, cmd.standard_path), &expanded, &t, n,
		               cmd.standard_path);
	}
	keyboard_relay relay;
	pid_t beside = 0;
	if (hands_over_terminal()) {
		relay.begin(_state.signals(), _state.tty_fd());
		beside = join_stage();
	}
	const spawned child = spawn(argv, {.group = beside, .foreground = true}, &expanded, &t, n,
	                            cmd.standard_path);
	if (child.pid > 0) {
		relay.to(beside != 0 ? beside : child.pid);
		pass_missed_interrupt(&child.pid, 1);  // no relay: a script's command
	} else if (beside != 0) [[unlikely]] {
		reclaim_terminal();
	}
	if (child.pid == -1)
		return 1;
	// The spawn lane's command that never ran: not found, not executable, or a
	// redirection that failed. Reported already, with the status the fork
	// lane's child would have exited with - and there is no terminal to take
	// back, since only a command that started was given it.
	if (child.pid == 0)
		return child.status;
	const pid_t pid = child.pid;

	int wait_status = 0;
	// WUNTRACED under job control, and without it this wait never returns (#161):
	// the child has the terminal and SIGTSTP at its default, so Ctrl-Z stops it.
	// A script waits a stop out: nothing in it could continue the command.
	(void)reap(pid, foreground_flags(), &wait_status);
	relay.end();
	// IMMEDIATELY, not at end of line (#158 decision 2). `nvim .; read x` is the
	// case: the loop's reclaim in resume_after_execution runs once the whole line
	// is done, and by then `read` has already met EIO on a terminal it was not the
	// foreground group of.
	//
	// ON THE STOPPED PATH TOO, and that is why it stays here rather than moving
	// beside the status. A stopped child still owns the terminal it was handed, so
	// without this the prompt we are about to return to would be reading from a
	// terminal whose foreground group is a process that is not running - every
	// keystroke lost, which is the same defect as `nvim .; read x` wearing a
	// different hat. Before the diagnostic below, so the diagnostic is not itself
	// a background write.
	reclaim_terminal();
	// And the interrupt the shell was excluded from by the very handoff above. The
	// flag only; the between-commands boundary decides what it means, with `$?`
	// already this command's 130. A stopped status passes through harmlessly -
	// WIFSIGNALED is false for a stop.
	note_interrupt_after_handoff(wait_status);
	return foreground_result(t, n, pid, wait_status);
}

// `rm *` and `rm dir/*` typed at a prompt ask first, as in zsh, unless
// rmstarsilent is on (#512): also in a function and in `eval`, but not in a
// sourced file, a subshell, a hook or what Lua runs. After an `n` nothing is
// removed and the rest of the line does not run. The status to end with, or 0.
[[gnu::cold, gnu::noinline]] int tree_walking_executor::refuse_rm_star(const tree& t, node_index n,
                                                                       tl::arena_blocks& blocks) {
	static constexpr auto silent = static_cast<size_t>(zsh_opt::row("rmstarsilent"));
	if (!_state.interactive() || _state.tty_fd() < 0 || _state.in_subshell() || in_layer() ||
	    _state.dot_depth() != 0 || _callback_depth != 0 || _state.zsh_option_on(silent))
		return 0;
	const node& self = t[n];
	if (_state.opts().no_glob || ((self.aux & syntax::kSimpleNoglob) != 0 && noglob_words(t, self) != 0))
		return 0;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& word = t[t.child_of(self, i)];
		std::string_view text = t.text_of(word);
		if (word.kind != node_kind::word)
			continue;
		// A `*` that is all of a variable's, in `$~x` or under globsubst.
		bool valued = false;
		if (text.size() > 1 && text[0] == '$') {
			const bool tilde = text[1] == '~';
			valued = (tilde || _state.opts().on(zsh_opt::opt::globsubst)) &&
			         _state.lookup(text.substr(tilde ? 2 : 1), text);
		}
		if (text != "*" && !text.ends_with("/*"))
			continue;
		std::string_view directory;
		tl::string value;
		if (text.size() > 1) {
			directory = text.substr(0, text.size() - 2);
			// The words are expanded already: what a second time could change is
			// shown as it was typed.
			if (!valued && expands_without_effects(directory, _state.opts().error_on_unset)) {
				value.assign("_=").append(directory);
				directory = expand_assignment(value.view(), blocks).substr(2);
			}
			if (directory.empty())
				directory = "/";
		}
		switch (ask_rm_star(_state, directory)) {
			case rm_answer::yes: break;
			case rm_answer::no: abandon_line(1); return 1;
			case rm_answer::interrupted: return 128 + SIGINT;
		}
	}
	return 0;
}

// One simple-command pipeline stage, in the process forked for it, with the pipe
// already on its fds.
//
// The words are expanded HERE and not in the shell before the fork, which is the
// whole point: `echo a | echo $(cat)` expanded in the shell ran `cat` on the
// SHELL's fd 0, so it printed nothing under /dev/null and hung outright on a
// terminal (#50). POSIX 2.9.1 then performs the redirections, so `echo $(cat)
// <file` still substitutes from the pipe and only afterwards moves fd 0.
int tree_walking_executor::run_pipeline_stage(const tree& t, node_index stage, bool background) {
	// A stage with NO WORDS AT ALL - what is left when an alias substituted to
	// blanks - is not a command, and POSIX leaves `$?` alone for it. Same rule as
	// run_simple_command; `echo foo | e` with `alias e=' '` is the shape that
	// stalled a probe on #40.
	if (t[stage].children_count == 0)
		return _state.last_status();
	// bash counts the stage once its words are expanded; see count_stage.
	const bool counts_late = !background && _state.current_emulation().shell == emulation::bash;
	if (counts_late)
		_state.fork_is_the_subshell();

	// POSIX 2.9.1: a command with no command name completes with the status of the
	// LAST command substitution it performed, and zero when it performed none.
	const uint64_t substitutions_before = _substitutions;

	// Before `argv`, and for the same reason as in run_simple_command: it owns the
	// words argv points at, and outlives them (#226).
	tl::arena_blocks blocks{_pool};
	tl::arena_array<char*> argv{_pool, 8};
	const operand_scope operands_of_this_command{_state, argv};
	tl::arena_array<std::string_view> assignments{_pool, 4};
	const process_sub_scope process_subs{*this};
	// A stage's redirections are never undone, its process being the stage's -
	// except where one leads to a process substitution (#466): the scope above
	// waits for `echo x 2> >(cat) | cat`'s cat, which reads until fd 2 here is
	// closed. So a tree with a substitution keeps what the redirections
	// displaced, and this puts it back before the scope ends.
	tl::arena_array<saved_fd> displaced{_pool, 0};
	tl::arena_array<saved_fd>* const undo = t.has_process_subs() ? &displaced : nullptr;
	const stage_redirections redirections_of_the_stage{*this, displaced};
	_expansion_error = false;
	_no_match = false;
	bool has_command = build_argv(t, stage, argv, blocks, &assignments);
	// A fatal expansion error - `${x?}`, or `set -u` on an unset parameter - stops
	// the shell it happens in, and that shell is THIS one: the stage's subshell.
	// Expanding in the parent made `echo a | echo ${x?bad}` exit the whole shell,
	// so the command after the pipeline never ran; dash reports 2 for the stage and
	// carries on.
	if (_expansion_error)
		return _no_match ? 1 : kExpansionError;

	if (!has_command) {
		// No command name still performs the redirections and the assignments, in a
		// subshell - which this process already is, so they are applied directly
		// rather than through run_redirections_only, which forks one of its own.
		// The stage used to be skipped entirely, so `echo a | >out` created no file.
		// zsh's `<file | cmd` runs $READNULLCMD, as it does outside a pipeline.
		if (_noglob_alone && has_redirections(t, stage)) [[unlikely]]
			return no_command_to_redirect();
		if (has_redirections(t, stage) && wants_null_command(t, stage)) [[unlikely]] {
			if (!push_null_command(t, stage, argv, blocks))
				return 1;
			has_command = true;
		}
	}
	if (!has_command) {
		if (has_redirections(t, stage) && !apply_redirections(t, stage, undo))
			return redirection_error_status();
		tl::arena_array<std::string_view> traced{_pool, 4};
		if (const int refused = apply_assignments_in_order(t, stage, blocks, traced); refused != 0)
			return refused;
		if (_state.opts().trace) [[unlikely]]
			trace_command(traced, nullptr);
		return _substitutions != substitutions_before ? _state.last_status() : 0;
	}
	if (const int refused = refuse_extended_prefix(t, stage); refused != 0)
		return refused;

	// A `command` prefix has to be stripped HERE too, and not only in
	// run_simple_command. Without it argv[0] stayed `command`, the registry said
	// that was a builtin, and the handler table had no entry for it - so
	// `echo hi | command cat` ran nothing at all and reported success, which is the
	// stub-that-succeeds failure once more.
	const command_prefix cmd = take_command_prefix(argv);
	if (argv.empty() || argv[0] == nullptr)
		return reads_modifiers() && has_redirections(t, stage) ? no_command_to_redirect() : 0;
	if (_state.opts().trace) [[unlikely]]
		trace_command(tl::arena_array<std::string_view>{_pool, 1}, argv.data(), &t, stage);

	// A function or builtin in a pipeline stage runs in ITS OWN process - this one -
	// so its effects do not reach the shell. POSIX allows either, and running it in
	// a subshell is what dash does, which is why `f | cat` cannot set a variable in
	// the parent and `echo a | read x` cannot either - under sh and bash. Under
	// lastpipe (#399) a last stage like that never forks: last_stage_in_shell.
	//
	// A `command` prefix takes the FUNCTION table out of the question, so a stage
	// written `command f` where f is only a function is an external command that
	// will not be found - which is what dash reports for it.
	builtin_lookup builtin = find_builtin(_state, argv[0]);
	if (cmd.external) [[unlikely]]
		builtin = {};
	else if (builtin.extension) [[unlikely]]
		settle_extension(builtin, argv.data(), {assignments.data(), assignments.size()}, cmd);
	// Looked up ONCE and carried to the call, as run_simple_command does.
	const shell_state::function_definition* const function =
		cmd.present ? nullptr : _state.lookup_function(argv[0]);
	const bool in_process = function != nullptr || builtin.kind != builtin_kind::none;
	if (in_process) {
		// The executor's own builtins are dispatched here rather than through
		// try_run_builtin, which has no entry for any of them: `exec echo foo | cat`
		// printed nothing, and so did `echo hi | eval cat`. They come before the
		// apply_redirections below because each applies the stage's redirections
		// itself where it needs them.
		if (counts_late)
			_state.count_stage();
		int status = 0;
		if (try_run_executor_builtin(t, stage, argv, assignments, cmd, builtin, status))
			return status;
		// Nothing to put the fds back for - this process exists only for this
		// stage - but a process substitution (`undo` above). Its status matters though - a failed
		// redirection has to make the STAGE fail, and discarding the result ran the
		// builtin anyway, on the unredirected fds.
		if (!apply_redirections(t, stage, undo))
			return redirection_error_status();
		// POSIX 2.9.1 order for the stage too: the redirections, then the
		// assignments, then the command. THE PREFIX REACHED NEITHER DISPATCH BELOW
		// (#227): run_simple_command applies it before its try_run_builtin and its
		// function call, and try_run_executor_builtin applies it for its four, but
		// this branch went straight from the redirections to the command - so
		// `BLOCK_SIZE=1M ls -s . | cat` measured in the default unit while the same
		// command without the pipe honoured the prefix, a staged `cd` never saw a
		// `CDPATH=` prefix dash resolves, and a staged function read every prefixed
		// name as unset. `persist=true` with nothing to restore, for the same
		// reason the redirections pass nullptr above: this process exists only for
		// this stage, so there is no later command to hide the variables from
		// again - and the fork is what keeps POSIX's "affects only that command's
		// execution environment" true in the parent.
		if (function != nullptr && !assignments.empty() &&
		    _state.current_emulation().shell == emulation::bash) {
			_state.begin_prefix();
			if (!bind_prefix(assignments))
				return assignment_error();
			_call_notes |= call_prefix;
		} else if (!apply_prefix(assignments, /*persist=*/true, function != nullptr)) {
			return assignment_error();
		}
		// Still good when nothing ran since the lookup: a redirection or a prefix
		// can run a `$( )` that redefines the function, as in run_simple_command.
		const bool nothing_ran = !has_redirections(t, stage) && assignments.empty();
		if (cmd.present || !try_run_function(t, argv, status, nothing_ran ? function : nullptr)) {
			builtin_result r{};
			// The discard is safe HERE and nowhere by default, so the invariant is
			// written down rather than left to be re-derived: this branch is reached
			// only when `in_process` above found classify_builtin() != none, and #35
			// made the registry static_assert both ways, so a classified name always
			// has a handler. Discarding this same return where that did NOT hold is
			// what made `test 1 = 2` return 0. #165's extension table keeps the
			// invariant rather than weakening it: the classify above and the dispatch
			// here read the SAME `state.extension_builtins_enabled()` gate through the
			// same lookup, so a name one of them sees the other sees too.
			// `cmd.present` for the same reason the branch above passes it, though this
			// stage discards `r.flow` either way: a stage is its own process and has no
			// shell left to end. Passing it keeps the two sites saying the same thing.
			say_private_input(builtin, argv[0], t, stage);
			const bool handled = run_builtin(_state, builtin, argv.data(), r, cmd.present);
			LESH_ASSERT(handled);
			(void)handled;
			status = r.status;
		}
		return status;
	}

	// An external command: this process becomes it. No second fork - the stage was
	// forked before its words were expanded, so the process that expanded them is
	// the one that execs - and the prefix is expanded here for the same reason the
	// words are, beside them rather than inside become_command.
	tl::arena_array<std::string_view> expanded{_pool, 4};
	if (!expand_prefix(assignments, expanded, blocks))
		return kExpansionError;
	// With a process substitution the stage forks the command and outlives it
	// (#400), to wait for a `>(...)` and remove an `=(...)` file after it, as
	// run_simple_command does where it would have become the command.
	if (!_process_subs.empty()) [[unlikely]] {
		const spawned child = spawn(argv, {.group = getpgrp(), .in_shells_group = true}, &expanded,
		                            &t, stage, cmd.standard_path);
		if (child.pid <= 0)
			return child.pid == 0 ? child.status : 1;
		int wait_status = 0;
		(void)reap(child.pid, 0, &wait_status);
		return status_from_wait(wait_status);
	}
	become_command(argv, plan_exec(argv[0], &expanded, cmd.standard_path), &expanded, &t, stage,
	               cmd.standard_path);
}

// WHICH LAST STAGE THE SHELL RUNS ITSELF (#399), decided before anything forks.
// Everything but an external command: a builtin, a function, a compound
// command, an assignment or a redirection with no command, and a command whose
// name is not a plain word, since only expanding it says what it is - zsh
// expands it in the shell too. An external command named by a literal word
// keeps the fork it always had - the stage forks, expands and execs - so a
// pipeline ending in one costs what it did. Unless a word or an assignment
// could leave something behind: zsh expands an external command's words in
// the shell and globs them in the child, so `echo a | cat ${x:=1}` sets x and
// `set -u; echo a | cat $nosuch` stops the shell, while `cat *.none` fails
// the command alone. Its redirections it expands in the child, and so does
// the forked stage. A `( )` runs here and forks itself, as in zsh.
//
// The name is the word past zsh's precommand modifiers (#510), as it is for the
// command that runs: `echo a | noglob read x` sets x and `echo a | - cat` forks.
// `builtin`, `command`, `exec` and `nocorrect` need no look: the first three are
// builtins, and the parser drops the last. `time` makes the stage a
// timed_pipeline, which is no simple command.
bool tree_walking_executor::last_stage_in_shell(const tree& t, node_index stage) const {
	const node& self = t[stage];
	if (self.kind != node_kind::simple_command)
		return true;
	constexpr uint8_t kLiteralTest = syntax::flag_literal | syntax::flag_brace |
	                                 syntax::flag_open_bracket | syntax::flag_extended;
	bool named = false;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& w = t[t.child_of(self, i)];
		if (w.kind != node_kind::word && w.kind != node_kind::assignment)
			continue;
		const syntax::token& first = t.token_at(w.first_token);
		const bool literal = w.first_token == w.last_token &&
		                     (first.flags & kLiteralTest) == syntax::flag_literal;
		if (w.kind == node_kind::word && !named) {
			if (!literal)
				return true;
			const std::string_view name = t.text_of_token(first);
			if (_state.has_function(name) || classify_builtin(_state, name) != builtin_kind::none)
				return true;
			named = !((name == "-" || name == "noglob") && reads_modifiers());
			continue;
		}
		if (!literal && !expands_without_effects(t.text_of(w), _state.opts().error_on_unset))
			return true;
	}
	return !named;
}

// And with lastpipe off - sh and bash - the same stages run in the shell too, in
// a LAYER (#331) that is the subshell POSIX gives them (#347): `echo a | read x`
// forks nothing, and x is what it was. Where a `( )` could not be a layer
// neither can a stage, and it forks. Nothing here with a terminal to hand over:
// the callers ask that.
//
// Under pipefail they do not take a layer when an earlier stage is a process: a
// layer is over, and the pipe closed, before that process has written its few
// lines, and `f | { read v; }` would be 141 nearly every time. A forked last
// stage takes about as long to start as the first, as in bash.
auto tree_walking_executor::last_stage_place(const tree& t, node_index stage) const -> stage_place {
	if (!last_stage_in_shell(t, stage))
		return stage_place::process;
	if (_state.opts().on(zsh_opt::opt::lastpipe))
		return stage_place::shell;
	if (!_state.room_for_a_layer())
		return stage_place::process;
	if (_capture_layers != 0 || lazy_layer())
		return stage_place::layer;
	return subshell_fits_layer() && !_state.needs_own_process(t.text_of(t[stage]))
	           ? stage_place::layer
	           : stage_place::process;
}

int tree_walking_executor::run_stage_in_layer(const tree& t, node_index stage) {
	// `echo a | ( ... )` is one subshell, not two: the `( )` makes its own.
	if (is_plain_subshell(t, stage))
		return run_node(t, stage);
	layer_entry entry;
	[[maybe_unused]] const bool entered = enter_layer(entry);
	LESH_ASSERT(entered);  // last_stage_place asked for the room
	entry.lazy = true;
	entry.sink = _state.captured_output();
	if (!_state.like_zsh())
		_outer_jobs = nullptr;
	++_stages_layered;
	return leave_layer(entry, run_layered_body(t, stage));
}

// Whether command `n` is itself a stage with a pipe on its fd 0 (#388): the pipe
// was made for it, and is closed when it is done. A redirection of its own could
// put anything there.
bool tree_walking_executor::reads_only_the_pipe(const tree& t, node_index n) const {
	return n == _stage_command && &t == _stage_tree && (_stage_pipes & 1u) != 0 &&
	       !has_redirections(t, n);
}

// Said only to a builtin that takes it: an extension's, and `read` (#508).
void tree_walking_executor::say_private_input(const builtin_lookup& builtin, const char* name,
                                              const tree& t, node_index n) {
	if (builtin.extension ||
	    ((_stage_pipes & 1u) != 0 && std::string_view{name} == "read")) [[unlikely]]
		_state.set_private_input(reads_only_the_pipe(t, n));
}

// The last stage, run in the shell with the pipe on its fd 0 (#399). The pipe
// is connected BEFORE the stage's words expand, as for a forked stage (#50), so
// `echo a | echo $(cat)` reads the pipe; zsh expands first and reads the
// shell's own input there, which hangs on a terminal. The shell's fd 0 is held
// at 10 or above, close-on-exec so `echo a | exec cat` does not leak it, and
// comes back when the stage is done - which is also when the shell lets go of
// the pipe, so `yes | read v` ends on the SIGPIPE that close gives `yes`. An
// `exec 0<f` in the stage is undone with it, where zsh is left reading a
// stray pipe.
int tree_walking_executor::run_last_stage_in_shell(const tree& t, node_index stage, int input_fd,
                                                   stage_place place) {
	// A shell started with fd 0 closed may have been handed the pipe there.
	const bool pipe_on_stdin = input_fd == STDIN_FILENO;
	const int saved = pipe_on_stdin ? -1 : fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
	_state.note_context_change();
	if (!pipe_on_stdin) {
		dup2(input_fd, STDIN_FILENO);
		close(input_fd);
	}
	// Under multios the pipe is a source of the stage's own `<` (#353), in the
	// shell as in a forked stage.
	const syntax::tree* const outer_tree = _stage_tree;
	const node_index outer_command = _stage_command;
	const uint32_t outer_pipes = _stage_pipes;
	_stage_tree = &t;
	_stage_command = stage;
	_stage_pipes = 1u;
	_ran_nothing = {};
	const uint64_t substitutions_before = _substitutions;
	const int status =
		place == stage_place::layer ? run_stage_in_layer(t, stage) : run_node(t, stage);
	// Of the stage itself: `| { x=1 }` is a group, and leaves a status.
	_stage_left = _ran_nothing.node != stage || _ran_nothing.tree != &t ? stage_left::status
	              : _substitutions == substitutions_before              ? stage_left::nothing
	                                                                    : stage_left::substitution;
	_stage_tree = outer_tree;
	_stage_command = outer_command;
	_stage_pipes = outer_pipes;
	_state.note_context_change();
	if (saved >= 0) {
		dup2(saved, STDIN_FILENO);
		close(saved);
	} else {
		close(STDIN_FILENO);
	}
	return status;
}

namespace {

// A pipe whose two ends no command inherits except where a dup2 puts one.
bool pipe_cloexec(int (&fds)[2]) noexcept {
	if (::pipe(fds) == -1)
		return false;
	(void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	(void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	return true;
}

void close_if_open(int& fd) noexcept {
	if (fd >= 0)
		(void)::close(fd);
	fd = -1;
}

} // namespace

// Whether the pipeline lane can take stage `stage` (index `i` of `count`)
// before anything is expanded: one simple command whose words, assignments and
// redirection operands leave nothing behind when the shell expands them, so
// expanding them here rather than in a forked stage (#50) cannot be told apart.
bool tree_walking_executor::stage_fits_lane(const tree& t, node_index stage, uint32_t i,
                                            uint32_t count) const {
	const node& self = t[stage];
	if (self.kind != node_kind::simple_command || self.children_count == 0)
		return false;
	const bool nounset = _state.opts().error_on_unset;
	const bool multios = _state.opts().on(zsh_opt::opt::multios);
	for (uint32_t k = 0; k < self.children_count; ++k) {
		const node& child = t[t.child_of(self, k)];
		switch (child.kind) {
			case node_kind::word:
			case node_kind::assignment:
				if ((t.token_at(child.first_token).flags & syntax::flag_process_sub) != 0 ||
				    !expands_without_effects(t.text_of(child), nounset) ||
				    may_fail_to_match(t.text_of(child)))
					return false;
				break;
			case node_kind::redirect:
			case node_kind::here_doc: {
				// Under multios a stage's pipe is one more target of its own
				// redirection of that fd (#353): `echo hi >a | cat` writes both.
				// The spawn applies the redirection in the shell, which knows no
				// stage pipes, so such a stage keeps its fork.
				if (!multios)
					break;
				const int fd = child.kind == node_kind::here_doc
				                   ? static_cast<int>(t.here_doc_at(child.aux).fd)
				               : child.aux == 0xFFFFFFFFu
				                   ? default_fd_for(syntax::redirect_operator(t, child).kind)
				                   : static_cast<int>(child.aux);
				if ((fd == STDIN_FILENO && i > 0) || (fd == STDOUT_FILENO && i + 1 < count))
					return false;
			} break;
			default:
				return false;
		}
	}
	return true;
}

// THE PIPELINE LANE (never-fork phase 1, docs/research/never-fork.md section 8).
// A pipeline whose every stage is an external command or a #291-pure builtin
// runs with no fork: each external is spawned by the shell with its pipe ends
// on fds 0 and 1, and a pure builtin runs right here into an output_sink, its
// bytes fed to the next stage the way #352 feeds a here-string. `capture` is a
// `$( )` whose whole body is this pipeline: the last stage writes into it.
//
// Decided in full BEFORE anything runs - every stage expanded and classified -
// so a refusal (kLaneRefused) leaves nothing behind and the caller takes the
// fork path. LESH_SPAWN=fork refuses everything.
//
// What a buffered pure stage changes (section 6.2, owner decision 1): it is
// done before the next stage starts, so its stderr comes first, and a reader
// that leaves early cannot make it 141. Over 64 KiB of output it is fed by a
// forked writer instead, which is today's process and today's SIGPIPE.
int tree_walking_executor::run_pipeline_without_fork(const tree& t, node_index n,
                                                     tl::arena_array<char>* capture,
                                                     uint64_t caught, int* ended_by) {
	if (!_state.spawns_without_fork() || !_process_subs.empty() || _state.counts_subshells())
		return kLaneRefused;
	// A terminal to hand over, or groups to form, is phase 8's. A `$( )`'s
	// subshell had neither: it dropped the tty and stayed in the shell's group.
	if (capture == nullptr && (_state.tty_fd() >= 0 || _state.forms_process_groups()))
		return kLaneRefused;
	// `set -x` traces each stage through PS4, which may expand anything, in the
	// stage's process; `set -n` runs nothing.
	if (_state.opts().trace || (_state.opts().no_exec && !_state.interactive()))
		return kLaneRefused;
	// zsh's command_not_found_handler runs only for a stage whose name the
	// search does not find (#437), asked per stage below.
	const bool handler = search_runs_shell_code(true);
	const node& self = t[n];
	if (_state.needs_own_process(t.text_of(self))) [[unlikely]]
		return kLaneRefused;
	const uint32_t count = self.children_count;
	// THE LAST STAGE THE SHELL RUNS ITSELF (#399), in a layer when lastpipe is
	// off: nothing is asked of it below, whatever it is - `echo x | read v`,
	// `ls | while read l; do ...; done`. A `$( )` whose whole body is the
	// pipeline has no layer yet and refuses; the layer it then opens comes
	// back here. Not while the window holds signals: shell code would run with
	// a Ctrl-C it should hear waiting for the window's end.
	const node_index last = t.child_of(self, count - 1);
	const stage_place place =
		capture == nullptr && caught == 0 ? last_stage_place(t, last) : stage_place::process;
	// Under lastpipe always, as in the fork lane; in a layer only when the
	// stage is not one of the lane's own, which need none.
	bool runs_last_here = place == stage_place::shell;
	for (uint32_t i = 0; i + (runs_last_here ? 1 : 0) < count; ++i)
		if (!stage_fits_lane(t, t.child_of(self, i), i, count)) {
			if (i + 1 < count || place == stage_place::process)
				return kLaneRefused;
			runs_last_here = true;
		}
	// A closed fd 0 or 1 would be where pipe(2) puts a stage's end.
	if (::fcntl(STDIN_FILENO, F_GETFD) == -1 || ::fcntl(STDOUT_FILENO, F_GETFD) == -1)
		return kLaneRefused;

	// EXPANDED AND CLASSIFIED, every stage, into one argv run: stage i's words
	// start at stages[i].argv_at and end at a null.
	struct lane_stage {
		uint32_t argv_at;
		uint32_t assign_at;
		uint32_t assign_end;
		bool pure;
		bool streamed = false;
	};
	tl::arena_blocks blocks{_pool};
	tl::arena_array<char*> words{_pool, 16};
	const operand_scope operands_of_these_commands{_state, words};
	tl::arena_array<std::string_view> assigns{_pool, 4};
	tl::arena_array<lane_stage> stages{_pool, count};
	_expansion_error = false;
	// False when the lane does not take the stage.
	const auto classify = [&](uint32_t i) -> bool {
		const node_index stage = t.child_of(self, i);
		const auto at = static_cast<uint32_t>(words.size());
		const auto assign_at = static_cast<uint32_t>(assigns.size());
		// Nothing can fail to expand, after stage_fits_lane. No name means the
		// stage assigns or redirects with no command: the subshell's.
		if (!build_argv(t, stage, words, blocks, &assigns) || _expansion_error ||
		    _saw_extended_assignment || words.size() == at || words[at] == nullptr)
			return false;
		const char* name = words[at];
		// zsh's `-`, which the forked stage and the shell take off.
		if (name[0] == '-' && name[1] == '\0' && reads_modifiers()) [[unlikely]]
			return false;
		const bool redirected = has_redirections(t, stage);
		const auto assign_end = static_cast<uint32_t>(assigns.size());
		if (_state.has_function(name))
			return false;
		bool pure = false;
		bool streamed = false;
		if (classify_builtin(_state, name) != builtin_kind::none) {
			const bool bare = !redirected && assign_end == assign_at;
			// Asked after the #291 list, whose builtins have no such question.
			const auto declined = [&] {
				return extension_declines(_state, &words[at],
				                          {assigns.data() + assign_at, assign_end - assign_at});
			};
			// A READER at the front (#433): `cat f | wc -l`. No prefix and no
			// redirection, as a pure stage.
			if (i == 0 && count > 1 && bare && extension_is_reader(_state, name))
				streamed = !declined();
			else if (bare && builtin_fits_capture(&words[at]))
				pure = true;
			else if (!declined())
				return false;
		}
		if (!pure && !streamed) {
			for (uint32_t a = assign_at; a < assign_end; ++a) {
				const size_t eq = assigns[a].find('=');
				if (eq == std::string_view::npos || _state.is_readonly(assigns[a].substr(0, eq)))
					return false;
			}
			if (redirected && !redirections_fit_spawn(t, stage))
				return false;
			const char* found = nullptr;
			if (handler) [[unlikely]] {
				tl::arena_array<std::string_view> prefix{_pool, 1};
				for (uint32_t a = assign_at; a < assign_end; ++a)
					prefix.push(assigns[a]);
				if (!search_finds(name, prefix, found))
					return false;
			}
		}
		stages.push({.argv_at = at, .assign_at = assign_at, .assign_end = assign_end, .pure = pure,
		             .streamed = streamed});
		return true;
	};
	for (uint32_t i = 0; i + (runs_last_here ? 1 : 0) < count; ++i)
		if (!classify(i)) {
			if (i + 1 < count || place == stage_place::process)
				return kLaneRefused;
			runs_last_here = true;
			_expansion_error = false;
		}

	// `$( ... | $cmd )`, a name only its expansion told: an external here writes
	// fd 1, and the bytes belong to the capture around this layer.
	if (!runs_last_here && capture == nullptr && _state.captured_output() != nullptr &&
	    !stages[count - 1].pure) [[unlikely]]
		runs_last_here = true;
	if (runs_last_here && place == stage_place::layer && _state.opts().pipefail)
		for (uint32_t i = 0; i + 1 < count; ++i)
			if (!stages[i].pure)
				return kLaneRefused;  // see last_stage_place

	// A STREAMED FIRST STAGE (#433) runs in the shell AFTER every later stage
	// has started, writing into the first pipe while they read it - so every
	// later stage must be a process: a pure one would run (and be done) before
	// a byte reached it, and a lastpipe stage would wait on the shell itself.
	const bool streams_first = stages[0].streamed;
	if (streams_first) {
		if (runs_last_here)
			return kLaneRefused;
		for (uint32_t i = 1; i < count; ++i)
			if (stages[i].pure)
				return kLaneRefused;
		// The reader runs in the shell while the window holds its signals: a
		// Ctrl-C it should hear (#179) would wait for the window's end.
		if (caught != 0)
			return kLaneRefused;
	}
	++_pipelines_without_fork;
	// Before the first stage starts, and closed once every stage is reaped.
	spawn_signal_window window{caught};

	// The capture's end. A pipe, drained while the stages run - except behind a
	// streamed first stage, which is the shell writing: the shell cannot also
	// be reading, so the last stage writes an unlinked file the shell reads
	// once every stage is done. A pipe there would fill at 64 KiB and stop the
	// stage that the shell's own writes are waiting on.
	int capture_pipe[2] = {-1, -1};
	if (capture != nullptr && !stages[count - 1].pure) {
		if (streams_first) {
			capture_pipe[1] = scratch_file();
			if (capture_pipe[1] < 0)
				return 1;
		} else if (!pipe_cloexec(capture_pipe)) {
			report("pipe: %s", std::strerror(errno));
			return 1;
		}
	}

	// Per stage: the pid to wait for, or 0 with the status already known.
	tl::arena_array<pid_t> pids{_pool, count};
	tl::arena_array<int> statuses{_pool, count};
	int input = -1;  // the read end the next stage gets; -1 is the shell's fd 0
	bool launch_failed = false;
	constexpr size_t kPureStageCap = 64 * 1024;  // owner decision 1

	// The streamed stage's pipe: its read end is the second stage's input,
	// its write end the stage's fd 1 once the rest are running.
	int stream_ends[2] = {-1, -1};
	if (streams_first) {
		if (!pipe_cloexec(stream_ends)) {
			report("pipe: %s", std::strerror(errno));
			close_if_open(capture_pipe[1]);
			return 1;
		}
		input = stream_ends[0];
		pids.push(0);
		statuses.push(0);
	}

	for (uint32_t i = streams_first ? 1 : 0; i < count; ++i) {
		const bool is_last = i + 1 == count;
		const node_index stage = t.child_of(self, i);
		const lane_stage& s = stages[i];
		char** const argv = words.data() + s.argv_at;

		if (is_last && runs_last_here) {
			const int status = run_last_stage_in_shell(t, t.child_of(self, i), input, place);
			if (is_timed(t, n)) [[unlikely]]
				timed_stage_over(i);
			input = -1;
			pids.push(0);
			statuses.push(status);
			break;
		}

		if (s.pure) {
			const bool to_stdout = is_last && capture == nullptr;
			_capture_text.clear();
			// A layered `$( )` around this one has its own sink, put back after.
			tl::string* const outer = _state.captured_output();
			if (!to_stdout)
				_state.set_captured_output(&_capture_text);
			builtin_result result{};
			if (!try_run_builtin(_state, argv, result, false)) {
				report("%s: not implemented", argv[0]);
				result.status = 127;
			}
			_state.set_captured_output(outer);
			if (to_stdout)
				std::fflush(nullptr);
			// The builtin never reads: what an earlier stage writes now meets a
			// closed pipe, as it met an exited stage.
			close_if_open(input);
			pids.push(0);
			statuses.push(result.status);
			if (is_last) {
				if (capture != nullptr)
					take_text(_capture_text, *capture);
				break;
			}
			const std::string_view text{_capture_text.data(), _capture_text.size()};
			if (text.size() <= kPureStageCap) {
				input = input_holding(text);
				if (input == -1) {
					launch_failed = true;
					break;
				}
				(void)::fcntl(input, F_SETFD, FD_CLOEXEC);
				continue;
			}
			// OVER THE CAP: a writer process streams the bytes, today's shape.
			int ends[2];
			if (!pipe_cloexec(ends)) {
				report("pipe: %s", std::strerror(errno));
				launch_failed = true;
				break;
			}
			std::fflush(nullptr);
			const pid_t writer = fork_child();
			if (writer == 0) {
				_state.enter_subshell();
				(void)::close(ends[0]);
				size_t done = 0;
				while (done < text.size()) {
					const ssize_t put = ::write(ends[1], text.data() + done, text.size() - done);
					if (put < 0 && errno == EINTR)
						continue;
					if (put <= 0)
						_exit(1);
					done += static_cast<size_t>(put);
				}
				_exit(result.status);
			}
			(void)::close(ends[1]);
			if (writer == -1) {
				report_no_process(errno);
				(void)::close(ends[0]);
				launch_failed = true;
				break;
			}
			pids[pids.size() - 1] = writer;
			input = ends[0];
			continue;
		}

		int ends[2] = {-1, -1};
		if (!is_last && !pipe_cloexec(ends)) {
			report("pipe: %s", std::strerror(errno));
			launch_failed = true;
			break;
		}
		const int output = !is_last ? ends[1] : capture != nullptr ? capture_pipe[1] : STDOUT_FILENO;
		// The stage's own argv and prefix, as spawn_without_fork takes them.
		size_t argc = 0;
		while (argv[argc] != nullptr)
			++argc;
		tl::arena_array<char*> stage_argv{_pool, argc + 1};
		for (size_t k = 0; k <= argc; ++k)
			stage_argv.push(argv[k]);
		tl::arena_array<std::string_view> prefix{_pool, 1};
		for (uint32_t a = s.assign_at; a < s.assign_end; ++a)
			prefix.push(assigns[a]);
		tl::arena_array<std::string_view> expanded{_pool, 1};
		spawned child{.pid = 0, .status = 1};
		if (expand_prefix(prefix, expanded, blocks)) {
			std::fflush(nullptr);
			// The search is paid once, in the shell, from the lane's private cache
			// (#425), which `hash` never lists: the forked stage left the table alone.
			exec_plan plan = plan_exec(stage_argv[0], &expanded, false);
			if (plan.remembered == nullptr && std::strchr(stage_argv[0], '/') == nullptr &&
			    !assigns_path(expanded))
				plan.remembered = _state.lane_command(stage_argv[0], plan.path);
			child = spawn_without_fork(stage_argv,
			                           {.input_fd = input < 0 ? STDIN_FILENO : input,
			                            .output_fd = output,
			                            .in_shells_group = true},
			                           plan, t, stage);
		}
		close_if_open(input);
		close_if_open(ends[1]);
		input = ends[0];
		if (child.pid == -1) {
			launch_failed = true;
			break;
		}
		pids.push(child.pid > 0 ? child.pid : 0);
		statuses.push(child.pid > 0 ? 0 : child.status);
	}
	close_if_open(input);
	pass_missed_interrupt(pids.data(), pids.size());
	if (streams_first) {
		// Every later stage is running: the reader runs here, its fd 1 the
		// first pipe and its capture taken aside, so the builtin context says
		// a pipe, as a forked stage saw (#433). Its stdin is the shell's.
		if (!launch_failed)
			statuses[0] = run_streamed_stage(words.data() + stages[0].argv_at, stream_ends[1]);
		close_if_open(stream_ends[1]);
	}
	if (streams_first) {
		// The file is read once every stage is done (below), not drained.
	} else {
		close_if_open(capture_pipe[1]);
	}
	if (capture_pipe[0] >= 0) {
		// Drained even when nothing ran: `$(nosuch 2>&1 | cat)`'s cat is the one.
		if (!launch_failed)
			drain_capture(capture_pipe[0], *capture);
		close_if_open(capture_pipe[0]);
		end_writers(_state.signals(), pids.data(), pids.size());
	}

	if (launch_failed) {
		close_if_open(capture_pipe[1]);
		// run_pipeline's answer to #268: the stages started are ended and reaped.
		for (size_t i = 0; i < pids.size(); ++i)
			if (pids[i] > 0) {
				::kill(pids[i], SIGTERM);
				::kill(pids[i], SIGCONT);
			}
		for (size_t i = 0; i < pids.size(); ++i)
			if (pids[i] > 0) {
				int ignored = 0;
				(void)reap(pids[i], 0, &ignored);
			}
		return 1;
	}

	// Composed as run_pipeline composes it, pipefail read after the run.
	int last_status = 0;
	int rightmost_failure = 0;
	uint64_t died_of = 0;
	bool reaped = false;
	const bool shells_last = runs_last_here && place == stage_place::shell;
	const bool timed = is_timed(t, n);
	tl::arena_array<int> ended{_pool, timed ? static_cast<uint32_t>(pids.size()) : 0};
	if (timed) [[unlikely]] {
		for (size_t i = 0; i < pids.size(); ++i)
			ended.push(0);
		await_timed({pids.data(), pids.size()}, {ended.data(), ended.size()});
		report_timed_stages(t, n, runs_last_here);
	}
	for (size_t i = 0; i < pids.size(); ++i) {
		if (shells_last && i + 1 == pids.size() && _stage_left == stage_left::nothing)
			statuses[i] = last_status;
		int status = statuses[i];
		if (pids[i] > 0) {
			int wait_status = 0;
			if (timed) [[unlikely]]
				wait_status = ended[i];
			else
				(void)reap(pids[i], 0, &wait_status);
			died_of |= death_bit(wait_status);
			reaped = true;
			status = status_from_wait(wait_status);
			statuses[i] = status;
		}
		if (status != 0)
			rightmost_failure = status;
		if (i + 1 == pids.size())
			last_status = status;
		else if (i + 2 == pids.size())
			last_status = status;  // of the stage before the last one
	}
	if (streams_first && capture_pipe[1] >= 0) {
		read_scratch_file(capture_pipe[1], *capture);
		close_if_open(capture_pipe[1]);
	}
	if (window.open()) [[unlikely]] {
		const int signo = window.close(pids.data(), pids.size(), _state.signals(), died_of);
		if (ended_by != nullptr)
			*ended_by = signo;
	}
	if (reaped && capture != nullptr)
		await_reaped_sigchld();
	record_pipeline(statuses.data(), static_cast<uint32_t>(statuses.size()), shells_last);
	return _state.opts().pipefail ? rightmost_failure : last_status;
}

// THE STREAMED FIRST STAGE (#433): a reader builtin run in the shell with its
// fd 1 on the pipe `into`, after the stages that read it have started. The
// capture a `$( )` around it set is taken aside - the stage writes the pipe -
// and fd 1 comes back when it is done. Its status, as a forked stage's: 141
// when the reader left first and SIGPIPE was not ignored (the extension
// seam's guard, #233).
int tree_walking_executor::run_streamed_stage(char** argv, int into) {
	flush_command_streams();
	std::fflush(nullptr);
	const int saved = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
	if (saved < 0 || ::dup2(into, STDOUT_FILENO) < 0) {
		report("fd 1: %s", std::strerror(errno));
		if (saved >= 0)
			::close(saved);
		return 1;
	}
	_state.note_context_change();
	tl::string* const outer = _state.captured_output();
	_state.set_captured_output(nullptr);
	std::clearerr(stdout);
	builtin_result result{};
	if (!try_run_builtin(_state, argv, result, false)) {
		report("%s: not implemented", argv[0]);
		result.status = 127;
	}
	std::fflush(stdout);
	std::clearerr(stdout);
	(void)::dup2(saved, STDOUT_FILENO);
	::close(saved);
	_state.note_context_change();
	_state.set_captured_output(outer);
	return result.status;
}

// An unlinked file in $TMPDIR (or /tmp), open for reading and writing at 10 or
// above, close-on-exec: a capture's end no pipe buffer limits. -1, reported,
// when none could be made.
int tree_walking_executor::scratch_file() {
	std::string_view dir;
	if (!_state.lookup("TMPDIR", dir) || dir.empty())
		dir = "/tmp";
	constexpr std::string_view kName = "/lesh-out.XXXXXX";
	tl::arena_blocks blocks{_pool};
	char* const path = blocks.take(dir.size() + kName.size() + 1, 1);
	std::memcpy(path, dir.data(), dir.size());
	std::memcpy(path + dir.size(), kName.data(), kName.size());
	path[dir.size() + kName.size()] = '\0';
	const int made = ::mkstemp(path);
	if (made < 0) {
		report("%s: %s", path, std::strerror(errno));
		return -1;
	}
	(void)::unlink(path);
	const int high = ::fcntl(made, F_DUPFD_CLOEXEC, 10);
	::close(made);
	if (high < 0)
		report("%s", std::strerror(errno));
	return high;
}

void tree_walking_executor::read_scratch_file(int fd, tl::arena_array<char>& out) {
	char buffer[16384];
	off_t at = 0;
	for (;;) {
		const ssize_t got = ::pread(fd, buffer, sizeof buffer, at);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		for (ssize_t k = 0; k < got; ++k)
			out.push(buffer[k]);
		at += got;
	}
}

namespace {

// THE STAGES OF A FOREGROUND PIPELINE START TOGETHER (#458): none takes the
// terminal before all are in the job's group. A Ctrl-C while the later ones
// were still to be forked killed the first alone, `cat` then read its end of
// file, answered 0, and the line went on. Until then the key is the shell's,
// and keyboard_relay passes it to all of them.
//
// A pipe nobody writes to: a stage reads until the shell closes the other end.
// No descriptor to be had means no waiting.
class start_line {
public:
	void open() noexcept {
		if (::pipe(_ends) != 0)
			_ends[0] = _ends[1] = -1;
	}
	~start_line() { go(); }
	// In the shell: all are here, or there will be no more.
	void go() noexcept {
		for (int& end : _ends)
			if (end >= 0)
				::close(std::exchange(end, -1));
	}
	// In a stage. The last one is there when all are, and goes on at once.
	void await(bool last) noexcept {
		if (_ends[1] < 0)
			return;
		::close(std::exchange(_ends[1], -1));
		char none = 0;
		while (!last && ::read(_ends[0], &none, 1) < 0 && errno == EINTR) {
		}
		::close(std::exchange(_ends[0], -1));
	}

private:
	int _ends[2] = {-1, -1};
};

} // namespace

int tree_walking_executor::run_pipeline(const tree& t, node_index n, bool background) {
	// bash's DEBUG trap runs in the parent for each stage (#428).
	if ((_state.signals().debug_trap() & signal_state::kDebugNode) != 0 && _debug_quiet == 0)
		[[unlikely]]
		return run_pipeline_debugged(t, n, background);
	// Stages are processes, and the last one's fd 1 is the capture: a layered
	// body spawns them from the layer when the pipeline lane takes them (#331
	// phase 5) and forks here when it does not (phase 4). One unwrapped
	// command is no pipeline.
	if (t[n].children_count > 1 && lazy_layer()) [[unlikely]] {
		if (!background) {
			if (const int status = pipeline_in_layer(t, n); status != kLaneRefused)
				return status;
		}
		if (fork_out_of_layer(shell_state::unscoped::process))
			return 0;
	}
	const node& self = t[n];
	LESH_ASSERT(self.children_count >= 2);
	// Externals and pure builtins only: no fork at all (never-fork phase 1).
	if (!background) {
		if (const int status = run_pipeline_without_fork(t, n, nullptr); status != kLaneRefused)
			return status;
	}

	// zsh runs the last stage in the shell, and so asks for it too.
	if (const node_index last = t.child_of(self, self.children_count - 1);
	    !background && t[last].kind == node_kind::simple_command && t[last].children_count > 1 &&
	    t.text_of(t[t.child_of(t[last], 0)]) == "rm") [[unlikely]] {
		tl::arena_blocks blocks{_pool};
		if (const int refused = refuse_rm_star(t, last, blocks); refused != 0)
			return refused;
	}

	tl::arena_array<pid_t> pids{_pool, self.children_count};
	// The first child becomes the leader; the rest join it. In the last stage of a
	// pipeline all of them join that one's.
	pid_t group = !background && hands_over_terminal() ? join_stage() : 0;
	int input_fd = STDIN_FILENO;
	// A STAGE THAT COULD NOT BE STARTED FAILS THE PIPELINE (#268). The loop used
	// to report the fork and go on, so the next stage became the group leader
	// reading a pipe nobody wrote, and `: | :` with no process to spare answered 0.
	// dash (`Cannot fork`, an error), bash (throw_to_top_level after killing the
	// pipeline) and zsh (`fork failed`, errflag, lastval 1) all stop there: no
	// stage after the failed one starts, and the pipeline does not succeed. The
	// stages already started are TERMINATED and reaped, bash's answer and the
	// only one of the three that leaves nothing behind: dash and zsh abandon
	// them, and waiting instead would hang on `sleep 100 | cat` for the sleep.
	// The status is 1, zsh's and what every other failed fork in this file
	// answers.
	bool launch_failed = false;
	// THE LAST STAGE IN THE SHELL (#399): zsh's answer, and bash's lastpipe.
	// `echo x | read v` sets v, and a loop at the end of a pipeline keeps its
	// counts. Read once, at launch, from the option the emulation sets: on in
	// the zsh and lesh presets, off under `emulate sh` and `emulate bash`. Not
	// for `a | b &`, and not while the shell hands the terminal to its jobs:
	// there the stages own the terminal while the shell runs, and only a stage
	// that starts no process of its own is the shell's (#523, last_stage.cpp).
	// bash's lastpipe is off there. In sh and bash the stage gets a layer
	// (last_stage_place).
	const bool shell_may_run_last = !background && _state.tty_fd() < 0;
	const bool at_prompt = !background && hands_over_terminal() &&
	                       stage_runs_at_prompt(t, t.child_of(self, self.children_count - 1));
	int in_shell_status = -1;  // the last stage's, when the shell ran it
	tl::arena_array<int> ended{_pool, self.children_count};
	tl::arena_array<job_phase> known{_pool, at_prompt ? self.children_count : 0};
	stage_job job{.t = &t, .n = n};
	keyboard_relay relay;
	if (!background && hands_over_terminal())
		relay.begin(_state.signals(), _state.tty_fd());
	start_line line;
	if (!background && hands_over_terminal())
		line.open();
	refresh_jobs();
	const bool controlled = _state.forms_process_groups();

	for (uint32_t i = 0; i < self.children_count; ++i) {
		const bool is_last = (i + 1 == self.children_count);

		int pipe_fds[2] = {-1, -1};
		if (!is_last && pipe(pipe_fds) == -1) {
			report("pipe: %s", std::strerror(errno));
			launch_failed = true;
			break;
		}

		const node_index stage = t.child_of(self, i);
		if (is_last && at_prompt) {
			// The others wait at the line: the terminal is theirs before one of
			// them runs, and nobody else gives it away once the stage does.
			(void)::tcsetpgrp(_state.tty_fd(), group);
			relay.to(group);
			pass_missed_interrupt(pids.data(), pids.size());
			line.go();
			relay.end();
			for (size_t k = 0; k < pids.size(); ++k) {
				ended.push(0);
				known.push(job_phase::running);
			}
			job.group = group;
			job.tty = _state.tty_fd();
			job.pids = {pids.data(), pids.size()};
			job.ended = {ended.data(), ended.size()};
			job.now = {known.data(), known.size()};
			job.left = pids.size();
			in_shell_status = run_last_stage_at_prompt(job, stage, input_fd);
			if (is_timed(t, n)) [[unlikely]]
				timed_stage_over(i);
			break;
		}
		if (is_last && shell_may_run_last) {
			if (const stage_place place = last_stage_place(t, stage);
			    place == stage_place::shell ||
			    (place == stage_place::layer && !_state.opts().pipefail)) {
				in_shell_status = run_last_stage_in_shell(t, stage, input_fd, place);
				if (is_timed(t, n)) [[unlikely]]
					timed_stage_over(i);
				break;
			}
		}

		// The fork comes FIRST, before anything in the stage is evaluated. POSIX
		// 2.9.2 puts each stage in a subshell environment with its input already
		// connected, and expanding the words is part of running the command - so a
		// command substitution in them must see the PIPE on fd 0. Expanding in the
		// shell first, which is what this did, made `echo a | echo $(cat)` read the
		// shell's own stdin: empty against /dev/null and a HANG on a terminal. See
		// issue #50.
		std::fflush(nullptr);
		const pid_t shell = ::getpid();  // take_terminal_in_child
		const pid_t pid = fork_child_for_keys();
		if (pid == 0) {
			// EVERY STAGE TAKES THE TERMINAL FOR THE JOB (#160, #158 decision 3,
			// #458): a pipeline is ONE foreground job in one group, and it is that
			// group the terminal goes to, whoever says so. It was the leader alone,
			// and a later stage that got the processor first read a terminal that
			// was still the shell's. `ls | less` pages because of this line.
			//
			// Before the dup2s further down: fd 0 is about to become a pipe.
			if (at_prompt) {
				// In the group first: the shell gives it the terminal (#523).
				join_job(group, /*foreground=*/false, shell);
				line.await(false);
				if (::getppid() != shell)
					_exit(128 + SIGINT);
			} else {
				line.await(is_last);
				join_job(group, !background, shell);
			}
			// A stage is a SUBSHELL ENVIRONMENT, and this is the one place per stage
			// that is already inside it - after the fork, before anything in the
			// stage is evaluated. So the traps reset here, exactly as they do for
			// `( ... )`, for `&` and for `$( ... )`: the handlers this shell set
			// belong to it, and only an IGNORE carries in. Without it a stage RAN THE
			// PARENT'S HANDLERS - `trap "echo TRAP" USR1; { "$TESTEE" -c 'kill -s
			// USR1 $PPID'; echo body; } | cat` printed TRAP and carried on where dash
			// and bash are killed by the signal (#53).
			//
			// enter_subshell rather than reset_for_subshell alone, because the trap
			// action's entry status goes with it - see shell_state. It is also what
			// drops #52's interactive defaults, which belong to the process that
			// reads commands and has a prompt to return to and not to a stage; and it
			// leaves #37's ignored-on-entry rule alone, which is why a signal the
			// shell was invoked ignoring is still untrappable in a stage.
			//
			// A BACKGROUND PIPELINE'S STAGES (#307) are what run_async's child is
			// for a single command: with SIGINT and SIGQUIT ignored when there is no
			// job control, and the FIRST stage reading /dev/null. dash gives each
			// stage of `a | b &` the same, stage by stage.
			_state.enter_subshell(!background);
			if (background && !controlled) {
				begin_without_job_control();
				if (i == 0)
					stdin_from_dev_null();
			}
			// The stage gets its OWN EXIT trap, and the flag must be cleared for it -
			// the same reason run_subshell clears it, for a stage forked from inside
			// the parent's EXIT trap.
			_exit_trap_ran = false;
			if (input_fd != STDIN_FILENO) { dup2(input_fd, STDIN_FILENO); close(input_fd); }
			// The READ end of this stage's own output goes too: a stage holding it
			// is a reader that never leaves, so once the real reader exits the
			// stage's writes neither fail nor raise SIGPIPE - `yes | head -1` blocked
			// forever on a full pipe, and `tail -f`'s gone-reader poll never fired.
			if (!is_last) {
				close(pipe_fds[0]);
				dup2(pipe_fds[1], STDOUT_FILENO);
				close(pipe_fds[1]);
			}
			// Under multios the pipes are targets of the stage's own redirections
			// (#353): `echo hi >a | cat` writes hi to a and to cat, and
			// `echo P | cat <a` reads P and then a.
			_stage_tree = &t;
			_stage_command = stage;
			_stage_pipes = (i > 0 ? 1u : 0u) | (is_last ? 0u : 2u);
			// A stage may be a COMPOUND command - `echo x | { read v; ... }` and
			// `... | while read l; do ...; done` are both ordinary shell. Only a
			// simple command has words to expand and a name to dispatch on, which is
			// all run_pipeline_stage adds over run_node.
			// A compound stage's own last command may become the stage, as a
			// simple stage does (#306): `( cmd ) | x` and `{ a; cmd; } | x`.
			if (t[stage].kind != node_kind::simple_command)
				claim_last_command(t, stage);
			if (is_plain_subshell(t, stage))
				_state.fork_is_the_subshell();
			int status = t[stage].kind == node_kind::simple_command
			                 ? run_pipeline_stage(t, stage, background)
			                 : run_node(t, stage);
			// And it RUNS that trap on the way out, which is the answer run_subshell
			// gave in 7a52868 and the answer a stage has to match: `{ trap "echo S"
			// EXIT; echo body; } | cat` prints body and then S in dash, and printed
			// only body here. An EXTERNAL command never reaches this - the stage
			// EXECS and the trap goes with the process it replaced, which is what
			// POSIX says and what dash does.
			int from_trap = 0;
			if (run_exit_trap(from_trap))
				status = from_trap;
			std::fflush(nullptr);
			finish_orphan_writers();
			_exit(status);
		}
		if (pid == -1) {
			report_no_process(errno);
			launch_failed = true;
			if (input_fd != STDIN_FILENO)
				close(input_fd);
			if (!is_last) {
				close(pipe_fds[0]);
				close(pipe_fds[1]);
			}
			break;
		}
		if (pid > 0) {
			place_in_group(pid, group == 0 ? pid : group);
			pids.push(pid);
			if (group == 0)
				group = pid;
		}

		// Close our copies. Every stage must close the ends it does not use, or a
		// reader waits forever on a writer that is still open in a process that
		// will never write - the classic pipeline hang.
		if (input_fd != STDIN_FILENO)
			close(input_fd);
		if (!is_last) {
			close(pipe_fds[1]);
			input_fd = pipe_fds[0];
		}
	}

	// `a | b &` (#307): every stage is the shell's own child and nothing waits
	// here. `$!` is the LAST stage, as in dash, and `wait $!` reaps the whole
	// pipeline - see run_wait. `pipefail` is read now, at launch, which is when
	// bash reads it for a background job.
	if (launch_failed) {
		line.go();
		// bash's terminate_current_pipeline: TERM, then CONT for a stage that
		// was stopped before it could act on it.
		for (size_t i = 0; i < pids.size(); ++i) {
			::kill(pids[i], SIGTERM);
			::kill(pids[i], SIGCONT);
		}
		for (size_t i = 0; i < pids.size(); ++i) {
			int ignored = 0;
			(void)reap(pids[i], 0, &ignored);
		}
		if (!background)
			reclaim_terminal();
		return 1;
	}
	if (background) {
		if (pids.size() == 0)
			return 1;
		if (_disowns_job) [[unlikely]] {
			for (const pid_t pid : pids)
				_disowned.push_back(pid);
		} else {
			start_job(t, n, {pids.data(), pids.size()});
		}
		std::ignore = _state.set("!", tl::decimal(pids[pids.size() - 1]));
		return 0;
	}

	// Only now, so that a key reaches every stage and not the first alone.
	if (!at_prompt) [[likely]] {
		relay.to(group);
		pass_missed_interrupt(pids.data(), pids.size());
		line.go();
	}

	// Every member must be waited on or it becomes a zombie. POSIX defines the
	// pipeline's status as its LAST command's - unless `set -o pipefail`, which
	// makes it the status of the RIGHTMOST member that failed, and zero when none
	// did. `exit 1 | exit 2 | exit 0` is 0 without the option and 2 with it.
	//
	// Under job control the stages are waited for as they stop or end, whichever
	// comes first (await_stages): a stage that stopped must not hide behind one
	// that never will.
	// The stages are waited even when the shell's own last stage ran `exit`
	// (#399). zsh leaves at once there, and `sleep 5 | exit 3` takes it no
	// time; here it takes the sleep. An executor that outlives the `exit` - a
	// test's, an embedder's - would otherwise keep a zombie no one reaps, and
	// a later wait with SIGCHLD ignored blocks on it for good.
	const bool timed = is_timed(t, n);
	int last_status = 0;
	int rightmost_failure = 0;
	// The WAIT status beside each derived one, for the interrupt note below. The
	// derived `int` cannot answer its question: 130 from a child killed by SIGINT
	// and 130 from `exit 130` are the same number, and only WIFSIGNALED tells them
	// apart. Kept in step with the two above rather than recomputed, so the member
	// the note asks about is by construction the member `$?` came from.
	int last_wait = 0;
	int rightmost_failure_wait = 0;
	tl::arena_array<int> statuses{_pool, pids.size() + 1};
	for (size_t i = ended.size(); i < pids.size(); ++i)
		ended.push(0);
	if (job.in_child || job.cut_by == SIGTSTP) [[unlikely]] {
		// The job is the shell's to wait for, with `fg`; in its child the others
		// are nobody's.
		for (size_t i = 0; i < pids.size(); ++i)
			statuses.push(job.now[i] == job_phase::ended     ? status_from_wait(ended[i])
			              : job.now[i] == job_phase::stopped && !job.in_child
			                  ? 128 + WSTOPSIG(ended[i])
			                  : 0);
		statuses.push(in_shell_status);
		record_pipeline(statuses.data(), static_cast<uint32_t>(statuses.size()), true);
		return in_shell_status;
	}
	if (controlled)
		await_stages(group, {pids.data(), pids.size()}, {ended.data(), ended.size()}, timed,
		             {known.data(), known.size()});
	else if (timed) [[unlikely]]
		await_timed({pids.data(), pids.size()}, {ended.data(), ended.size()});
	if (timed) [[unlikely]]
		report_timed_stages(t, n, in_shell_status >= 0);
	bool plain = true;  // every stage exited
	for (size_t i = 0; i < pids.size(); ++i) {
		int& wait_status = ended[i];
		if (!controlled && !timed)
			(void)reap(pids[i], 0, &wait_status);
		plain = plain && WIFEXITED(wait_status);
		const int status = WIFSTOPPED(wait_status) ? 128 + WSTOPSIG(wait_status)
		                                           : status_from_wait(wait_status);
		statuses.push(status);
		if (status != 0) {
			rightmost_failure = status;
			rightmost_failure_wait = wait_status;
		}
		if (i + 1 == pids.size()) {
			last_status = status;
			last_wait = wait_status;
		}
	}
	// The shell's own stage is the rightmost member. It was no process and has
	// no wait status; with no terminal handed out, the note below has nothing
	// to ask of it anyway.
	if (in_shell_status >= 0) {
		if (_stage_left == stage_left::nothing && _state.opts().on(zsh_opt::opt::lastpipe))
			in_shell_status = last_status;
		last_status = in_shell_status;
		last_wait = 0;
		statuses.push(in_shell_status);
		if (in_shell_status != 0) {
			rightmost_failure = in_shell_status;
			rightmost_failure_wait = 0;
		}
	}
	record_pipeline(statuses.data(), static_cast<uint32_t>(statuses.size()),
	                in_shell_status >= 0 && _state.opts().on(zsh_opt::opt::lastpipe));
	// The option is read AFTER the pipeline ran. Under sh every stage is its own
	// process, so a stage that turns it on cannot change the status of the
	// pipeline it belongs to - pipeline-p.tst's 'pipeline enabling pipefail does
	// not affect itself'. Under lastpipe (#399) the shell's own last stage can,
	// and does, as in zsh: `false | set -o pipefail` is 1 there.
	// ONCE, into a local, because the interrupt note below has to be answered by
	// the same option the status is.
	const bool pipefail = _state.opts().pipefail;

	// THE OTHER TWO THINGS A FOREGROUND WAIT OWES (#158 decisions 2 and 3, #160),
	// in the same order and for the same reasons as the simple-command wait: the
	// terminal comes back per JOB and not per line, and the SIGINT the shell was
	// excluded from by its own handoff is recorded. Without the first, `ls | less;
	// read x` reads from a terminal it is not the foreground group of; without the
	// second, `sleep 5 | cat; echo after` prints `after` after a Ctrl-C, which
	// dash, zsh and bash all refuse to do and which lesh refused to do before the
	// pipeline had a handoff to be excluded by.
	relay.end();
	reclaim_terminal();
	// WHICH MEMBER'S DEATH COUNTS: the one whose status became the PIPELINE's.
	// Under the default rule that is the last member, and under `pipefail` the
	// rightmost that failed - the same composition two lines down, asked of the
	// wait status instead of the derived one.
	//
	// The alternative was "any member died of SIGINT", and it is the wrong answer
	// for a reason worth writing down: it would abandon the line while `$?` said
	// the pipeline SUCCEEDED. `sleep 5 | true` reports 0 whatever happens to
	// `sleep`, and a shell that reported success and then silently dropped the
	// rest of the line would break the contract #159 established for the simple
	// command, where a 130 from an actual kill is exactly what abandons the line
	// and a cooperative exit does not. Keying on the deciding member keeps
	// "abandoned iff `$?` is 128+SIGINT from a kill" true for every job shape.
	//
	// Under `pipefail` with nothing failed, `rightmost_failure_wait` is still 0:
	// WIFSIGNALED(0) is false, so a pipeline that succeeded notes nothing, which
	// is what it should do.
	//
	// Measured on this machine, `trap 'echo T' INT; sleep 5 | cat` with Ctrl-C on
	// a pty: dash fires the trap, zsh fires it, bash does not, and all three
	// report 130 and abandon the rest of the line. That is the same three-shell
	// split #159 resolved for the simple command, so it gets the same answer -
	// ADR-0001's dash floor and #98 decision 3's zsh override compose to "fires",
	// and bash's silence is the divergence #98 declined by name. In `sleep 5 |
	// cat` both members are in the foreground group and both die of SIGINT, so the
	// deciding member is a killed one and the two candidate rules agree there.
	note_interrupt_after_handoff(pipefail ? rightmost_failure_wait : last_wait);
	// `sleep 9 | exit`: the shell leaves after the others, and a Ctrl-C or a
	// Ctrl-Z meanwhile takes the `exit` back (#523). And inside another's last stage
	// a Ctrl-C ends that, whichever process here died of it.
	if (!plain && ((at_prompt && _exit_called) || _stage_job != nullptr) && !hung_up()) [[unlikely]] {
		int key = 0;
		for (size_t i = 0; i < pids.size(); ++i)
			if ((!at_prompt || known[i] == job_phase::running) &&
			    (WIFSTOPPED(ended[i]) || (WIFSIGNALED(ended[i]) && WTERMSIG(ended[i]) == SIGINT)))
				key = ended[i];
		if (_exit_called && key != 0)
			_exit_requested = _exit_called = false;
		note_interrupt_after_handoff(key);
	}
	if (!plain && controlled) [[unlikely]]
		return foreground_job_news(t, n, {pids.data(), pids.size()}, {ended.data(), ended.size()},
		                           pipefail ? rightmost_failure : last_status);
	return pipefail ? rightmost_failure : last_status;
}

// Reads a capture pipe to EOF. Before any wait: waiting first would deadlock the
// moment the output exceeds the pipe buffer, the child blocked writing and the
// shell blocked waiting.
//
// EINTR IS NOT THE END (#237). The child shares the shell's group, so a Ctrl-C
// reaches the shell too, and the interactive host catches SIGINT without
// SA_RESTART - a read that stopped on it would cut the output short of a child
// that caught the interrupt and went on writing.
// --- $pipestatus and $PIPESTATUS (#421) ----------------------------------------

void tree_walking_executor::record_pipeline(int* statuses, uint32_t count, bool last_in_shell) {
	if (last_in_shell && count > 1 && _stage_left != stage_left::status &&
	    _state.statuses_style() == shell_state::status_style::zsh)
		--count;
	_state.record_statuses({statuses, count});
}

void tree_walking_executor::drain_capture(int fd, tl::arena_array<char>& out) {
	char buffer[4096];
	while (!hung_up()) {
		const ssize_t got = read_capture(fd, buffer, sizeof(buffer));
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0 || !capture_takes(out, buffer, static_cast<size_t>(got)))
			break;
	}
}

namespace {

// The body of `$(<file)` (#296): one simple command whose only part is a `<`
// redirection of fd 0 - no word, no assignment, no second redirection. The
// redirection's node, or no_node for any other body. `$(3<f)` and
// `$(<f 2>/dev/null)` are not it, in bash either; zsh reads the second.
node_index lone_input_redirection(const tree& inner) noexcept {
	const node_index root = inner.root();
	if (root == syntax::no_node || inner[root].children_count != 1)
		return syntax::no_node;
	const node& command = inner[inner.child_of(inner[root], 0)];
	if (command.kind != node_kind::simple_command || command.children_count != 1)
		return syntax::no_node;
	const node_index redirect = inner.child_of(command, 0);
	const node& r = inner[redirect];
	if (r.kind != node_kind::redirect || syntax::redirect_operator(inner, r).kind != token_kind::less)
		return syntax::no_node;
	if (r.aux != 0xFFFFFFFFu && r.aux != STDIN_FILENO)
		return syntax::no_node;
	return redirect;
}

// Whether a file test among `test`'s or `['s expanded operands asks about the
// file fd 1 is (#432). In a `$( )` that runs in the shell, fd 1 is the shell's,
// where the forked child had the capture pipe, so `[ -p "$f" ]` with f set to
// /dev/stdout answered for the wrong file. The spelling cannot settle it - a
// relative `stdout` with the cwd in /dev, `//dev/stdout`, `/dev/./fd/1`, a
// symlink to any of them - so the operand is asked where it leads. On macOS
// its realpath is under /dev/fd/ (a stat through fdesc keeps the inode of a
// file but not its device, and gives a pipe an inode of its own); on Linux
// /proc/self/fd/1 resolves to the file itself, or not at all for a pipe, and
// a stat compared with fstat(1) answers. Only an operand a file operator
// reads is asked. A file that is fd 1's under its own name matches too and
// forks for nothing; the answer is the same either way.
bool file_test_reaches_stdout(char* const* argv) noexcept {
	const auto binary = [](std::string_view w) { return w == "-nt" || w == "-ot" || w == "-ef"; };
	const auto file_operator = [&](std::string_view w) {
		return binary(w) || (w.size() == 2 && w[0] == '-' &&
		                     std::string_view{"abcdefgGhkLNOprsSuwx"}.find(w[1]) !=
		                         std::string_view::npos);
	};
	struct stat out {};
	bool have_out = false;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		// The operand after a file operator, or the left one of a binary one.
		if (!file_operator(argv[i - 1]) && (argv[i + 1] == nullptr || !binary(argv[i + 1])))
			continue;
		if (!have_out) {
			if (::fstat(STDOUT_FILENO, &out) != 0)
				return false;
			have_out = true;
		}
		char resolved[PATH_MAX];
		if (::realpath(argv[i], resolved) != nullptr) {
			const std::string_view r{resolved};
			if (r.starts_with("/dev/fd/") || r.starts_with("/proc/"))
				return true;
		}
		struct stat st {};
		if (::stat(argv[i], &st) == 0 && st.st_dev == out.st_dev && st.st_ino == out.st_ino)
			return true;
	}
	return false;
}

// The same for the words of `path` (#502), any of which may be a path, and there
// may be a thousand: one stat each. A regular file or a folder that is not fd 1's
// is told by its inode, which a stat through /dev/fd keeps.
bool path_reaches_stdout(char* const* argv) noexcept {
	struct stat out {};
	if (::fstat(STDOUT_FILENO, &out) != 0)
		return false;
	for (size_t i = 2; argv[i] != nullptr; ++i) {
		struct stat st {};
		if (::stat(argv[i], &st) != 0)
			continue;
		if ((S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) && st.st_ino != out.st_ino)
			continue;
		if (st.st_dev == out.st_dev && st.st_ino == out.st_ino)
			return true;
		char resolved[PATH_MAX];
		if (::realpath(argv[i], resolved) != nullptr &&
		    (std::string_view{resolved}.starts_with("/dev/fd/") ||
		     std::string_view{resolved}.starts_with("/proc/")))
			return true;
	}
	return false;
}

} // namespace

// THE FILE, READ BY THE SHELL (#296). ksh reads `$(<file)` in the parent
// (macro.c:2450-2482), and so do zsh and bash's own child, which is `cat` built
// in. The fd is the open's own, CLOEXEC, and never put anywhere: no fd the
// script can name is displaced, which ksh 93u+m's latest fix had to learn
// inside a virtual subshell. Only when one of fds 0-2 was closed does the open
// land there, and then the read moves to 10 or above and gives it back closed.
//
// Errors are bash's words at bash's and zsh's status: a missing file is
// `f: No such file or directory` and 1 in both. A directory opens and fails to
// read; zsh reports it and answers 1, bash answers 0 in silence, and lesh takes
// zsh's side with its own `d: Is a directory`.
int tree_walking_executor::read_capture_file(const tree& inner, node_index redirect,
                                             tl::arena_array<char>* out) {
	const std::string_view operand =
		inner.text_of_token(inner.token_at(inner[redirect].last_token));
	expander ex = make_expander();
	// `$(< <(cmd))` (#400): the node's expansion, which starts the
	// substitution; it reads from the fd until the scope's end.
	const process_sub_scope process_subs{*this};
	std::string_view expanded;
	if ((inner.token_at(inner[redirect].last_token).flags & syntax::flag_process_sub) != 0 &&
	    inner[redirect].children_count == 1) [[unlikely]] {
		tl::arena_array<std::string_view> fields{_pool, 1};
		(void)ex.expand_word(inner, inner.child_of(inner[redirect], 0), fields);
		if (!fields.empty())
			expanded = fields[0];
	} else {
		expanded = ex.expand_value(operand, value_context::redirection_operand);
	}
	if (expansion_failed(ex))
		return kExpansionError;
	tl::arena_blocks blocks{_pool};
	char* path = blocks.take(expanded.size() + 1, 1);
	std::memcpy(path, expanded.data(), expanded.size());
	path[expanded.size()] = '\0';

	// In the last stage of a pipeline a Ctrl-C is the producers', and ends the wait
	// for a fifo's other end all the same (#523).
	int fd = _stage_job != nullptr ? open_target(path, O_RDONLY | O_CLOEXEC)
	                               : open(path, O_RDONLY | O_CLOEXEC);
	if (fd == kOpenGivenUp) [[unlikely]]
		return 128 + SIGINT;
	if (fd == -1) {
		// In the words a redirection's open says it, as the forked lane does.
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh_errno({}, errno, expanded);
		else
			report("%s: %s", path, std::strerror(errno));
		return 1;
	}
	if (fd <= STDERR_FILENO) {
		const int moved = fcntl(fd, F_DUPFD_CLOEXEC, 10);
		const int error = errno;
		close(fd);
		if (moved == -1) {
			report("%s: %s", path, std::strerror(error));
			return 1;
		}
		fd = moved;
	}
	struct stat st {};
	const ended_by_a_child wakes{has_jobs() && ::fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)};
	int status = 0;
	char buffer[16384];
	// A Ctrl-C at a prompt stops the read where a fork's child would have died
	// of it: `$(</dev/zero)` has no end of its own.
	while (!interrupted_at_the_keyboard() && !hung_up()) {
		const ssize_t got = _stage_job != nullptr ? read_capture(fd, buffer, sizeof buffer)
		                                          : read(fd, buffer, sizeof buffer);
		if (got == 0)
			break;
		if (got < 0) {
			if (errno == EINTR)
				continue;
			report("%s: %s", path, std::strerror(errno));
			status = 1;
			break;
		}
		if (out != nullptr) {
			if (!capture_takes(*out, buffer, static_cast<size_t>(got)))
				break;
			continue;
		}
		for (ssize_t done = 0; done < got;) {
			const ssize_t put = write(STDOUT_FILENO, buffer + done, static_cast<size_t>(got - done));
			if (put < 0 && errno == EINTR)
				continue;
			if (put <= 0)
				break;
			done += put;
		}
	}
	close(fd);
	return status;
}

bool tree_walking_executor::capture_without_fork(const tree& inner, tl::arena_array<char>& out) {
	// LESH_SPAWN=fork is the bisect switch for every lane that skips a fork.
	if (!_state.spawns_without_fork())
		return false;
	// A subshell keeps zsh's ZERR trap, and a body that fails runs it there:
	// `x=$(false)` captures what the trap printed.
	if (_state.signals().disposition_of(kZerrTrap) == disposition::handler) [[unlikely]]
		return false;
	// `$(<file)` (#296), when expanding its operand leaves nothing behind. Any
	// other operand is the forked child's to expand, and the child reads too.
	if (const node_index redirect = lone_input_redirection(inner); redirect != syntax::no_node) {
		const std::string_view operand =
			inner.text_of_token(inner.token_at(inner[redirect].last_token));
		if ((inner.token_at(inner[redirect].last_token).flags & syntax::flag_process_sub) != 0 ||
		    !expands_without_effects(operand, _state.opts().error_on_unset) ||
		    may_glob_target(operand))
			return false;
		const origin_guard origin{_state};
		_state.set_command_origin(inner, inner.span_of(inner[redirect]).offset);
		++_captured_in_process;
		_state.set_last_status(read_capture_file(inner, redirect, &out));
		++_substitutions;
		return true;
	}
	if (_state.counts_subshells()) [[unlikely]]
		return false;
	// zsh's DEBUG trap runs before the body's command in the subshell (#428),
	// where `$(<file)` above runs no command.
	if ((_state.signals().debug_trap() & signal_state::kDebugSubshell) != 0) [[unlikely]]
		return false;
	// ONE SIMPLE COMMAND and nothing else: a program of one child, which the
	// parser leaves unwrapped when it is neither a pipeline nor an and-or list.
	// `! cmd`, `cmd &`, a compound command and a second command all fork.
	const node_index root = inner.root();
	if (root == syntax::no_node || inner[root].children_count != 1)
		return false;
	const node_index command = inner.child_of(inner[root], 0);
	const node& self = inner[command];
	// A PIPELINE of externals and pure builtins (never-fork phase 1): its last
	// stage writes into `out`, and no subshell is made around it.
	//
	// Its stages' parent is this shell, where the forked body's were a subshell
	// whose traps were reset (#438): a signal a stage sends `$PPID` is held in
	// a spawn_signal_window, as pipeline_in_layer holds it (#434), and one that
	// killed the subshell is the substitution's status, 128+signo, with what
	// was captured kept. A trap keeps the subshell (#463).
	if (self.kind == node_kind::pipeline) {
		if (_state.signals_need_a_subshell()) [[unlikely]]
			return false;
		const origin_guard origin{_state};
		_state.set_command_origin(inner, inner.span_of(self).offset);
		int ended_by = 0;
		int status = run_pipeline_without_fork(inner, command, &out,
		                                       _state.signals_a_subshell_resets(), &ended_by);
		if (status == kLaneRefused)
			return false;
		if (ended_by != 0) [[unlikely]]
			status = 128 + ended_by;
		_state.set_last_status(status);
		++_substitutions;
		return true;
	}
	if (self.kind != node_kind::simple_command || self.children_count == 0)
		return false;
	// `set -x` traces through PS4, which may expand anything, and `set -n` runs
	// nothing; both stay the subshell's to do.
	if (_state.opts().trace || (_state.opts().no_exec && !_state.interactive()))
		return false;

	// Every word and assignment must expand to the same thing here and leave
	// nothing behind. An extended assignment is refused by kind; a redirection's
	// operand and a here-document's body by redirections_fit_spawn below.
	const bool nounset = _state.opts().error_on_unset;
	bool redirected = false;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& child = inner[inner.child_of(self, i)];
		switch (child.kind) {
			case node_kind::word:
			case node_kind::assignment:
				// A process substitution is a child of the subshell's (#400).
				if ((inner.token_at(child.first_token).flags & syntax::flag_process_sub) != 0 ||
				    !expands_without_effects(inner.text_of(child), nounset) ||
				    may_fail_to_match(inner.text_of(child)))
					return false;
				break;
			case node_kind::redirect:
			case node_kind::here_doc:
				redirected = true;
				break;
			default:
				return false;
		}
	}

	tl::arena_blocks blocks{_pool};
	tl::arena_array<char*> argv{_pool, 8};
	const operand_scope operands_of_this_command{_state, argv};
	tl::arena_array<std::string_view> assignments{_pool, 4};
	_expansion_error = false;
	// Nothing above can fail to expand, so this has nothing to report and no
	// reason to stop the shell. A body that expands to no command name is the
	// subshell's: `$(x=1)` assigns there.
	if (!build_argv(inner, command, argv, blocks, &assignments) || _expansion_error ||
	    argv.empty() || argv[0] == nullptr)
		return false;
	const char* name = argv[0];
	// A function. An alias was substituted by the parse, from the same table
	// the subshell would have read. And zsh's `-`, which the subshell takes off.
	if (_state.has_function(name) || (name[0] == '-' && name[1] == '\0' && reads_modifiers()))
		return false;
	// A builtin from the short list that reads the shell and writes nothing to
	// it, with no prefix and no redirection, runs right here; every other one -
	// `command`, `cd`, `exec` among them - is the subshell's.
	if (classify_builtin(_state, name) != builtin_kind::none) {
		if (!redirected && assignments.empty() && builtin_fits_capture(argv.data())) {
			const origin_guard origin{_state};
			_state.set_command_origin(inner, inner.span_of(self).offset);
			capture_in_process(argv.data(), out);
			return true;
		}
		if (!extension_declines(_state, argv.data(), {assignments.data(), assignments.size()}))
			return false;
	}
	// A readonly prefix is an assignment error, which the subshell reports.
	for (const auto& a : assignments) {
		const size_t eq = a.find('=');
		if (eq == std::string_view::npos || _state.is_readonly(a.substr(0, eq)))
			return false;
	}
	if (redirected && !redirections_fit_spawn(inner, command))
		return false;

	// Diagnostics are positioned where the subshell's were: in the body, which
	// it parsed again and ran from its own first line.
	const origin_guard origin{_state};
	_state.set_command_origin(inner, inner.span_of(self).offset);
	return capture_by_spawn(argv, assignments, blocks, inner, command, out);
}

namespace {

// Whether printf's operands may be evaluated here and change nothing. A
// numeric conversion evaluates its operand in zsh's reading, so `printf %d
// 'y=5'` assigns and `printf %d 'f()'` calls a math function (#444), and a
// name whose value is not a number is an expression of its own. Any operand of
// a numeric format is asked, whichever conversion takes it.
bool printf_evaluates_nothing(const shell_state& state, char* const* argv) {
	if (!state.opts().on(zsh_opt::opt::zsharithmetic) || argv[1] == nullptr)
		return true;
	bool numeric = false;
	for (const char* p = argv[1]; *p != '\0' && !numeric; ++p) {
		if (*p != '%')
			continue;
		p += 1 + std::strspn(p + 1, "-+ #0123456789.'");
		if (*p == '\0')
			break;
		numeric = std::strchr("sbqn%", *p) == nullptr;
	}
	for (size_t i = 2; numeric && argv[i] != nullptr; ++i) {
		const std::string_view operand{argv[i]};
		if (operand.find_first_not_of("0123456789.+-") == std::string_view::npos &&
		    operand.find("++") == std::string_view::npos &&
		    operand.find("--") == std::string_view::npos)
			continue;
		std::string_view value;
		if (!shell_name::is_run(operand))
			return false;
		if (state.lookup(operand, value) &&
		    value.find_first_not_of("0123456789.") != std::string_view::npos)
			return false;
	}
	return true;
}

} // namespace

// Whether `print` leaves nothing behind: `-v` assigns, `-s` and `-S` write the
// history, `-z` the editor's buffer, and `-f`'s numbers are arithmetic. An operand
// that looks like one of them costs the fork and nothing else.
static bool print_only_writes(char* const* argv) noexcept {
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		if (argv[i][0] != '-') [[likely]]
			continue;
		const std::string_view letters{argv[i] + 1};
		if (letters.empty() || letters == "-")
			break;
		if (letters.find_first_of("vsSzf") != std::string_view::npos)
			return false;
	}
	return true;
}

// The builtins a `$( )` may run in the shell itself (#291): each reads the
// shell's state and changes none of it, and writes its output through
// output_sink. What the subshell would have seen differently is refused per
// operand: `printf -v` assigns, and `test -t 1` and a test of `/dev/stdout`
// ask about fd 1, which in the subshell was the pipe. A relative name under
// /dev or /proc could reach the same files, so there `test` forks too.
bool tree_walking_executor::builtin_fits_capture(char* const* argv) const {
	const std::string_view name{argv[0]};
	if (name == "print")
		return print_only_writes(argv);
	if (name == "echo" || name == "pwd" || name == "true" ||
	    name == "false" || name == ":")
		return true;
	if (name == "printf")
		return argv[1] == nullptr || (argv[1][0] != '-' && printf_evaluates_nothing(_state, argv));
	if (name == "path") {  // #502: not what assigns or reads standard input
		const path_effect effect = path_effect_of(argv);
		return effect == path_effect::none ||
		       (effect == path_effect::asks_files && !path_reaches_stdout(argv));
	}
	if (name != "test" && name != "[")
		return false;
	std::string_view pwd;
	if (_state.lookup("PWD", pwd) && (pwd.starts_with("/dev") || pwd.starts_with("/proc")))
		return false;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view operand{argv[i]};
		if (operand == "-t" || operand.find("/dev/") != std::string_view::npos ||
		    operand.find("/proc/") != std::string_view::npos)
			return false;
	}
	return !file_test_reaches_stdout(argv);
}

// THE SUBSHELL, SKIPPED ENTIRELY (#291). The builtin writes into a string this
// executor keeps, so a warm substitution allocates nothing for its output, and
// its status and diagnostics are the ones the subshell would have exited with
// and written: the same function runs, and stderr is the same fd.
void tree_walking_executor::capture_in_process(char** argv, tl::arena_array<char>& out) {
	++_captured_in_process;
	_capture_text.clear();
	// A layered `$( )` around this one has a sink of its own (#331 phase 3).
	tl::string* const outer = _state.captured_output();
	_state.set_captured_output(&_capture_text);
	builtin_result result{};
	if (!try_run_builtin(_state, argv, result, false)) {
		report("%s: not implemented", argv[0]);
		result.status = 127;
	}
	_state.set_captured_output(outer);
	take_text(_capture_text, out);
	_state.set_last_status(result.status);
	++_substitutions;
}

// THE SUBSHELL'S FORK, SKIPPED (#291). The command is spawned by the shell with
// the capture pipe on its fd 1, exactly as `spawn_without_fork` spawns any
// command, and nothing of the subshell is left to make: its signal resets are
// the spawn's attributes (see command_defaults - the handlers a subshell resets
// are reset by exec anyway, and the ignores it keeps are kept), its process
// group is the shell's own (#237), and its stdin and stderr are the shell's.
bool tree_walking_executor::capture_by_spawn(tl::arena_array<char*>& argv,
                                             const tl::arena_array<std::string_view>& assignments,
                                             tl::arena_blocks& blocks, const tree& inner,
                                             node_index command, tl::arena_array<char>& out) {
	// autocd and command_not_found_handler, for a name the search does not
	// find or a pathname naming a directory, are the layer's to run (#437),
	// which takes this body next. The words had no effects to repeat.
	const char* found = nullptr;
	if (search_runs_shell_code(false)) [[unlikely]] {
		if (!search_finds(argv[0], assignments, found))
			return false;
		struct stat info{};
		if (found == nullptr && _state.opts().on(zsh_opt::opt::autocd) && argv[1] == nullptr &&
		    ::stat(argv[0], &info) == 0 && S_ISDIR(info.st_mode))
			return false;
	}
	tl::arena_array<std::string_view> expanded{_pool, 4};
	if (!expand_prefix(assignments, expanded, blocks))
		return false;
	int pipe_fds[2];
	if (pipe(pipe_fds) == -1)
		return false;
	// Neither end reaches the command but as its fd 1, which is what the forked
	// substitution's two closes made sure of.
	(void)fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
	(void)fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);
	std::fflush(nullptr);
	// The search is paid once, in the shell, from the lane's private cache (#425),
	// which `hash` never lists: the subshell remembered into its own copy, and
	// the parent's table must not list a name only a `$( )` ran.
	exec_plan plan = plan_exec(argv[0], &expanded, false);
	if (plan.remembered == nullptr && found != nullptr)
		plan.remembered = found;
	if (plan.remembered == nullptr && std::strchr(argv[0], '/') == nullptr &&
	    !assigns_path(expanded))
		plan.remembered = _state.lane_command(argv[0], plan.path);
	const spawned child = spawn_without_fork(
		argv, {.output_fd = pipe_fds[1], .in_shells_group = true}, plan, inner, command);
	join_capture(child.pid);
	close(pipe_fds[1]);
	pass_missed_interrupt(&child.pid, 1);
	// Drained even when nothing ran: `$(nosuch 2>&1)` put its diagnostic here.
	drain_capture(pipe_fds[0], out);
	close(pipe_fds[0]);
	end_writers(_state.signals(), &child.pid, 1);

	// 127, 126 or a redirection's 2 when nothing ran, reported already.
	int status = child.status;
	if (child.pid > 0) {
		// No WUNTRACED, for the reason the forked substitution gives. The
		// subshell's own wait had it, but a stopped command still holds the pipe
		// open, so the drain above never returned to see that stop in either lane.
		int wait_status = 0;
		(void)reap(child.pid, 0, &wait_status);
		await_reaped_sigchld();
		status = status_from_wait(wait_status);
	}
	_state.set_last_status(status);
	++_substitutions;
	return true;
}

// --- the layered `$( )` (#331 phases 3 and 4) -------------------------------

namespace {

// THE FIRST COMMAND THE BODY RUNS, when the text says it is a process: an
// external command named literally or a pipeline of several stages (both
// `command`), or a job (`job`). A layer would fork out at once at a job
// (#331 phase 4) and save nothing over the forked lane, so such a body keeps
// that lane; a command is spawned from the layer (phase 5) unless spawning is
// off. Anything else - a builtin, a function, a compound command, a word that
// is not literal - starts in the layer and forks only if and where it must.
enum class first_process : uint8_t { none, command, job };

first_process starts_with_a_process(const shell_state& state, const tree& t) noexcept {
	node_index n = t.root();
	while (n != syntax::no_node) {
		const node& self = t[n];
		switch (self.kind) {
			case node_kind::program:
			case node_kind::compound_list:
			case node_kind::and_or:
			case node_kind::negation:
				if (self.children_count == 0)
					return first_process::none;
				n = t.child_of(self, 0);
				continue;
			case node_kind::pipeline:
				if (self.children_count != 1)
					return first_process::command;
				n = t.child_of(self, 0);
				continue;
			case node_kind::async_list:
			case node_kind::coproc:
				return first_process::job;
			case node_kind::simple_command: {
				if ((self.aux & syntax::kSimpleNoglob) != 0)
					return first_process::none;
				for (uint32_t i = 0; i < self.children_count; ++i) {
					const node& child = t[t.child_of(self, i)];
					if (child.kind != node_kind::word)
						continue;
					if ((t.token_at(child.first_token).flags & syntax::flag_literal) == 0)
						return first_process::none;
					const std::string_view name = t.text_of(child);
					return name.find_first_of("\"'\\") == std::string_view::npos &&
					       !state.has_function(name) &&
					       classify_builtin(state, name) == builtin_kind::none
					           ? first_process::command
					           : first_process::none;
				}
				return first_process::none;
			}
			default:
				return first_process::none;
		}
	}
	return first_process::none;
}

} // namespace

// WHAT A `$( )` BODY NEEDS TO START IN A LAYER (#331 phase 4). Phase 3 decided
// the whole body up front, from its text, and took only bodies that could never
// need a process. With the lazy fork that question moved to run time, where it
// is exact: every command the body reaches - in its own text, a function, an
// `eval`, a dot script, a trap action - is asked as it runs (builtin_fits_layer,
// the external and pipeline paths, the redirections, `[[ -t 1 ]]`, the
// note_unscoped sites), and the first one that cannot run in the layer is where
// the body forks. A nested `$( )` decides for itself, and may fork its own
// child from inside this layer. So the text only has to parse, run something,
// and not start with a job (starts_with_a_process).
//
// A body that starts with an external command or a pipeline starts in the
// layer too since phase 5, which spawns it from there (spawn_in_layer) and goes
// on: `$(ls; echo done)`. A body that is nothing BUT one of those reaches
// this only when the lanes in front of the layer (capture_without_fork, #291
// and never-fork phase 1) refused it - for a word with an effect, which the
// layer keeps, or for what the spawn lane cannot carry, where the layer forks
// at once for about what the forked lane costs. Under LESH_SPAWN=fork the
// layer would fork at once for either, so both keep phase 4's refusal. So
// does a trap on a signal, where spawn_in_layer refuses too (#463).
bool tree_walking_executor::body_fits_layer(const tree& t, std::string_view code) const {
	(void)code;
	if (t.root() == syntax::no_node || t.has_errors() || t.holds_no_command())
		return false;
	// `$(<file)` is the file's contents (#296), which the forked lane reads;
	// as a command in a layer it would read nothing.
	if (lone_input_redirection(t) != syntax::no_node)
		return false;
	switch (starts_with_a_process(_state, t)) {
		case first_process::none:
			return true;
		case first_process::command:
			return _state.spawns_without_fork() && !_state.signals_need_a_subshell();
		case first_process::job:
			return false;
	}
	return false;
}

// THE SUBSHELL'S FORK, SKIPPED (#331 phase 3). The body runs here, in a layer
// of the state (shell_state::enter_layer) whose boundary is the forked child's
// `_exit`: what it assigns, defines, `cd`s or sets comes back as it was, an
// `exit`, errexit or `return` inside stops at the boundary with the status a
// child would have exited with, and the EXIT trap the body set runs there.
// Its standard output goes into a string through output_sink, as the #291
// lane's builtin's does, so the shell never writes its own pipe and nothing
// blocks at 64 KiB. Its stderr and stdin are the shell's, as the child's were.
//
// A keyboard interrupt reached the child as well as the shell, and killed the
// child: run_pending_traps ends the layered body with 130 the same way and
// leaves the signal pending for the shell itself, so what the shell does next
// - the INT trap, or abandoning the line at a prompt - is what it did when it
// reaped a child killed by SIGINT.
//
// What the layer cannot carry forks the body there and then (#331 phase 4,
// fork_out_of_layer): the child finishes it, and its output and status are the
// substitution's, after whatever the body printed before the fork.
bool tree_walking_executor::capture_in_layer(const tree& inner, std::string_view code,
                                             tl::arena_array<char>& out) {
	if (!_state.subshells_in_layer() || _state.counts_subshells())
		return false;
	// zsh's ZERR and DEBUG traps run in a subshell, and their actions could
	// run anything.
	if (_state.signals().disposition_of(kZerrTrap) == disposition::handler ||
	    (_state.signals().debug_trap() & signal_state::kDebugSubshell) != 0) [[unlikely]]
		return false;
	// `set -x` traces through PS4, which may expand anything; `set -n` runs
	// nothing, and the child said so with status 0.
	if (_state.opts().trace || (_state.opts().no_exec && !_state.interactive()))
		return false;
	if (!body_fits_layer(inner, code))
		return false;
	layer_entry entry;
	if (!enter_layer(entry))
		return false;
	tl::string own;
	tl::string& text = _capture_layers == 0 ? _layer_text : own;
	text.clear();
	// The layer's frame saved the sink in force; leave_layer puts it back.
	_state.set_captured_output(&text);
	if (_state.opts().exit_on_error)
		clear_inherited_errexit();
	entry.lazy = true;
	entry.sink = &text;
	++_capture_layers;
	++_captured_in_layer;
	// The body's last command may replace a lazy fork's child (#289's claim,
	// as the forked lane makes it); the claim this shell had is put back.
	const uint64_t claimed_tree = _last_tree;
	const node_index claimed_node = _last_node;
	const bool claimed_shells = _claim_is_shells;
	int status = 0;
	{
		const origin_guard origin{_state};
		// ONE COMPLETE COMMAND AT A TIME when there are several lines, as the
		// forked lane reads them: an alias the body defines on one line is in
		// effect on the next (capture's input-p.tst note). One line is one
		// complete command, and its tree is already here.
		if (code.find('\n') == std::string_view::npos) {
			claim_last_command(inner, inner.root());
			status = run_parsed(inner, source_kind::nested);
		} else {
			status = run_source(code, /*echo_as_read=*/false, {}, /*claim_last=*/true);
		}
	}
	_last_tree = claimed_tree;
	_last_node = claimed_node;
	_claim_is_shells = claimed_shells;
	(void)leave_layer(entry, status);
	if (!_pending_captures.empty()) [[unlikely]]
		drain_pending_captures(&text);
	--_capture_layers;
	take_text(text, out);
	++_substitutions;
	return true;
}

namespace {

// One read of a pipe poll said is ready: false at its end.
bool read_once(int fd, tl::string& sink) noexcept {
	char buffer[4096];
	const ssize_t got = ::read(fd, buffer, sizeof(buffer));
	if (got < 0)
		return errno == EINTR || errno == EAGAIN;
	return got != 0 && capture_takes(sink, buffer, static_cast<size_t>(got));
}

// What the command wrote before it exited is in the pipe by then: taken now,
// without waiting for anyone else's.
drain_end after_exit(int fd, tl::string& sink) noexcept {
	pollfd p{fd, POLLIN, 0};
	for (;;) {
		const int ready = ::poll(&p, 1, 0);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready <= 0)
			return drain_end::held;
		if (!read_once(fd, sink))
			return drain_end::exited;
	}
}

} // namespace

// EINTR is not the end, as in drain_capture.
void tree_walking_executor::read_to_end(int fd, tl::string& sink) noexcept {
	char buffer[4096];
	while (!hung_up()) {
		const ssize_t got = read_capture(fd, buffer, sizeof(buffer));
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0 || !capture_takes(sink, buffer, static_cast<size_t>(got)))
			return;
	}
}

// READS THE CAPTURE WHILE THE COMMAND RUNS, AND STOPS AT ITS EXIT (#331 phase
// 5). The forked body waited for the command, not for its pipe: `$(sh -c
// '(sleep 1; echo late) &'; echo now)` gave `now` first, its child's wait
// returning while the job still held the pipe. A read to the end would wait
// for the job, so the command's exit is watched beside the pipe - kqueue's
// NOTE_EXIT on Darwin, where kqueue is already among the imports; elsewhere a
// poll that looks at the child, without reaping it, at a backing-off
// interval.
drain_end tree_walking_executor::read_while_running(int fd, pid_t pid, tl::string& sink) noexcept {
#if defined(__APPLE__)
	const int kq = ::kqueue();
	if (kq >= 0) {
		struct kevent64_s change{};
		EV_SET64(&change, static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD, 0, 0, 0, 0, 0);
		bool watched = ::kevent64(kq, &change, 1, nullptr, 0, 0, nullptr) == 0;
		EV_SET64(&change, static_cast<uint64_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT,
		         0, 0, 0, 0);
		if (watched && ::kevent64(kq, &change, 1, nullptr, 0, 0, nullptr) != 0) {
			// ESRCH: it has exited already.
			const bool gone = errno == ESRCH;
			::close(kq);
			if (gone)
				return after_exit(fd, sink);
			read_to_end(fd, sink);
			return drain_end::eof;
		}
		while (watched) {
			struct kevent64_s events[2];
			if (g_stage_news != 0) [[unlikely]]
				look_while_waiting();
			interruptible_wait wait{kq};
			if (hung_up())
				break;
			if (g_stage_news != 0) [[unlikely]]
				continue;
			const int got = ::kevent64(kq, nullptr, 0, events, 2, 0, nullptr);
			if (got < 0) {
				if (errno == EINTR || wait.cut())
					continue;
				break;
			}
			wait.finish();
			bool exited = false;
			for (int i = 0; i < got; ++i) {
				if (events[i].filter == EVFILT_PROC) {
					exited = true;
				} else if (!read_once(fd, sink)) {
					::close(kq);
					return drain_end::eof;
				}
			}
			if (exited) {
				::close(kq);
				return after_exit(fd, sink);
			}
		}
		::close(kq);
	}
	read_to_end(fd, sink);
	return drain_end::eof;
#else
	pollfd p{fd, POLLIN, 0};
	int timeout = 1;
	while (!hung_up()) {
		if (g_stage_news != 0) [[unlikely]]
			look_while_waiting();
		const int ready = ::poll(&p, 1, timeout);
		if (ready > 0) {
			if (!read_once(fd, sink))
				return drain_end::eof;
			timeout = 1;
			continue;
		}
		siginfo_t info{};
		if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
		    info.si_pid == pid)
			return after_exit(fd, sink);
		timeout = timeout < 64 ? timeout * 2 : 64;
	}
	return drain_end::eof;
#endif
}

// SHELL CODE THE COMMAND SEARCH MAY RUN (#437): zsh's command_not_found_handler
// and, for a simple command, autocd (`stages` leaves it out: lesh's forked
// pipeline stage does not autocd). Either runs in the forked subshell, so a lane
// that spawns from the shell asks search_finds first while one is in force.
bool tree_walking_executor::search_runs_shell_code(bool stages) const {
	return (!stages && _state.opts().on(zsh_opt::opt::autocd)) ||
	       _state.not_found_handler() != nullptr;
}

// WHETHER THE SEARCH FINDS `name` (#437). Both pieces of shell code act only
// when it does not: zsh runs `ls` from $PATH with a directory `ls` here, cds
// only to a name it found no command for, and calls the handler only for a
// name no search found, never for a pathname. So a name found spawns; any
// other name when it is on the search path, from the visible table or the
// lane's own (#425), and `found` is the file. A prefix that assigns PATH is
// searched by the child under its own value: not found. Read from the words
// before expansion: a name is literal, so `PATH=$x` shows.
bool tree_walking_executor::search_finds(const char* name,
                                         const tl::arena_array<std::string_view>& prefix,
                                         const char*& found) {
	found = nullptr;
	if (std::strchr(name, '/') != nullptr)
		return true;
	for (const std::string_view a : prefix)
		if (a.starts_with("PATH=") || a.starts_with("PATH+="))
			return false;
	const std::string_view path = _state.search_path();
	found = _state.commands().find(name, path);
	if (found == nullptr)
		found = _state.lane_command(name, path);
	return found != nullptr;
}

// AN EXTERNAL COMMAND FROM THE LAYER (#331 phase 5). Phase 4 forked the whole
// body here so the command could have a process with the capture on its fd 1;
// the command alone gets one now, spawned as the spawn lane spawns any command
// (spawn_without_fork), and the body goes on in the layer with its status.
//
// What the forked body's command saw, it sees:
//   - fd 1: the layer's sink becomes a pipe for the command's lifetime, read to
//     its end into the same string before the body goes on, so what the body
//     printed before the command comes first and what it prints after comes
//     after - the order the forked body's one pipe kept. While the command's
//     fds are set up the sink stands aside, because fd 1 IS the capture then:
//     `2>&1` and `>/dev/stdout` name the pipe, as in the forked body. With no
//     sink in force, a redirection around the command already put fd 1 where
//     it goes.
//   - the environment: the block is built from the table, which in a layer
//     holds the layer's values (`a=1; export a; env`); its cache is keyed on
//     the export generation, which leaving the layer moves again.
//   - the directory: a `cd` in the layer is the process's own (fchdir'd back
//     at the boundary), so the command starts where the body is.
//   - signals and group: the spawn lane's attributes, in the shell's group, as
//     a forked `$( )` stays (#237); the layer has no terminal to hand over.
//   - the search: the lane's private cache keyed on PATH's value (#425), so a
//     PATH the body changed searches its own value and `hash` lists nothing.
//
//   - its parent: this shell, where the forked body's command had a subshell
//     whose traps were reset and whose interactive defaults were dropped. So
//     while it runs, the signals that subshell would have answered differently
//     are held in a spawn_signal_window (#434): one the command, or something
//     it started, sends this shell (`kill -s INT $PPID`) ends the body with
//     128+signo, as the dying subshell did. Any other sender gets this
//     shell's own answer, as before.
//
// zsh's autocd and command_not_found_handler run in the layer (#437): autocd's
// `cd` before this is reached (run_simple_command), the handler here for a
// name the search does not find (command_not_found_in_layer).
//
// Refused, and the body forks as in phase 4: LESH_SPAWN=fork, a process
// substitution, redirections the spawn lane keeps on the fork
// (redirections_fit_spawn), and a trap on a signal
// (shell_state::signals_need_a_subshell, #463), except for the last command.
int tree_walking_executor::spawn_in_layer(tl::arena_array<char*>& argv,
                                          const tl::arena_array<std::string_view>& assignments,
                                          tl::arena_blocks& blocks, const command_prefix& cmd,
                                          const tree& t, node_index n) {
	if (!_state.spawns_without_fork() || !_process_subs.empty() || t.has_process_subs())
		return kLaneRefused;
	// The body's last command, which the forked body exec'd in place (#306): the
	// shell was that command's parent there too, and answered its signals as
	// it answers them here - the trap runs, as in dash and zsh - and a SIGINT
	// is not the keyboard's that killed a subshell (run_pending_traps).
	const bool in_childs_place = may_replace_child(t, n);
	// Any other under a trap: `kill -s TERM $PPID` must find a real subshell.
	if (!in_childs_place && _state.signals_need_a_subshell()) [[unlikely]]
		return kLaneRefused;
	if (has_redirections(t, n) && !redirections_fit_spawn(t, n))
		return kLaneRefused;
	// A name the search does not find, with zsh's handler defined (#437): the
	// handler runs here, in a layer of its own (the forked command's child
	// ran it, so what it changes ends with it), and may spawn or fork for what
	// it runs. autocd had its turn before this (run_simple_command). Asked
	// before the prefix is expanded, which the fork would expand again.
	const char* found = nullptr;
	if (const shell_state::function_definition* handler =
	        _state.not_found_handler();
	    handler != nullptr && !search_finds(argv[0], assignments, found)) [[unlikely]]
		return command_not_found_in_layer(*handler, argv, assignments, cmd, t, n);
	tl::arena_array<std::string_view> expanded{_pool, 4};
	if (!expand_prefix(assignments, expanded, blocks))
		return kExpansionError;
	exec_plan plan = plan_exec(argv[0], &expanded, cmd.standard_path);
	if (plan.remembered == nullptr && found != nullptr)
		plan.remembered = found;
	if (!cmd.standard_path && plan.remembered == nullptr && std::strchr(argv[0], '/') == nullptr &&
	    !assigns_path(expanded))
		plan.remembered = _state.lane_command(argv[0], plan.path);

	tl::string* const sink = _state.captured_output();
	int ends[2] = {-1, -1};
	if (sink != nullptr) {
		if (!pipe_cloexec(ends)) {
			report("pipe: %s", std::strerror(errno));
			return 1;
		}
		// At 10 or above, as the lazy fork's: a closed fd 1 must not be where
		// the read end lands, and the command's own `3>&-` must not reach them.
		for (int& fd : ends) {
			const int high = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
			if (high >= 0) {
				::close(fd);
				fd = high;
			}
		}
	}
	++_spawned_in_layer;
	flush_command_streams();
	std::fflush(nullptr);
	_state.set_captured_output(nullptr);
	// Open before the command exists, closed once it is reaped.
	_last_command_spawned = in_childs_place;
	spawn_signal_window window{in_childs_place ? 0 : _state.signals_a_subshell_resets()};
	const spawned child = spawn_without_fork(
		argv, {.output_fd = sink != nullptr ? ends[1] : STDOUT_FILENO, .in_shells_group = true},
		plan, t, n);
	_state.set_captured_output(sink);
	join_capture(child.pid);
	pass_missed_interrupt(&child.pid, 1);
	if (sink != nullptr) {
		::close(ends[1]);
		// Drained even when nothing ran: `nosuch 2>&1` put its diagnostic here.
		if (child.pid > 0 &&
		    read_while_running(ends[0], child.pid, *sink) == drain_end::held) {
			// The command is gone and something it started still holds the
			// pipe: the rest is read when the `$( )` ends, as a forked body's
			// jobs' output was, and the body goes on now, as the forked body
			// did once its wait returned.
			_pending_captures.push_back({ends[0], sink});
		} else {
			if (!tl::memory_limit::passed()) [[likely]]
				read_to_end(ends[0], *sink);
			::close(ends[0]);
			end_writers(_state.signals(), &child.pid, 1);
		}
	}
	// 1 when it could not start, and 127, 126 or a redirection's 2 when
	// nothing ran, reported already.
	int status = child.pid == -1 ? 1 : child.status;
	uint64_t died_of = 0;
	if (child.pid > 0) {
		// No WUNTRACED, for the reason capture_by_spawn gives.
		int wait_status = 0;
		(void)reap(child.pid, 0, &wait_status);
		died_of = death_bit(wait_status);
		status = status_from_wait(wait_status);
	}
	int ended_by = 0;
	if (window.open()) [[unlikely]] {
		const pid_t children[1] = {child.pid};
		ended_by = window.close(children, 1, _state.signals(), died_of);
	}
	if (child.pid > 0)
		await_reaped_sigchld();
	if (ended_by != 0) [[unlikely]]
		return end_layer_by_signal(ended_by);
	return status;
}

// ZSH'S command_not_found_handler, IN THE LAYER (#437). The fork lane runs it in
// the command's child, after the exec found nothing, with the command's words
// and the child's status; here it runs in a layer as a `( )` does in a layered
// body (run_subshell_in_layer), so a variable it sets or an `exit` it calls ends
// with it. What the child had around the call and the layer cannot lay over a
// function - a prefix's environment, the command's redirections, `command -p`'s
// search, a prefix PATH - and the layer's depth cap keep the fork.
int tree_walking_executor::command_not_found_in_layer(
	const shell_state::function_definition& handler, tl::arena_array<char*>& argv,
	const tl::arena_array<std::string_view>& assignments, const command_prefix& cmd,
	const tree& t, node_index n) {
	if (!assignments.empty() || cmd.standard_path || has_redirections(t, n))
		return kLaneRefused;
	layer_entry entry;
	if (!enter_layer(entry))
		return kLaneRefused;
	entry.lazy = true;
	entry.sink = _state.captured_output();
	return leave_layer(entry, call_not_found_handler(handler, argv));
}

// A PIPELINE FROM THE LAYER (#331 phase 5): the pipeline lane (never-fork
// phase 1) with the layer's sink as the last stage's capture, its bytes
// appended after what the body printed. Refused - and the body forks - for
// whatever that lane refuses, and when a redirection around it took the sink
// aside (fd 1 is then a file, the forked body's case, kept there), or
// under a trap, as spawn_in_layer. A signal a stage sends
// this shell is answered as spawn_in_layer answers its command's (#434).
//
// With no `$( )` open at all - a layered `( )` (#331 phase 6) - there is no
// sink: the last stage writes the shell's own fd 1, as at top level.
int tree_walking_executor::pipeline_in_layer(const tree& t, node_index n) {
	tl::string* const sink = _state.captured_output();
	if ((sink == nullptr && _capture_layers != 0) || _state.signals_need_a_subshell())
		return kLaneRefused;
	tl::arena_array<char> out{_pool, 256};
	int ended_by = 0;
	// A last stage the shell runs writes to the sink itself.
	const node_index last = t.child_of(t[n], t[n].children_count - 1);
	const bool collects = sink != nullptr && last_stage_place(t, last) == stage_place::process;
	const int status = run_pipeline_without_fork(t, n, collects ? &out : nullptr,
	                                             _state.signals_a_subshell_resets(), &ended_by);
	if (status == kLaneRefused)
		return status;
	++_spawned_in_layer;
	if (collects)
		sink->append(std::string_view{out.data(), out.size()});
	if (ended_by != 0) [[unlikely]]
		return end_layer_by_signal(ended_by);
	return status;
}

// A SIGNAL THAT KILLED THE MISSING SUBSHELL (#434): the body ends here with
// 128+signo, through the boundary that stops an `exit` (leave_layer), as phase
// 3's SIGINT containment ends it. Nothing is left pending - the shell itself
// was never meant to get the signal - unless it was the whole group's, whose
// copy for the shell the window re-delivered (#445).
int tree_walking_executor::end_layer_by_signal(int signo) {
	_exit_requested = true;
	_state.set_last_status(128 + signo);
	return 128 + signo;
}

int tree_walking_executor::run_subshell_in_layer(const tree& t, node_index n) {
	layer_entry entry;
	// Past the depth cap the `$( )` around it forks out of its layer, and the
	// `( )` is then an ordinary one in that child (#331 phase 4).
	if (!enter_layer(entry)) [[unlikely]] {
		if (fork_out_of_layer(shell_state::unscoped::process))
			return 0;
		// The child of that fork has no layer left, and the `( )` is an
		// ordinary one there; a layer nobody can fork out of forks the `( )`.
		return _layer_stack.empty() ? run_subshell(t, n) : run_subshell_forked(t, n);
	}
	// Its output is where the `( )` is: the capture's string, or the fd a
	// redirection around it named.
	entry.lazy = true;
	entry.sink = _state.captured_output();
	if (!_state.like_zsh())
		_outer_jobs = nullptr;
	return leave_layer(entry, run_layered_subshell_body(t, n));
}

// The body of a layered `( )`, its last command claimed (#306) as the forked
// child claimed it: a lazy fork's child then execs that command rather than
// forking once more, since the child ends at this `( )`'s boundary. Nothing
// in the layer itself execs - an external is spawned or forks first - and
// the claim this shell had is put back afterwards.
int tree_walking_executor::run_layered_subshell_body(const tree& t, node_index n) {
	return t[n].children_count == 0 ? 0 : run_layered_body(t, t.child_of(t[n], 0));
}

int tree_walking_executor::run_layered_body(const tree& t, node_index body) {
	const uint64_t claimed_tree = _last_tree;
	const node_index claimed_node = _last_node;
	const bool claimed_shells = _claim_is_shells;
	claim_last_command(t, body);
	const int status = run_node(t, body);
	_last_tree = claimed_tree;
	_last_node = claimed_node;
	_claim_is_shells = claimed_shells;
	return status;
}

// A `( )` WITH NO TERMINAL TO HAND OVER RUNS IN A LAYER (#331 phase 6): a
// script's, `-c`'s, a forked child's. Not in an interactive shell or under
// `set -m`, where a foreground `( )` keeps the terminal for the jobs it runs
// and Ctrl-Z must stop it (the interactive fiber's phase, not this one); not
// under LESH_SUBSHELL=fork; and not where capture_in_layer refuses a `$( )`:
// `set -x` (PS4 may expand anything), `set -n` and a ZERR trap. A `( ) &`
// and a `( )` pipeline stage never get here as a fork of this shell: their
// child is forked first, and the `( )` replaces it (#306).
bool tree_walking_executor::subshell_fits_layer() const noexcept {
	if (!_state.subshells_in_layer() || _state.interactive() || _state.opts().monitor ||
	    _state.tty_fd() >= 0 || _state.forms_process_groups() || _state.counts_subshells())
		return false;
	if (_state.opts().trace || _state.opts().no_exec)
		return false;
	// The interactive host's, wherever a test or a widget installs them
	// without `interactive()`: a cooperation host waits on the subshell as a
	// foreground job, and an editor console answers BUFFER and LBUFFER, whose
	// writes no layer could put back.
	if (&_state.cooperation() != &noop_cooperation() || _state.editor() != nullptr)
		return false;
	// Nothing collects fd 1 here, as nothing did for the fork.
	if (_state.captured_output() != nullptr)
		return false;
	return _state.signals().disposition_of(kZerrTrap) != disposition::handler &&
	       (_state.signals().debug_trap() & signal_state::kDebugSubshell) == 0;
}

// THE `( )`'S FORK, SKIPPED (#331 phase 6). The body runs in a layer of this
// process whose boundary is the child's `_exit` (leave_layer): its state comes
// back, its unwinds stop there, its EXIT trap runs there. Its standard output
// is the shell's own fd 1, so no sink. An external command or a pipeline
// inside is spawned from the layer (spawn_in_layer, pipeline_in_layer) under
// the signal window; what the layer cannot carry forks the body where it is
// (fork_out_of_layer), and the child finishes it. The last external is
// spawned, and its status is the `( )`'s, as the command exec'd in the
// child's place (#306) gave it; `$!` is not touched by either.
int tree_walking_executor::run_subshell_as_layer(const tree& t, node_index n) {
	layer_entry entry;
	if (!enter_layer(entry)) [[unlikely]]
		return kLayerRefused;
	entry.lazy = true;
	if (!_state.like_zsh())
		_outer_jobs = nullptr;
	++_subshells_layered;
	return leave_layer(entry, run_layered_subshell_body(t, n));
}

// WHAT A BUILTIN MAY DO IN A LAYERED `$( )` (#331 phase 4), asked when the
// body reaches it with its words expanded - in a function, an `eval` or a dot
// script as much as in the body's own text. A builtin fits when every effect
// it has is one the layer saves and puts back (shell_state::enter_layer) and
// its standard output goes through output_sink into the capture. Anything
// else is where the body forks: a listing written to fd 1 directly (`set`,
// `export -p`, `trap`, `alias`, `hash`, `type`, `umask`), a question about fd
// 1 (`test -t 1`), the history and the editor (`print -s`), the parent's jobs
// (`jobs`, `kill`) and resource limits.
//
// IN A PLAIN `( )` THERE IS NO CAPTURE (#439): fd 1 is the shell's own, as
// it was the forked child's, so what was refused only because its output or
// its question would miss the capture runs in the layer - `type`, `help`,
// the listings of `set`, `export`, `readonly`, `trap`, `alias`, `hash`,
// `umask`, `ulimit` and `kill -l`, `test -t`, `print -c`/`-C`/`-u`, `read
// -e`/`-E`. The rule follows the innermost layer: a `$( )` inside the `( )`
// sets the sink again, and a redirection of fd 1 inside a `$( )` stands it
// aside (save_fd), when fd 1 is real again. What is refused for another
// reason stays refused in both: `print -s`/`-S`/`-z` (the history and the
// editor, which no layer saves), `print -p`/`read -p` (the coprocess),
// `read -q`/`-z`, `times` (the process's own times), `jobs`, `kill` and
// `wait` (the parent's jobs), `set -o` of an option the layer does not
// scope.
//
// EVERY EXTENSION BUILTIN FITS (#433): leshnici's, Lua's and a C plugin's.
// They ask the builtin context what stdout is and write through it into the
// capture - a C one's fd 1 is a temporary file around the call - and what
// they do to the shell goes through shell_state, which the layer saves. Lua's
// own state and a plugin's are not the layer's to scope (#331 decision 2).
bool tree_walking_executor::builtin_fits_layer(const builtin_lookup& builtin,
                                               char* const* argv) const {
	if (builtin.extension)
		return true;
	const std::string_view name = argv[0];
	// No sink: fd 1 is the one the forked child had (#439).
	const bool real_stdout = _state.captured_output() == nullptr;
	const auto options_among = [](std::string_view word, std::string_view allowed) {
		for (size_t i = 1; i < word.size(); ++i)
			if (allowed.find(word[i]) == std::string_view::npos)
				return false;
		return word.size() > 1;
	};
	// bash's `unset v` takes away a binding made outside the layer, and `local
	// v` takes one over.
	if ((name == "unset" || name == "local") && _state.current_emulation().shell == emulation::bash)
		[[unlikely]] {
		for (char* const* a = argv + 1; *a != nullptr; ++a) {
			const std::string_view word{*a};
			if (_state.bound_outside_layer(word.substr(0, word.find('='))))
				return false;
		}
	}
	if (name == ":" || name == "true" || name == "false" || name == "echo" || name == "printf" ||
	    name == "pwd" || name == "shift" || name == "return" || name == "exit" ||
	    name == "break" || name == "continue" || name == "let" || name == "unset" || name == "caller" ||
	    name == "compgen")
		return true;
	if (name == "complete")
		return argv[1] != nullptr && argv[1][0] == '-' && argv[1][1] == 'p';
	if (name == "print") {
		// -s, -S and -z write the history and the editor's buffer stack, -c
		// and -C ask fd 1 for its width, -p and -u take a descriptor.
		for (char* const* a = argv + 1; *a != nullptr; ++a) {
			const std::string_view arg{*a};
			if (arg == "--" || arg == "-" || arg.empty() || arg[0] != '-')
				return true;
			if (!options_among(arg, real_stdout ? "rlnNRoOimDacCu" : "rlnNRoOimDa"))
				return false;
		}
		return true;
	}
	// zsh's `local -P` is `private`.
	if (name == "local" && argv[1] != nullptr && argv[1][0] == '-' && std::strchr(argv[1], 'P') != nullptr)
		return false;
	if (name == "local" || name == "typeset" || name == "declare" || name == "integer" ||
	    name == "float" || name == "cd" || name == "pushd" || name == "popd" || name == "dirs" ||
	    name == "getopts" || name == "unfunction" || name == "setopt" || name == "unsetopt" ||
	    name == "shopt" || name == "whence" || name == "which" || name == "where" || name == "unalias" ||
	    name == "unhash")
		return true;
	// Every form of these either lists on fd 1 or makes a change the layer
	// saves: aliases (global or not), the command table, the mask, the
	// variables' attributes. A limit set forks inside (note_unscoped).
	if (name == "type" && _state.like_zsh())
		return true;
	if (real_stdout &&
	    (name == "type" || name == "help" || name == "alias" || name == "hash" ||
	     name == "umask" || name == "ulimit" || name == "export" || name == "readonly"))
		return true;
	if (name == "test" || name == "[") {
		if (real_stdout)
			return true;
		for (char* const* a = argv + 1; *a != nullptr; ++a)
			if (std::string_view{*a} == "-t" || names_standard_output(*a))
				return false;
		return !file_test_reaches_stdout(argv);
	}
	// `path` (#502): the layer puts back what it assigns, and it reads where `read`
	// would.
	if (name == "path")
		return real_stdout || path_effect_of(argv) != path_effect::asks_files ||
		       !path_reaches_stdout(argv);
	if (name == "read") {
		// From whatever its stdin is, the caller's included: a forked body
		// shared that descriptor and read from it the same way. -e and -E
		// echo onto fd 1, -p is the coprocess, -q and -z the editor's. bash's
		// letters all read, its -p prompting on standard error.
		if (_state.current_emulation().shell == emulation::bash)
			return true;
		for (char* const* a = argv + 1; *a != nullptr; ++a) {
			const std::string_view arg{*a};
			if (arg == "--" || arg.empty() || arg[0] != '-')
				return true;
			if (!options_among(arg, real_stdout ? "rAasdtnNkueE" : "rAasdtnNku"))
				return false;
		}
		return true;
	}
	if (name == "set") {
		// No operand lists every variable, `-o` alone every option, both on
		// stdout directly. -x traces through PS4, -m starts job control.
		if (argv[1] == nullptr)
			return real_stdout;
		for (char* const* a = argv + 1; *a != nullptr; ++a) {
			const std::string_view arg{*a};
			if (arg == "--" || arg == "-")
				return true;
			if (arg.empty() || (arg[0] != '-' && arg[0] != '+'))
				return true;
			for (size_t k = 1; k < arg.size(); ++k) {
				if (arg[k] == 'A')
					return true;
				if (arg[k] == 'o') {
					const std::string_view o = a[1] == nullptr ? std::string_view{} : a[1];
					// `set -o` and `set +o` alone list the options.
					if (real_stdout && k + 1 == arg.size() && a[1] == nullptr)
						return true;
					if (k + 1 != arg.size() ||
					    (o != "errexit" && o != "nounset" && o != "noglob" && o != "pipefail" &&
					     o != "allexport" && o != "noclobber"))
						return false;
					++a;
					break;
				}
				if (std::string_view{"eufaCnv"}.find(arg[k]) == std::string_view::npos)
					return false;
			}
		}
		return true;
	}
	if (name == "export" || name == "readonly") {
		// With no operand, or -p, both list on stdout directly.
		if (argv[1] == nullptr)
			return false;
		for (char* const* a = argv + 1; *a != nullptr; ++a)
			if (**a == '-')
				return false;
		return true;
	}
	// A trap on a real signal forks inside (note_trap_change); no operand,
	// -p and -l list on stdout directly.
	if (name == "trap") {
		if (argv[1] == nullptr || std::string_view{argv[1]} == "-p")
			return real_stdout;
		return argv[1][0] != '-';
	}
	if (name == "kill" && real_stdout)
		return argv[1] != nullptr && std::string_view{argv[1]} == "-l";
	if (name == "alias") {
		// Definitions only: a name alone, or none, prints.
		if (argv[1] == nullptr)
			return false;
		for (char* const* a = argv + 1; *a != nullptr; ++a)
			if (**a == '-' || std::strchr(*a, '=') == nullptr)
				return false;
		return true;
	}
	if (name == "rehash" || name == "zcompile")
		return true;
	if (name == "hash") {
		if (hash_is_zshs(_state, argv))
			return true;
		if (argv[1] == nullptr)
			return false;
		for (char* const* a = argv + 1; *a != nullptr; ++a)
			if (**a == '-' && std::string_view{*a} != "-r" && std::string_view{*a} != "-p")
				return false;
		return true;
	}
	if (name == "umask")
		return argv[1] != nullptr && argv[1][0] != '-';
	// Asking what a key does, or listing: `bindkey [-M keymap] [-lL] [key]`.
	// The keymaps are the editor's, which a layer does not put back.
	if (name == "bindkey") {
		char* const* a = argv + 1;
		for (; *a != nullptr && **a == '-'; ++a) {
			const std::string_view arg{*a};
			if (arg == "-M" && a[1] != nullptr)
				++a;
			else if (!options_among(arg, "lL"))
				return false;
		}
		return *a == nullptr || a[1] == nullptr;
	}
	// The zsh modules' own, but those that read, write or open a descriptor.
	return name == "zmodload" || name == "zstyle" || name == "zparseopts" || name == "zformat" ||
	       name == "strftime" || name == "zstat" || name == "stat" || name == "syserror" ||
	       name == "sysseek" || name == "echoti" || name == "echotc" ||
	       name == "zselect";
}

bool tree_walking_executor::redirections_reach_stdout(const tree& t, node_index command) const {
	const node& self = t[command];
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& r = t[t.child_of(self, i)];
		if (r.kind != node_kind::redirect)
			continue;
		const token_kind op = syntax::redirect_operator(t, r).kind;
		const token& word = t.token_at(r.last_token);
		const std::string_view target = t.text_of_token(word);
		if (op == token_kind::pipe_amp)
			return true;
		if (op == token_kind::great_and || op == token_kind::less_and) {
			if ((word.flags & syntax::flag_literal) == 0 || target == "1" || target == "p")
				return true;
			if (target == "-" || target.find_first_not_of("0123456789") == std::string_view::npos)
				continue;
		}
		if (names_standard_output(target))
			return true;
	}
	return false;
}

substitution_result tree_walking_executor::capture(std::string_view code,
                                                  tl::arena_array<char>& out) {
	// PARSED ON THIS SIDE OF THE FORK, and that is the whole of #57.
	//
	// The parse used to happen in the child, which refused correctly and `_exit(2)`,
	// and nothing could read that: an exit status of 2 from a body that will not
	// parse is byte-identical to one from a body that ran `exit 2`, so `echo
	// $(if true)` printed its diagnostic and then reported success. A syntax error
	// is a property of the INPUT, and the only place it can be told apart from a
	// status is where the parser runs.
	//
	// dash reaches the same answer from the other direction - it parses a
	// substitution while parsing the command around it - and refuses at 2 without
	// running anything. Parsing here costs nothing and saves a fork: a body that
	// will not parse no longer forks at all.
	//
	// This parse is now a CHECK and nothing else: the child reads the body a
	// command at a time and parses it again as it goes (#67). Two parses of the
	// same text, deliberately, because they answer different questions and only
	// one of them can be asked here. "Will this parse" has to be answered before
	// the fork, since a status cannot carry it back. "What does the next command
	// mean" cannot be, because the answer depends on aliases the EARLIER commands
	// of this same body define, and defining them means running them - in the
	// child. `x=$(alias false=:<newline>false)` is that difference, and yash is
	// the shell that gets it right.
	const body_pool parsed_into{_body_pool};
	tl::buffer_pool& inner_pool = *parsed_into;
	const shell_state::alias_hold hold{_state};
	// A body the shell runs itself - spawned, a builtin, a layer - must leave
	// the caller's $pipestatus as a forked one does (#421).
	const shell_state::status_hold statuses{_state};
	tree inner = syntax::parse(inner_pool, code, &_state);
	inner.set_outer(_state.command_origin_now().tree, _state.command_origin_now().offset);
	// has_errors() and never incomplete(): the body arrived whole, so there is no
	// more input to continue it with - the same reading run_parsed gives the top
	// level, and the reason `$(if true` and `$(if true)` answer alike.
	if (inner.has_errors()) {
		// Guarded, because `inner` is a LOCAL tree and report_syntax_error points the
		// shell's position at the defect inside it. Left there, the pointer would
		// outlive the tree by the width of an EXIT trap, which can read `$LINENO`.
		const origin_guard origin{_state};
		report_syntax_error(_state, inner);
		return substitution_result::malformed;
	}

	// A LINE ALREADY INTERRUPTED RUNS NO MORE SUBSTITUTIONS (#237). Ctrl-C during
	// the first `$( )` of `echo "[$(sleep 3)]" "[$(echo second >&2)]"` prints
	// nothing in zsh or bash - the second body never runs. See the matching test
	// after the reap below for why the shell has the SIGINT at all.
	if (interrupted_at_the_keyboard())
		return interrupted_substitution();

	const call_frame_guard frame{_state, shell_state::call_frame::kind::command_subst};
	// One simple command needs no subshell around it (#291), and a body of
	// shell code and the builtins the layer can undo needs no process (#331
	// phase 3).
	bool done = false;
	bool runs_trapexit = false;
	if (_state.signals().exit_is_function()) [[unlikely]]
		runs_trapexit = _state.substitution_runs_exit_function();
	const bool own_process = runs_trapexit || _state.needs_own_process(code);
	if (!own_process) {
		// Its pipeline or spawned command writes this capture's pipe, not the
		// layer's string: a layer around it does not fork out from in there.
		++_lazy_off;
		done = capture_without_fork(inner, out);
		--_lazy_off;
	}
	if (done || (!own_process && capture_in_layer(inner, code, out)))
		return interrupted_at_the_keyboard() ? interrupted_substitution() : substitution_result::ok;
	// Inside a layered `$( )` this one forks on its own (#331 phase 4): its
	// output is its own pipe, read here, so the layer around it stays.

	int pipe_fds[2];
	if (pipe(pipe_fds) == -1) {
		report("pipe: %s", std::strerror(errno));
		return substitution_result::unavailable;
	}

	std::fflush(nullptr);
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		return substitution_result::unavailable;
	}

	if (pid == 0) {
		// A subshell: a separate environment whose changes do not escape. Forking
		// gives that for free - the child mutates its own copy of shell state.
		//
		// IN THE SHELL'S OWN PROCESS GROUP, and so is everything it runs (#237,
		// reversing #160's "a command substitution that reads the tty fails
		// cleanly"). At a prompt that group is the terminal's foreground group, so
		// `x=$(head -1)` reads a typed line and `$(atuin search -i)` and
		// `$(... | fzf)` can run a TUI - zsh's and bash's behaviour, measured with
		// `ps -o pgid,tpgid` from inside each shape. There is no setpgid here and
		// none below it: see shell_state::set_forms_process_groups.
		//
		// STILL DETACHED, which is a separate fact: `enter_subshell` below clears
		// the tty fd, so nothing in here hands the terminal anywhere or resets the
		// job-control signals. The child never needs the handoff - it never left
		// the group that has the terminal - and it keeps the shell's ignored
		// SIGTSTP all the way through exec, which is what zsh and bash do too:
		// Ctrl-Z in `x=$(sleep 3)` stops nothing in either, and the substitution
		// finishes its three seconds.
		_state.set_forms_process_groups(false);
		// A `>(...)` this command has not handed over yet must not wait on a
		// writer that lives as long as this child does (#400).
		drop_unhanded_process_subs();
		// Forked from inside a layered body: the layers are the parent's.
		if (in_layer()) [[unlikely]]
			forget_layers_in_child();
		// fd 1 is the pipe from here on, whatever sink was in force.
		_state.set_captured_output(nullptr);
		close(pipe_fds[0]);
		dup2(pipe_fds[1], STDOUT_FILENO);
		close(pipe_fds[1]);

		// A subshell environment, so the traps reset here too. Without this the
		// PARENT's EXIT trap ran inside every command substitution - `trap 'echo T'
		// EXIT; x=$(echo body)` put T into x.
		_state.enter_subshell();
		clear_inherited_errexit();
		_exit_trap_ran = false;
		// ONE COMPLETE COMMAND AT A TIME, the way every other shell input is read.
		// A substituted body is shell input like any other: POSIX 2.3.1 has the
		// shell read a command, run it, and only then read the next, which is why an
		// alias defined on one of its lines is in effect on the following one.
		// Running the whole-body tree parsed above instead made the body the one
		// place in the shell where that was not true (input-p.tst's 'shell input is
		// line-wise (command substitution)').
		//
		// run_source, not run_input: `eval` and `.` already read exactly this way,
		// into a nested pool whose trees live only as long as the call, and a third
		// spelling of the same loop is the shape #34, #35, #49 and #63 each cost
		// this project once already.
		//
		// `$(<file)` whose operand had an effect (#296) is read here, after the
		// effect happened in this child; run as a command it would read nothing.
		//
		// THE BODY'S LAST COMMAND BECOMES THIS CHILD (#289), as `( )`'s does
		// (#306): `x=$(cd d; make)` forked a subshell that forked `make`, and now
		// `make` replaces the subshell. The same exclusions hold, checked where the
		// command is reached - a trap set in the body, a function, a builtin, a
		// loop - and the status and signals the parent reaps are the command's
		// either way. run_source claims it once it has parsed the last line.
		int status = 0;
		if (const node_index redirect = lone_input_redirection(inner);
		    redirect != syntax::no_node) {
			_state.set_command_origin(inner, inner.span_of(inner[redirect]).offset);
			status = read_capture_file(inner, redirect, nullptr);
		} else {
			if (runs_trapexit)  // not for `$(<file)`, which zsh reads itself
				_state.signals().keep_exit_function();
			status = run_source(code, /*echo_as_read=*/false, {}, /*claim_last=*/true);
		}
		// The EXIT trap is the child's own - enter_subshell() cleared the parent's
		// above - and it runs on the way out of the substitution: `x=$(trap "echo T"
		// EXIT; echo body)` puts both lines in x. run_source does not run it,
		// because `eval` and `.` are not the end of anything.
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		_exit(status);
	}

	join_capture(pid);
	close(pipe_fds[1]);
	pass_missed_interrupt(&pid, 1);
	drain_capture(pipe_fds[0], out);
	close(pipe_fds[0]);
	end_writers(_state.signals(), &pid, 1);

	int wait_status = 0;
	// NO WUNTRACED (#161). There is no prompt to return to: the substitution's
	// output is a word the shell is still in the middle of expanding, and a stop
	// has no status the enclosing command could be finished with. Nor can Ctrl-Z
	// stop it: the child is in the terminal's group but keeps the shell's ignored
	// SIGTSTP through exec (see the fork above), as in zsh and bash. The read
	// above has already drained the pipe to EOF, so by here the child is on its
	// way out regardless.
	(void)reap(pid, 0, &wait_status);
	await_reaped_sigchld();
	_state.set_last_status(status_from_wait(wait_status));
	++_substitutions;

	// CTRL-C ABANDONS THE COMMAND AROUND THE SUBSTITUTION (#237). The keyboard
	// interrupt went to the whole foreground group - the child AND this shell -
	// so the shell's own handler has recorded it, exactly as it would between
	// commands. Measured on a pty with no INT trap: zsh and bash both abandon
	// the rest of the line WITHOUT running the command the substitution was an
	// argument of - `x=$(sleep 5); echo after`, `echo "[$(sleep 5)]"; echo
	// after` and `f() { x=$(sleep 5); echo in-f; }; f; echo next` print nothing
	// after the Ctrl-C, and the shell is back at its prompt.
	//
	// THE SHELL'S OWN RECORD DECIDES, not how the child ended. A child that
	// catches SIGINT and exits normally - `sh -c 'trap ... INT; sleep 2; echo
	// done'` - is abandoned all the same in both shells, because the shell itself
	// was interrupted. That is unlike a foreground command, whose cooperative exit
	// carries the line on: there the shell is outside the terminal's group and
	// never received the signal, which is #159's whole reason for keying on
	// WIFSIGNALED.
	//
	// WITH AN INT TRAP the command goes on: both shells run the trap and then
	// `echo "after st=$?"` prints `after st=130`. `interrupted_at_the_keyboard`
	// is false then, and the boundary after the command runs the trap.
	if (interrupted_at_the_keyboard())
		return interrupted_substitution();
	return substitution_result::ok;
}

// PROCESS SUBSTITUTION (#400), zsh's and bash's.
//
// `<(cmd)` runs cmd with its standard output on a pipe and expands to the
// pipe's read end as `/dev/fd/N`; `>(cmd)` gives cmd the read end on its
// standard input and the word the write end. zsh's `=(cmd)` runs cmd to the
// end with its output in a temporary file and expands to the file's name.
//
// THE SHELL'S END IS ABOVE 9 AND CLOSE-ON-EXEC, as zsh keeps it: a descriptor
// a script names (`3>file`) never collides with it, and nothing the shell forks
// before the command starts - a second substitution, a `$( )` - keeps a pipe
// whose other end is waiting to see it closed. The command it belongs to then
// gets it (inherit_process_subs): an external command holds it across exec on
// either lane, a builtin reads it in this process, and a function's or a `for`
// body's commands inherit it too. After an external command starts the shell
// closes its copy; after any other command, when the command is over
// (process_sub_scope).
//
// WAITING is the two shells' difference, and each preset keeps its shell's.
// zsh waits for a `>(...)` child once the command is over, so `echo x >
// >(sleep 1; cat); echo after` prints x first, and never for a `<(...)` one.
// bash waits for neither, and sets `$!` to the last one's pid, which `wait $!`
// then reaps. An external command's REDIRECTION to a `>(...)` is not waited
// for in zsh either - its child expands the operand and execs - and the shell
// that starts it here for that command does not wait for it. A child nobody waits for is reaped once it has ended, at the end
// of the next command that ran a substitution or started a job.
//
// The body is parsed HERE, before the fork, for capture's reason (#57): a body
// that will not parse is the input's fault and fails the command.
substitution_result tree_walking_executor::start_process_sub(std::string_view whole,
                                                             tl::string& path) {
	if (whole.size() < 3 || whole.back() != ')')
		return substitution_result::malformed;
	const char kind = whole[0];
	const std::string_view code = whole.substr(2, whole.size() - 3);
	{
		tl::buffer_pool inner_pool{BUFFER_POOL_SIZE};
		const shell_state::alias_hold hold{_state};
		const tree inner = syntax::parse(inner_pool, code, &_state);
		if (inner.has_errors()) {
			const origin_guard origin{_state};
			report_syntax_error(_state, inner);
			return substitution_result::malformed;
		}
	}
	if (interrupted_at_the_keyboard())
		return interrupted_substitution();
	// Its child is a process, `>(...)`'s writing fd 1 (#331 phase 4). The
	// parent of the lazy fork expands no further.
	if (lazy_layer() && fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]]
		return interrupted_substitution();

	// `=(...)`'s file, named after $TMPPREFIX as zsh's is, or `lesh` in
	// $TMPDIR. Unlinked once the command is over, so it has to keep its name.
	tl::string file;
	int ends[2] = {-1, -1};
	if (kind == '=') {
		std::string_view prefix;
		tl::string fallback;
		if (!_state.lookup("TMPPREFIX", prefix) || prefix.empty()) {
			std::string_view dir;
			if (!_state.lookup("TMPDIR", dir) || dir.empty())
				dir = "/tmp";
			fallback.assign(dir);
			if (fallback.back() != '/')
				fallback.append("/");
			fallback.append("lesh");
			prefix = fallback.view();
		}
		file.assign(prefix);
		file.append("XXXXXX");
		ends[1] = ::mkstemp(file.data());
		if (ends[1] == -1) {
			report("process substitution: %s: %s", file.c_str(), std::strerror(errno));
			return substitution_result::unavailable;
		}
	} else if (::pipe(ends) == -1) {
		report("pipe: %s", std::strerror(errno));
		return substitution_result::unavailable;
	}
	// The child's end: its stdout for `<(` and `=(`, its stdin for `>(`.
	const int child_end = kind == '>' ? ends[0] : ends[1];
	const int target = kind == '>' ? STDIN_FILENO : STDOUT_FILENO;
	const int shell_end = kind == '=' ? -1 : kind == '>' ? ends[1] : ends[0];

	std::fflush(nullptr);
	const pid_t pid = fork_child_for_keys();
	if (pid == -1) {
		report_no_process(errno);
		::close(child_end);
		if (shell_end >= 0)
			::close(shell_end);
		if (!file.empty())
			(void)::unlink(file.c_str());
		return substitution_result::unavailable;
	}
	if (pid == 0) {
		// A subshell, in the shell's own group as a `$( )` is (#237), holding
		// none of the fds its siblings in this command are about to hand over.
		drop_unhanded_process_subs();
		_state.set_forms_process_groups(false);
		if (shell_end >= 0)
			::close(shell_end);
		::dup2(child_end, target);
		::close(child_end);
		const bool runs_trapexit = _state.substitution_runs_exit_function();
		_state.enter_subshell();
		if (runs_trapexit)
			_state.signals().keep_exit_function();
		_exit_trap_ran = false;
		using context = shell_state::call_frame::kind;
		const call_frame_guard frame{_state, kind == '=' ? context::equal_subst
			                                : kind == '<' ? context::out_subst
			                                              : context::in_subst};
		int status = run_source(code, /*echo_as_read=*/false, {}, /*claim_last=*/true);
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		_exit(status);
	}
	join_capture(pid);
	::close(child_end);
	_state.note_process_sub(pid);

	if (kind == '=') {
		// The file is whole once its writer has ended. Its status is not the
		// command's: zsh's `echo =(exit 3); echo $?` prints 0.
		int wait_status = 0;
		(void)reap(pid, 0, &wait_status);
		if (interrupted_at_the_keyboard()) {
			(void)::unlink(file.c_str());
			return interrupted_substitution();
		}
		path = file;
		_process_subs.push_back(process_sub{.file = std::move(file)});
		return substitution_result::ok;
	}

	const int fd = ::fcntl(shell_end, F_DUPFD_CLOEXEC, 10);
	::close(shell_end);
	if (fd == -1) {
		report("process substitution: %s", std::strerror(errno));
		_disowned.push_back(pid);
		return substitution_result::unavailable;
	}
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (bash) {
		// The one `$!` names stays unreaped for `wait`; the one before it is
		// reaped with the rest.
		if (_process_sub_bang != 0)
			_disowned.push_back(_process_sub_bang);
		_process_sub_bang = pid;
		std::ignore = _state.set("!", tl::decimal(pid));
	}
	_process_subs.push_back(process_sub{.fd = fd, .pid = pid, .waited = !bash && kind == '>'});
	path.assign("/dev/fd/");
	path.append(tl::decimal(fd).view());
	return substitution_result::ok;
}

void tree_walking_executor::undo_stage_redirections(tl::arena_array<saved_fd>& displaced) {
	flush_command_streams();
	restore_fds(displaced);
}

void tree_walking_executor::hand_process_subs_to_body() noexcept {
	if (!_process_subs.empty())
		inherit_process_subs(first_unhanded_process_sub());
}

void tree_walking_executor::inherit_process_subs(size_t mark) noexcept {
	for (size_t i = mark; i < _process_subs.size(); ++i) {
		process_sub& sub = _process_subs[i];
		if (sub.fd >= 0 && !sub.inherited)
			(void)::fcntl(sub.fd, F_SETFD, 0);
		sub.inherited = true;
	}
}

void tree_walking_executor::close_process_sub_fds(size_t mark) noexcept {
	for (size_t i = mark; i < _process_subs.size(); ++i) {
		process_sub& sub = _process_subs[i];
		if (sub.fd >= 0)
			::close(sub.fd);
		sub.fd = -1;
	}
}

void tree_walking_executor::finish_process_subs(size_t mark) noexcept {
	// A child that dropped what its parent's command had started has nothing
	// of it to finish.
	if (mark >= _process_subs.size())
		return;
	// Closed first: a `>(...)` reader ends when it sees its writers gone.
	close_process_sub_fds(mark);
	for (size_t i = mark; i < _process_subs.size(); ++i) {
		process_sub& sub = _process_subs[i];
		if (sub.waited) {
			int wait_status = 0;
			while (reap(sub.pid, 0, &wait_status) == -1 && errno == EINTR) {
			}
		} else if (sub.pid > 0 && sub.pid != _process_sub_bang) {
			_disowned.push_back(sub.pid);
		}
		if (!sub.file.empty())
			(void)::unlink(sub.file.c_str());
	}
	_process_subs.truncate(mark);
	if (!_disowned.empty())
		reap_disowned();
}

void tree_walking_executor::drop_unhanded_process_subs() noexcept {
	// Those not yet handed over are the newest: the command now expanding
	// started them, and every one before them belongs to a command running.
	while (!_process_subs.empty() && !_process_subs.back().inherited) {
		if (_process_subs.back().fd >= 0)
			::close(_process_subs.back().fd);
		_process_subs.pop_back();
	}
}

bool tree_walking_executor::case_item_matches(const tree& t, const node& item, uint32_t count,
                                              expander& ex, std::string_view text,
                                              uint8_t dialect) {
	tl::string* const traced = _case_trace;
	tl::string line;
	// `(a|b)` is one pattern to zsh, `a|b)` two.
	bool one = false;
	if (traced != nullptr) [[unlikely]] {
		line.append(traced->view()).append(" (");
		uint32_t from = count == 0 ? 0 : t.span_of(t[t.child_of(item, 0)]).offset;
		while (from > 0 && (t.source()[from - 1] == ' ' || t.source()[from - 1] == '\t'))
			--from;
		one = _state.like_zsh() && from > 0 && t.source()[from - 1] == '(';
	}
	for (uint32_t p = 0; p < count; ++p) {
		tl::arena_array<std::string_view> pattern{_pool, 2};
		_case_trace = nullptr;  // a `case` in the pattern's `$( )` has its own
		ex.expand_word(t, t.child_of(item, p), pattern);
		_case_trace = traced;
		if (expansion_failed(ex)) [[unlikely]]
			return false;
		if (traced != nullptr) [[unlikely]] {
			line.append(p == 0 ? "" : one ? "|" : " | ");
			append_traced_pattern(line, pattern[0], _state.like_zsh());
		}
		pattern_captures caps;
		if (!pattern_match_dialect(pattern[0], text, false, dialect, &caps)) {
			ex.check_pattern(pattern[0], dialect);
			if (expansion_failed(ex)) [[unlikely]]
				return false;
			continue;
		}
		if (caps.wanted())
			publish_captures(_state, text, caps, _state.opts().on(zsh_opt::opt::ksharrays) ? 0 : 1);
		if (traced != nullptr) [[unlikely]] {
			// The rest unexpanded: a trace runs nothing.
			for (uint32_t rest = p + 1; one && rest < count; ++rest)
				line.append("|").append(t.text_of(t[t.child_of(item, rest)]));
			trace_line(line.append(")").view());
		}
		return true;
	}
	if (traced != nullptr) [[unlikely]]
		trace_line(line.append(")").view());
	return false;
}

} // namespace lesh::runtime
