// zsh/zpty's `zpty` (#347): a command on a terminal of its own, for plugins
// that run work beside the prompt (zsh-async) and scripts that need a tty.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/signals.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"zpty"};

struct pty_command {
	tl::small_string name;
	tl::vector<tl::small_string> words;
	pid_t pid = -1;
	int fd = -1;
	int kept = -1;       // a byte `finished` had to read to learn the answer
	tl::string partial;  // what a pattern has not matched yet
	bool echo = false;
	bool nonblocking = false;
	bool done = false;
};

struct pty_table {
	tl::vector<pty_command> commands;
	tl::vector<pid_t> hung_up;  // deleted, and not waited for yet
};
// Null until the first `zpty`.
pty_table* g_ptys = nullptr;

struct zpty_options {
	bool echo = false, nonblocking = false, remove = false, list = false, no_newline = false,
	     read = false, write = false, test = false, match = false;
};

bool is_gone(pid_t pid) noexcept {
	const pid_t reaped = ::waitpid(pid, nullptr, WNOHANG);
	return reaped == pid || (reaped < 0 && errno == ECHILD && ::kill(pid, 0) < 0);
}

// macOS holds a process that exits until what it wrote to its terminal is read,
// and on every system the terminal is closed a moment before the process is
// gone. `finished` waits such a moment out rather than call the command alive.
template <typename Until>
bool wait_out_exit(const pty_command& p, Until until) {
	for (int i = 0; i < 1000; ++i) {
		if (until())
			return true;
		if (!process_is_exiting(p.pid))
			return until();
		(void)::poll(nullptr, 0, 1);
	}
	return false;
}

void reap_hung_up() {
	auto& pids = g_ptys->hung_up;
	pids.erase(std::remove_if(pids.begin(), pids.end(), is_gone), pids.end());
}

// Whether the command has ended and all it wrote was read. A terminal cannot
// say so without a read, so a byte that arrives is kept.
bool finished(pty_command& p) {
	if (p.kept != -1 || p.done)
		return p.done;
	const auto readable = [&p] {
		pollfd one{p.fd, POLLIN, 0};
		return ::poll(&one, 1, 0) > 0;
	};
	if (!wait_out_exit(p, readable))
		return false;
	char c = '\0';
	if (::read(p.fd, &c, 1) == 1)
		p.kept = static_cast<unsigned char>(c);
	else if (wait_out_exit(p, [&p] { return is_gone(p.pid); })) {
		p.done = true;
		(void)::close(p.fd);
		p.fd = -1;
	}
	return p.done;
}

pty_command* find(std::string_view name) noexcept {
	if (g_ptys != nullptr)
		for (pty_command& p : g_ptys->commands)
			if (p.name.view() == name)
				return &p;
	return nullptr;
}

void remove(pty_command* p) {
	if (p->fd >= 0)
		(void)::close(p->fd);
	(void)::kill(-p->pid, SIGHUP);
	if (!is_gone(p->pid))
		g_ptys->hung_up.push_back(p->pid);
	g_ptys->commands.erase(p);
}

