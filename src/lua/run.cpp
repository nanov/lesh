#include "lua/run.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include "runtime/cooperation.h"
#include "runtime/shell_state.h"
#include "substrate/process_room.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#ifdef __APPLE__
#include <pthread/spawn.h>
#endif
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace lesh::lua {

namespace {

void set_cloexec_nonblock(int fd) noexcept {
	(void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
	(void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
}

bool make_pipe(int (&fds)[2]) noexcept {
	if (::pipe(fds) != 0)
		return false;
	(void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	(void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	return true;
}

void close_fd(int& fd) noexcept {
	if (fd >= 0)
		::close(fd);
	fd = -1;
}

bool executable(const tl::small_string& path) noexcept {
	struct stat st{};
	return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

// `name` through `path`, the shell's rule: a name with a slash is a path.
bool resolve(const tl::small_string& name, std::string_view path, tl::small_string& out) {
	if (name.find('/') != tl::small_string::npos) {
		out = name;
		return true;
	}
	while (true) {
		const std::size_t colon = path.find(':');
		std::string_view dir = path.substr(0, colon);
		if (dir.empty())
			dir = ".";
		out.assign(dir);
		out += '/';
		out += name;
		if (executable(out))
			return true;
		if (colon == std::string_view::npos)
			return false;
		path.remove_prefix(colon + 1);
	}
}

} // namespace

tl::small_string signal_name(int signo) {
	switch (signo) {
		case SIGHUP: return "SIGHUP";
		case SIGINT: return "SIGINT";
		case SIGQUIT: return "SIGQUIT";
		case SIGILL: return "SIGILL";
		case SIGABRT: return "SIGABRT";
		case SIGFPE: return "SIGFPE";
		case SIGKILL: return "SIGKILL";
		case SIGSEGV: return "SIGSEGV";
		case SIGPIPE: return "SIGPIPE";
		case SIGALRM: return "SIGALRM";
		case SIGTERM: return "SIGTERM";
		case SIGUSR1: return "SIGUSR1";
		case SIGUSR2: return "SIGUSR2";
		case SIGBUS: return "SIGBUS";
		default: return tl::small_string{"SIG"} + tl::decimal{signo}.view();
	}
}

namespace {

// Children nobody waits for any more: to be killed, or killed and not gone yet.
struct left {
	pid_t pid = 0;
	bool group = false;
	bool to_kill = false;
};
left left_behind[16];
bool kills_owed = false;

void kill_child(pid_t pid, bool group) noexcept { (void)::kill(group ? -pid : pid, SIGKILL); }

[[nodiscard]] bool gone(pid_t pid) noexcept {
	int status = 0;
	return ::waitpid(pid, &status, WNOHANG) != 0;  // or -1: somebody else's now
}

void leave(left child) noexcept {
	for (int tries = 0; tries < 2; ++tries) {
		for (left& one : left_behind)
			if (one.pid == 0) {
				one = child;
				kills_owed = kills_owed || child.to_kill;
				return;
			}
		collect_left_behind();
	}
	if (child.to_kill)
		kill_child(child.pid, child.group);
}

} // namespace

void kill_dropped() noexcept {
	if (!std::exchange(kills_owed, false)) [[likely]]
		return;
	for (left& one : left_behind) {
		if (!std::exchange(one.to_kill, false))
			continue;
		// Not reaped before, for its group goes with it. In a child of a fork it is
		// the parent's, and there the number may be anybody's by now.
		::siginfo_t info{};
		if (::waitid(P_PID, static_cast<::id_t>(one.pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0)
			kill_child(one.pid, one.group);
		else
			one = {};
	}
}

void collect_left_behind() noexcept {
	kill_dropped();
	for (left& one : left_behind)
		if (one.pid != 0 && gone(one.pid))
			one = {};
}

void end_child(pid_t pid, bool group) noexcept {
	collect_left_behind();
	kill_child(pid, group);
	for (int tries = 0; tries < 50; ++tries) {
		if (gone(pid))
			return;
		(void)::poll(nullptr, 0, 1);
	}
	leave({.pid = pid});
}

bool collect_one_dropped() noexcept {
	kill_dropped();
	for (left& one : left_behind) {
		if (one.pid == 0)
			continue;
		for (int tries = 0; tries < 1000; ++tries) {
			int status = 0;
			const pid_t got = ::waitpid(one.pid, &status, WNOHANG);
			if (got != 0) {
				one = {};
				if (got > 0)
					return true;
				break;
			}
			(void)::poll(nullptr, 0, 1);
		}
	}
	return false;
}

void child_run::drop() noexcept {
	if (_pid > 0 && !_reaped)
		leave({.pid = _pid, .group = _own_group, .to_kill = true});
	close_all();
	_pid = -1;
	_term_at.reset();
	_kill_at.reset();
	_leave_at.reset();
}

child_run::~child_run() {
	if (_pid > 0 && !_reaped)
		end_child(_pid, _own_group);
	close_all();
}

void child_run::close_all() noexcept {
	close_fd(_out);
	close_fd(_err);
	close_in();
}

void child_run::close_in() noexcept {
	if (_in < 0)
		return;
	if (_shell != nullptr)
		_shell->release_parent_fd(_in);
	close_fd(_in);
}

void child_run::signal_group(int signo) noexcept {
	if (_pid <= 0 || _reaped)
		return;
	(void)::kill(_own_group ? -_pid : _pid, signo);
}

bool child_run::start(const run_spec& spec, ::lesh::runtime::shell_state& shell, run_outcome& into) {
	into.clear();
	collect_left_behind();
	_pid = -1;
	_reaped = false;
	_status = 0;
	_term_at.reset();
	_kill_at.reset();
	_leave_at.reset();
	_max_bytes = spec.max_bytes;
	if (spec.argv.empty() || spec.argv[0].empty()) {
		into.error = "empty argv";
		return false;
	}

	// The environment: the shell's exported variables (or none), then `env`.
	//
	// WITH NO OVERLAY, the shell's cached block itself (#288, #290): nothing
	// is copied, and it stays valid until the next variable write, which
	// nothing between here and the spawn makes. An overlay is still copied
	// rather than laid over with `environment_block(prefix)`, because the two
	// do not mean the same thing: `env = { X = false }` UNSETS X, and the
	// prefix overlay skips a readonly name where this one replaces it.
	const bool own_block = spec.clear_env || !spec.env.empty();
	tl::vector<tl::small_string> env;
	if (own_block && !spec.clear_env)
		for (char** at = shell.environment_block(); at != nullptr && *at != nullptr; ++at)
			env.emplace_back(*at);
	for (const auto& [name, value] : spec.env) {
		const tl::small_string prefix = name + "=";
		tl::erase_if(env, [&](const tl::small_string& e) { return e.starts_with(prefix); });
		if (value.has_value())
			env.push_back(prefix + *value);
	}
	std::string_view path = shell.search_path();
	for (const tl::small_string& e : env)
		if (e.starts_with("PATH="))
			path = std::string_view{e}.substr(5);
	tl::small_string program;
	if (!resolve(spec.argv[0], path, program)) {
		into.error = spec.argv[0] + ": command not found";
		return false;
	}

	tl::vector<char*> envp;
	if (own_block) {
		envp.reserve(env.size() + 1);
		for (tl::small_string& e : env)
			envp.push_back(e.data());
		envp.push_back(nullptr);
	}
	char** const environment = own_block ? envp.data() : shell.environment_block();
	tl::vector<char*> argv;
	argv.reserve(spec.argv.size() + 1);
	for (const tl::small_string& a : spec.argv)
		argv.push_back(const_cast<char*>(a.c_str()));
	argv.push_back(nullptr);

	int out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1}, in_pipe[2] = {-1, -1};
	int devnull = -1;
	const auto fail = [&](const char* why) {
		for (int* p : {out_pipe, err_pipe, in_pipe})
			for (int i = 0; i < 2; ++i)
				close_fd(p[i]);
		if (devnull >= 0)
			::close(devnull);
		into.error = why;
		return false;
	};
	if (spec.capture_stdout && !make_pipe(out_pipe))
		return fail("cannot make a pipe");
	if (spec.capture_stderr && !spec.tty && !make_pipe(err_pipe))
		return fail("cannot make a pipe");
	if ((spec.stdin_data.has_value() || spec.stdin_open || spec.behind) && !make_pipe(in_pipe))
		return fail("cannot make a pipe");
	if (spec.behind)
		close_fd(in_pipe[1]);
	if (!spec.tty && (in_pipe[0] < 0 || out_pipe[1] < 0 || err_pipe[1] < 0)) {
		devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
		if (devnull < 0)
			return fail("cannot open /dev/null");
	}

	if (spec.tty)
		lesh::runtime::want_stdin();
	posix_spawn_file_actions_t actions;
	::posix_spawn_file_actions_init(&actions);
	// IN TTY MODE stdin and stderr are the terminal, and stdout is captured
	// unless `stdout = false` gives it the terminal too ($EDITOR). Otherwise
	// nothing of the terminal reaches the child: stdin is /dev/null or the
	// given string, and a discarded stream is /dev/null.
	if (in_pipe[0] >= 0)
		::posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
	else if (!spec.tty)
		::posix_spawn_file_actions_adddup2(&actions, devnull, STDIN_FILENO);
	if (out_pipe[1] >= 0)
		::posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
	else if (!spec.tty)
		::posix_spawn_file_actions_adddup2(&actions, devnull, STDOUT_FILENO);
	if (err_pipe[1] >= 0)
		::posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
	else if (!spec.tty)
		::posix_spawn_file_actions_adddup2(&actions, devnull, STDERR_FILENO);
	if (spec.cwd.has_value())
		// The `_np` spelling is the one both libcs have; macOS 26 deprecates it
		// for a name glibc does not offer yet.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
		::posix_spawn_file_actions_addchdir_np(&actions, spec.cwd->c_str());
#pragma GCC diagnostic pop

	posix_spawnattr_t attr;
	::posix_spawnattr_init(&attr);
	sigset_t none;
	sigemptyset(&none);
	sigset_t all;
	sigfillset(&all);
	::posix_spawnattr_setsigmask(&attr, &none);
	::posix_spawnattr_setsigdefault(&attr, &all);
	short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
	// A GROUP OF ITS OWN, unless it is to read the terminal: Ctrl-C at the
	// prompt reaches it only as the loop forwards it, and a timeout's kill takes
	// whatever it started with it. A tty child stays in the shell's group, which
	// is the terminal's foreground group, so it may read.
	//
	// AND ONLY WHERE THE SHELL CATCHES SIGINT TO FORWARD IT (#317): the
	// interactive shell, or a subshell with an INT trap. A `$( )`, a `( )` or a
	// pipeline stage forked from the prompt takes SIGINT's default action, so a
	// Ctrl-C killed it and left a child in a group of its own running as an
	// orphan. There the child stays in this process's group, which is the
	// group the Ctrl-C reaches - as #304 keeps a script's commands in its group.
	_own_group = spec.own_group || (!spec.tty && shell.signals().catches(SIGINT));
	if (_own_group) {
		::posix_spawnattr_setpgroup(&attr, 0);
		flags |= POSIX_SPAWN_SETPGROUP;
	}
	::posix_spawnattr_setflags(&attr, flags);
#ifdef __APPLE__
	if (spec.behind)
		(void)::posix_spawnattr_set_qos_class_np(&attr, QOS_CLASS_UTILITY);
#endif

	pid_t pid = -1;
	const auto start = [&] {
		return ::posix_spawn(&pid, program.c_str(), &actions, &attr, argv.data(), environment);
	};
	int rc = start();
	if (rc == EAGAIN) [[unlikely]] {
		process_room room;
		while (rc == EAGAIN && !lesh::runtime::hung_up() &&
		       !shell.signals().pending(SIGINT) && room.wait())
			rc = start();
	}
	::posix_spawn_file_actions_destroy(&actions);
	::posix_spawnattr_destroy(&attr);
	close_fd(out_pipe[1]);
	close_fd(err_pipe[1]);
	close_fd(in_pipe[0]);
	close_fd(devnull);
	if (rc != 0) {
		close_fd(out_pipe[0]);
		close_fd(err_pipe[0]);
		close_fd(in_pipe[1]);
		into.error = spec.argv[0] + ": " + std::strerror(rc);
		return false;
	}

	_pid = pid;
	_out = out_pipe[0];
	_err = err_pipe[0];
	_in = in_pipe[1];
	for (const int fd : {_out, _err, _in})
		if (fd >= 0)
			set_cloexec_nonblock(fd);
	_shell = &shell;
	if (_in >= 0)
		shell.hold_parent_fd(_in);
	_stdin_buf.clear();
	_stdin_at = 0;
	_stdin_keep_open = spec.stdin_open;
	if (_in >= 0) {
		if (spec.stdin_data.has_value())
			_stdin_buf = *spec.stdin_data;
		if (_stdin_buf.empty() && !_stdin_keep_open)
			close_in();
	}
	if (spec.timeout > 0)
		_term_at = clock::now()
		           + std::chrono::duration_cast<clock::duration>(
		               std::chrono::duration<double>(spec.timeout));
	into.started = true;
	return true;
}

bool child_run::read_into(int& fd, tl::small_string& into, run_outcome& outcome) {
	if (fd < 0)
		return false;
	for (;;) {
		// STRAIGHT INTO THE RESULT'S STRING: grown in place and read into, no
		// intermediate buffer.
		const std::size_t had = into.size();
		const std::size_t room = had < _max_bytes ? std::min<std::size_t>(_max_bytes - had, 65536) : 0;
		char sink[4096];
		ssize_t n = 0;
		if (room > 0) {
			into.resize(had + room);
			n = ::read(fd, into.data() + had, room);
			into.resize(had + (n > 0 ? static_cast<std::size_t>(n) : 0));
		} else {
			// Past the cap: keep reading and discard, so the child is not left
			// blocked in write() and a bounded run stays bounded.
			n = ::read(fd, sink, sizeof sink);
			if (n > 0)
				outcome.truncated = true;
		}
		if (n > 0)
			continue;
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return false;
		close_fd(fd);
		return true;
	}
}

bool child_run::service(run_outcome& into) {
	if (_pid <= 0)
		return true;
	(void)read_into(_out, into.out, into);
	(void)read_into(_err, into.err, into);
	while (stdin_pending()) {
		const ssize_t n = ::write(_in, _stdin_buf.data() + _stdin_at, _stdin_buf.size() - _stdin_at);
		if (n > 0) {
			_stdin_at += static_cast<std::size_t>(n);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		close_in();   // EPIPE: the child stopped reading
	}
	if (_in >= 0 && !stdin_pending()) {
		// Drained: the buffer keeps its capacity for the next `write`.
		_stdin_buf.clear();
		_stdin_at = 0;
		if (!_stdin_keep_open)
			close_in();
	}

	const auto now = clock::now();
	if (_term_at.has_value() && now >= *_term_at) {
		_term_at.reset();
		into.timed_out = true;
		signal_group(SIGTERM);
		_kill_at = now + kKillGrace;
	}
	if (_kill_at.has_value() && now >= *_kill_at) {
		_kill_at.reset();
		signal_group(SIGKILL);
		_leave_at = now + kKillGrace;
		// PAST THE KILL WITH THE CHILD ALREADY REAPED (#314): what holds the
		// pipes left the group - `setsid`, a daemon - and nothing here can
		// signal it. The deadline still ends the run; its descriptors go.
		if (_reaped)
			close_all();
	}

	if (!_reaped) {
		int status = 0;
		pid_t got = 0;
		do
			got = ::waitpid(_pid, &status, WNOHANG);
		while (got < 0 && errno == EINTR);
		if (got == _pid || got < 0) {
			_reaped = true;
			_status = status;
			if (got > 0 && _own_group)
				// What it started may still hold the pipes; the group goes with it.
				(void)::kill(-_pid, SIGKILL);
		}
	}
	if (!_reaped && _leave_at.has_value() && now >= *_leave_at) {
		leave({.pid = _pid});
		_reaped = true;
		_status = SIGKILL;
		close_all();
	}
	// Over when the child is reaped and its output is all in. A grandchild that
	// kept a pipe open past the child is killed with the group above; one that
	// left the group keeps the run going until its pipes close, or until the
	// kill deadline closes them above.
	if (!_reaped || _out >= 0 || _err >= 0) {
		if (_reaped) {
			(void)read_into(_out, into.out, into);
			(void)read_into(_err, into.err, into);
			if (_out >= 0 || _err >= 0)
				return false;
		} else {
			return false;
		}
	}
	close_all();
	if (WIFEXITED(_status)) {
		into.code = WEXITSTATUS(_status);
	} else if (WIFSIGNALED(_status)) {
		into.code = -1;
		into.signal = WTERMSIG(_status);
	}
	_pid = -1;
	return true;
}

std::optional<child_run::clock::time_point> child_run::deadline() const noexcept {
	if (_term_at.has_value())
		return _term_at;
	return _kill_at.has_value() ? _kill_at : _leave_at;
}

void child_run::interrupt(run_outcome& into) {
	into.interrupted = true;
	_term_at.reset();
	signal_group(SIGINT);
	_kill_at = clock::now() + kKillGrace;
}

void child_run::terminate() {
	_term_at.reset();
	signal_group(SIGTERM);
	// Armed even when the child is already reaped: the kill deadline is also
	// what ends a run whose pipes outlived it (#314).
	if (_pid > 0 && !_kill_at.has_value())
		_kill_at = clock::now() + kKillGrace;
}

bool child_run::signal(int signo) noexcept {
	if (_pid <= 0 || _reaped)
		return false;
	signal_group(signo);
	return true;
}

bool child_run::write(std::string_view bytes) {
	if (_in < 0 || !_stdin_keep_open)
		return false;
	if (_stdin_at == _stdin_buf.size()) {
		_stdin_buf.clear();
		_stdin_at = 0;
	}
	_stdin_buf.append(bytes);
	return true;
}

void child_run::close_stdin() {
	_stdin_keep_open = false;
	if (_in >= 0 && !stdin_pending())
		close_in();
}

void run_blocking(const run_spec& spec, ::lesh::runtime::shell_state& shell, run_outcome& into) {
	child_run child;
	if (!child.start(spec, shell, into))
		return;
	// CTRL-C (#314). The child has a group of its own, so the terminal's
	// SIGINT reaches only the shell, whose handler notes it; the run is
	// interrupted from here, as the loop interrupts a binding's. A child that
	// shares the shell's group - a tty child, or any child of a shell that does
	// not catch SIGINT (#317) - got the Ctrl-C itself.
	::lesh::runtime::signal_state& signals = shell.signals();
	bool interrupted = false;
	while (!child.service(into)) {
		if (child.own_group() && !interrupted && signals.pending(SIGINT)) {
			interrupted = true;
			child.interrupt(into);
			continue;
		}
		struct pollfd fds[3];
		nfds_t n = 0;
		for (const int fd : {child.out_fd(), child.err_fd()})
			if (fd >= 0)
				fds[n++] = {fd, POLLIN, 0};
		if (child.in_fd() >= 0)
			fds[n++] = {child.in_fd(), POLLOUT, 0};
		int timeout = 50;   // the reap has no descriptor; poll it
		if (const auto due = child.deadline()) {
			const auto left = std::chrono::ceil<std::chrono::milliseconds>(*due - child_run::clock::now());
			timeout = static_cast<int>(std::max<long long>(0, std::min<long long>(timeout, left.count())));
		}
		(void)::poll(fds, n, timeout);
	}
	// What the shell still owes the Ctrl-C is what it owes a foreground
	// command's: a child that died of it leaves it pending, so a script's loop
	// or the rest of the line is abandoned and an INT trap runs; one that
	// caught it and exited answered it.
	if (interrupted && into.signal != SIGINT)
		signals.discard_pending(SIGINT);
}

} // namespace lesh::lua