// The two ends of a new terminal, the echo off unless `echo`. -1 and errno
// when there is none.
int open_terminal(bool echo, int& slave) {
	const int opened = ::posix_openpt(O_RDWR | O_NOCTTY);
	if (opened < 0)
		return -1;
	const int master = ::fcntl(opened, F_DUPFD_CLOEXEC, 10);
	(void)::close(opened);
	const char* name = nullptr;
	if (master < 0 || ::grantpt(master) != 0 || ::unlockpt(master) != 0 ||
	    (name = ::ptsname(master)) == nullptr ||
	    (slave = ::open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) {
		const int error = errno;
		if (master >= 0)
			(void)::close(master);
		errno = error;
		return -1;
	}
	termios modes{};
	if (!echo && ::tcgetattr(slave, &modes) == 0) {
		modes.c_lflag &= ~static_cast<tcflag_t>(ECHO);
		(void)::tcsetattr(slave, TCSANOW, &modes);
	}
	winsize size{};
	for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
		if (::ioctl(fd, TIOCGWINSZ, &size) == 0) {
			(void)::ioctl(slave, TIOCSWINSZ, &size);
			break;
		}
	return master;
}

int start(shell_state& state, std::string_view name, char** words, const zpty_options& o,
          pid_t (*fork)(void*), void (*child)(void*, std::string_view), void* ctx) {
	if (find(name) != nullptr) {
		report_zsh(kWho, "pty command name already used: %.*s", static_cast<int>(name.size()),
		           name.data());
		return 1;
	}
	int slave = -1;
	int master = open_terminal(o.echo, slave);
	// Under load macOS now and then has no such device (-6, ENXIO negated) for the
	// terminal it has just made. The next one is fine.
	for (int i = 0; i < 10 && master < 0 && (errno == ENXIO || errno == -ENXIO); ++i)
		master = open_terminal(o.echo, slave);
	if (master < 0) {
		report_zsh_reason(kWho, "can't open pseudo terminal", errno);
		return 1;
	}
	// Whoever closes the terminal last waits, on macOS, up to 0.6 s for its output
	// to be read and then drops it. A command that ended before this shell closed
	// its end left that to the shell, which was to do the reading: so the command
	// starts when the pipe `closed` says the shell's end is gone.
	int closed[2] = {-1, -1};
	std::fflush(nullptr);
	const pid_t pid = ::pipe(closed) == 0 ? fork(ctx) : -1;
	if (pid < 0) {
		report_zsh_reason(kWho, "can't create pty command", errno);
		for (const int fd : {master, slave, closed[0], closed[1]})
			if (fd >= 0)
				(void)::close(fd);
		return 1;
	}
	if (pid == 0) {
		(void)::close(closed[1]);
		char none = '\0';
		while (::read(closed[0], &none, 1) < 0 && errno == EINTR) {
		}
		(void)::close(closed[0]);
		(void)::setsid();
		(void)::ioctl(slave, TIOCSCTTY, 0);
		for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
			(void)::dup2(slave, fd);
		if (slave > STDERR_FILENO)
			(void)::close(slave);
		(void)::close(master);
		if (g_ptys != nullptr) {
			for (const pty_command& p : g_ptys->commands)
				if (p.fd >= 0)
					(void)::close(p.fd);
			g_ptys->commands.clear();
			g_ptys->hung_up.clear();
		}
		tl::string source;
		for (char** word = words; *word != nullptr; ++word) {
			if (word != words)
				source += ' ';
			source.append(state.argument(*word));
		}
		child(ctx, source.view());
		_exit(1);  // `child` does not return
	}
	(void)::close(slave);
	(void)::close(closed[0]);
	(void)::close(closed[1]);
	if (o.nonblocking)
		(void)::fcntl(master, F_SETFL, O_NONBLOCK);
	if (g_ptys == nullptr)
		g_ptys = tl::make<pty_table>();
	pty_command p;
	p.name = tl::small_string{name};
	for (char** word = words; *word != nullptr; ++word)
		p.words.emplace_back(state.argument(*word));
	p.pid = pid;
	p.fd = master;
	p.echo = o.echo;
	p.nonblocking = o.nonblocking;
	g_ptys->commands.push_back(std::move(p));
	char number[16];
	const int n = std::snprintf(number, sizeof number, "%d", master);
	(void)state.set("REPLY", {number, static_cast<size_t>(n)});
	return 0;
}

int read_command(shell_state& state, pty_command& p, char** args, const zpty_options& o) {
	const char* const name = args[0];
	const char* const pattern = name != nullptr ? args[1] : nullptr;
	if (pattern != nullptr && args[2] != nullptr) {
		report_zsh(kWho, "too many arguments");
		return 1;
	}
	const auto dialect =
		static_cast<uint8_t>(zsh_opt::pattern_dialect(state.opts().flags) | pattern_groups |
	                         pattern_numeric);
	const prepared_pattern until = prepare_pattern(pattern != nullptr ? state.argument(pattern) : std::string_view{}, dialect);
	std::fflush(stdout);
	tl::string text = std::move(p.partial);
	p.partial = tl::string{};
	bool matched = false;
	bool would_block = false;
	for (;;) {
		char c = '\0';
		if (o.test && p.kept == -1) {
			pollfd one{p.fd, POLLIN, 0};
			if (::poll(&one, 1, 0) <= 0)
				break;
		}
		if (p.kept == -1) {
			ssize_t got = 0;
			const byte_read over = read_some(state, p.fd, &c, 1, got);
			if (over == byte_read::left)
				return state.last_status();
			if (over == byte_read::interrupted)
				return 128 + SIGINT;
			if (got <= 0) {
				would_block = got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
				(void)finished(p);
				break;
			}
		} else {
			c = static_cast<char>(p.kept);
			p.kept = -1;
		}
		text += c;
		if (pattern != nullptr) {
			matched = pattern_match(until, text.view());
			if (matched)
				break;
		} else if (name != nullptr && c == '\n') {
			break;
		} else if (name == nullptr && text.size() >= 4096) {
			(void)std::fwrite(text.data(), 1, text.size(), stdout);
			text.clear();
			matched = true;  // something was read
		}
	}
	const bool any = !text.empty() || matched;
	if (pattern != nullptr && !matched && would_block) {
		p.partial = std::move(text);
		return 1;
	}
	if (name == nullptr) {
		(void)std::fwrite(text.data(), 1, text.size(), stdout);
	} else if (!state.set(name, text.view())) {
		shell_state::report_readonly(kWho, name);
		return 1;
	}
	return any && (pattern == nullptr || matched || !o.match) ? 0 : p.done ? 2 : 1;
}

// All of `text` to the command; what it returns when nothing got through.
int send(pty_command& p, std::string_view text, bool& any) {
	while (!text.empty()) {
		const ssize_t n = ::write(p.fd, text.data(), text.size());
		if (n > 0) {
			any = true;
			text.remove_prefix(static_cast<size_t>(n));
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			break;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else if (n < 0 || finished(p)) {
			break;
		}
	}
	return any ? 0 : finished(p) ? 2 : 1;
}

int write_command(shell_state& state, pty_command& p, char** args, bool newline) {
	bool any = false;
	if (*args == nullptr) {
		char block[4096];
		for (;;) {
			ssize_t got = 0;
			const byte_read over = read_some(state, STDIN_FILENO, block, sizeof block, got);
			if (over == byte_read::left)
				return state.last_status();
			if (over == byte_read::interrupted)
				return 128 + SIGINT;
			if (got <= 0)
				return any ? 0 : 1;
			if (const int status = send(p, {block, static_cast<size_t>(got)}, any); status != 0)
				return status;
		}
	}
	tl::string text;
	for (char** word = args; *word != nullptr; ++word) {
		if (word != args)
			text += ' ';
		text.append(state.argument(*word));
	}
	if (newline)
		text += '\n';
	return send(p, text.view(), any);
}

void list(shell_state& state, bool as_commands) {
	if (g_ptys == nullptr)
		return;
	output_sink out{state.captured_output()};
	for (pty_command& p : g_ptys->commands) {
		if (as_commands) {
			out.put("zpty ");
			if (p.echo)
				out.put("-e ");
			if (p.nonblocking)
				out.put("-b ");
			out.put(p.name.view());
		} else {
			if (finished(p)) {
				out.put("(finished) ");
			} else {
				char pid[24];
				out.put({pid, static_cast<size_t>(std::snprintf(pid, sizeof pid, "(%d) ", p.pid))});
			}
			out.put(p.name.view());
			out.put(':');
		}
		for (const auto& word : p.words) {
			out.put(' ');
			put_zsh_quoted(out, word.view());
		}
		out.put('\n');
	}
}

} // namespace

void forget_ptys() noexcept {
	g_ptys = nullptr;
}

int run_zpty(shell_state& state, char** argv, pid_t (*fork)(void*), void (*child)(void*, std::string_view), void* ctx) {
	zpty_options o;
	char** args = argv + 1;
	for (; *args != nullptr && (*args)[0] == '-' && (*args)[1] != '\0'; ++args) {
		if (std::strcmp(*args, "--") == 0) {
			++args;
			break;
		}
		for (const char* c = *args + 1; *c != '\0'; ++c) {
			switch (*c) {
				case 'e': o.echo = true; break;
				case 'b': o.nonblocking = true; break;
				case 'd': o.remove = true; break;
				case 'L': o.list = true; break;
				case 'n': o.no_newline = true; break;
				case 'r': o.read = true; break;
				case 'w': o.write = true; break;
				case 't': o.test = true; break;
				case 'm': o.match = true; break;
				default: report_zsh(kWho, "bad option: -%c", *c); return 1;
			}
		}
	}
	const bool starts = o.echo || o.nonblocking;
	if ((o.read && o.write) || ((o.read || o.write) && (o.remove || starts || o.list)) ||
	    (o.write && (o.test || o.match)) ||
	    (o.no_newline && (starts || o.read || o.test || o.remove || o.list || o.match)) ||
	    (o.remove && (starts || o.list || o.test || o.match)) || (o.list && (starts || o.match))) {
		report_zsh(kWho, "illegal option combination");
		return 1;
	}
	if (g_ptys != nullptr && !g_ptys->hung_up.empty())
		reap_hung_up();
	if (o.read || o.write || (o.test && !o.remove)) {
		if (*args == nullptr) {
			report_zsh(kWho, "missing pty command name");
			return 1;
		}
		pty_command* const p = find(*args);
		if (p == nullptr) {
			report_zsh(kWho, "no such pty command: %s", *args);
			return 1;
		}
		if (!o.read && !o.write)
			return finished(*p) ? 1 : 0;
		if (p->done)
			return 2;
		return o.read ? read_command(state, *p, args + 1, o)
		              : write_command(state, *p, args + 1, !o.no_newline);
	}
	if (o.remove) {
		if (*args == nullptr && g_ptys != nullptr)
			while (!g_ptys->commands.empty())
				remove(&g_ptys->commands.back());
		int status = 0;
		for (; *args != nullptr; ++args) {
			if (pty_command* const p = find(*args)) {
				remove(p);
			} else {
				report_zsh(kWho, "no such pty command: %s", *args);
				status = 1;
			}
		}
		return status;
	}
	if (*args != nullptr) {
		if (args[1] == nullptr) {
			report_zsh(kWho, "missing command");
			return 1;
		}
		return start(state, *args, args + 1, o, fork, child, ctx);
	}
	list(state, o.list);
	return 0;
}

} // namespace lesh::runtime
