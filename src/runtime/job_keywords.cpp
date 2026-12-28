// zsh's and bash's job keywords: `time`, `coproc`, and the disowning `&|`.
//
// Nothing here is reached unless the tree holds one of them: the dispatch in
// run_node has a case per node kind, and the async paths test one bit.

#include "runtime/executor.h"

#include "runtime/diagnostic.h"
#include "runtime/job_report.h"
#include "runtime/zsh_options.h"
#include "leshtl/decimal.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <tuple>

#include <cstdio>
#include <ctime>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace lesh::runtime {

using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::tree;

namespace {

// When this shell began, for a bare `time`: set by the first executor.
timespec g_shell_started{};

double seconds_of(const timeval& tv) noexcept {
	return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

double seconds_between(const timespec& from, const timespec& to) noexcept {
	return static_cast<double>(to.tv_sec - from.tv_sec) +
	       static_cast<double>(to.tv_nsec - from.tv_nsec) / 1e9;
}

timespec now() noexcept {
	timespec ts{};
	::clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts;
}

int64_t max_rss_kb(long raw) noexcept {
#ifdef __APPLE__
	return raw / 1024;  // bytes on Darwin, kilobytes elsewhere
#else
	return raw;
#endif
}

// The counters a report names, as the change from `before` to `after`.
void add_usage(time_report& r, const rusage& before, const rusage& after) noexcept {
	r.user += seconds_of(after.ru_utime) - seconds_of(before.ru_utime);
	r.system += seconds_of(after.ru_stime) - seconds_of(before.ru_stime);
	if (max_rss_kb(after.ru_maxrss) > r.max_rss_kb)
		r.max_rss_kb = max_rss_kb(after.ru_maxrss);
	r.shared_text += after.ru_ixrss - before.ru_ixrss;
	r.unshared += (after.ru_idrss + after.ru_isrss) - (before.ru_idrss + before.ru_isrss);
	r.swaps += after.ru_nswap - before.ru_nswap;
	r.major_faults += after.ru_majflt - before.ru_majflt;
	r.minor_faults += after.ru_minflt - before.ru_minflt;
	r.inputs += after.ru_inblock - before.ru_inblock;
	r.outputs += after.ru_oublock - before.ru_oublock;
	r.received += after.ru_msgrcv - before.ru_msgrcv;
	r.sent += after.ru_msgsnd - before.ru_msgsnd;
	r.signals += after.ru_nsignals - before.ru_nsignals;
	r.voluntary += after.ru_nvcsw - before.ru_nvcsw;
	r.involuntary += after.ru_nivcsw - before.ru_nivcsw;
}

void write_report(const tl::string& text) noexcept {
	std::fflush(stdout);
	std::fwrite(text.data(), 1, text.size(), stderr);
	std::fflush(stderr);
}

} // namespace

void note_shell_started() noexcept {
	if (g_shell_started.tv_sec == 0 && g_shell_started.tv_nsec == 0)
		g_shell_started = now();
}

// `time pipeline`: the pipeline runs as it would have, and its status is the
// keyword's; the report goes to standard error afterwards. The shell's own CPU
// time is counted with its children's, so a builtin or a function reports
// what it cost - zsh reports nothing for one, bash counts the shell too.
namespace {
// Whether zsh's `time` has nothing to say about `n` (#379): zsh times a job,
// and a builtin, a function, a brace group or any other compound command run
// in the shell itself is no job. A subshell and a pipeline are, and so is a
// simple command that is neither a builtin nor a function - or whose name
// only expansion can tell.
bool runs_in_shell(const shell_state& state, const tree& t, node_index n) noexcept {
	const node& self = t[n];
	switch (self.kind) {
		case node_kind::subshell:
		case node_kind::pipeline:
			return false;
		case node_kind::negation:
			return self.children_count != 0 && runs_in_shell(state, t, t.child_of(self, 0));
		case node_kind::simple_command:
			break;
		default:
			return true;
	}
	const bool zsh = state.opts().on(zsh_opt::opt::zshexpansion);
	bool modified = false;
	bool runs_program = false;  // behind zsh's `command`
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& w = t[t.child_of(self, i)];
		if (w.kind != node_kind::word)
			continue;
		const syntax::token& first = t.token_at(w.first_token);
		if (w.first_token != w.last_token || (first.flags & syntax::flag_literal) == 0)
			return false;
		const std::string_view name = t.text_of_token(first);
		// `command -v` is the builtin, and `command` else runs a program,
		// whatever has its name.
		if (runs_program)
			return name.starts_with('-') && name.find_first_of("vV") != std::string_view::npos;
		if (zsh && (name == "exec" || state.lookup_function(name) != nullptr))
			return true;
		if (zsh && name == "command" && !state.opts().on(zsh_opt::opt::posixbuiltins)) {
			runs_program = true;
			continue;
		}
		// The precommand modifiers that still run a command: what follows
		// them decides.
		if (name == "command" || name == "noglob" || name == "nocorrect" || name == "exec" ||
		    name == "-") {
			modified = true;
			continue;
		}
		if (!modified && state.lookup_function(name) != nullptr)
			return true;
		return classify_builtin(state, name) != builtin_kind::none;
	}
	// Only assignments and redirections: nothing is run.
	return true;
}
} // namespace

int tree_walking_executor::run_timed(const tree& t, node_index n) {
	const node& self = t[n];
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (self.children_count == 0 && !bash) {
		report_shell_times();
		return 0;
	}
	if (!bash && _state.current_emulation().shell != emulation::sh &&
	    runs_in_shell(_state, t, t.child_of(self, 0)))
		return run_operand(t, t.child_of(self, 0));
	rusage self_before{};
	rusage children_before{};
	::getrusage(RUSAGE_SELF, &self_before);
	::getrusage(RUSAGE_CHILDREN, &children_before);
	const timespec started = now();
	const int status = self.children_count == 0 ? 0 : run_operand(t, t.child_of(self, 0));
	const timespec finished = now();
	rusage self_after{};
	rusage children_after{};
	::getrusage(RUSAGE_SELF, &self_after);
	::getrusage(RUSAGE_CHILDREN, &children_after);

	time_report r;
	r.elapsed = seconds_between(started, finished);
	add_usage(r, self_before, self_after);
	add_usage(r, children_before, children_after);

	tl::string text;
	if (bash) {
		std::string_view format = kBashTimeFormat;
		if ((self.aux & syntax::kTimePosix) != 0)
			format = kBashPosixTimeFormat;
		else if (std::string_view set; _state.lookup("TIMEFORMAT", set))
			format = set;
		// A set but empty TIMEFORMAT reports nothing at all.
		if (format.empty())
			return status;
		if (!format_bash_time(format, r, text)) {
			report("%.*s", static_cast<int>(text.size()), text.data());
			return status;
		}
	} else {
		std::string_view format = kZshTimeFormat;
		if (std::string_view set; _state.lookup("TIMEFMT", set))
			format = set;
		format_zsh_time(format, r, t.text_of(t[t.child_of(self, 0)]), text);
	}
	write_report(text);
	return status;
}

// zsh's bare `time`: what the shell and its children have used so far, against
// the time since the shell began.
void tree_walking_executor::report_shell_times() {
	std::string_view format = kZshTimeFormat;
	if (std::string_view set; _state.lookup("TIMEFMT", set))
		format = set;
	const double elapsed = seconds_between(g_shell_started, now());
	const rusage zero{};
	tl::string text;
	for (const int who : {RUSAGE_SELF, RUSAGE_CHILDREN}) {
		rusage usage{};
		::getrusage(who, &usage);
		time_report r;
		r.elapsed = elapsed;
		add_usage(r, zero, usage);
		format_zsh_time(format, r, who == RUSAGE_SELF ? "shell" : "children", text);
	}
	write_report(text);
}

namespace {

// A descriptor moved above the ones a script names, close-on-exec, as zsh
// keeps a coprocess's: a command the shell runs later must not hold the pipe.
int move_high(int fd) noexcept {
	const int high = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
	::close(fd);
	return high;
}

void close_if_open(int& fd) noexcept {
	if (fd >= 0)
		::close(fd);
	fd = -1;
}

} // namespace

// zsh's `coproc pipeline` and bash's `coproc [NAME] command`: the command runs
// in the background with its standard input and output each a pipe to this
// shell. zsh reaches them through `>&p`, `<&p`, `print -p` and `read -p`, and
// a new coprocess closes the last one's; bash names them in the array NAME
// (COPROC by default), output first, with the pid in NAME_PID.
int tree_walking_executor::run_coproc(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 2;
	// A process of its own, and the subshell's (#331 phase 4).
	if (lazy_layer() && fork_out_of_layer(shell_state::unscoped::process)) [[unlikely]]
		return 0;
	// A script that went on would print to the coprocess that is not there, and
	// die of SIGPIPE. zsh's ends at once: no `eval` stops it, and neither an
	// always block nor the EXIT trap runs. A prompt gives up the line.
	const auto failed = [&] {
		if (!_state.like_zsh() || interrupted_at_the_keyboard())
			return 1;
		if (_state.interactive())
			return abort_to_eval();
		_exit_requested = _exit_called = _skips_exit_trap = true;
		_state.set_last_status(1);
		return 1;
	};
	int to_child[2] = {-1, -1};
	int from_child[2] = {-1, -1};
	if (::pipe(to_child) == -1 || ::pipe(from_child) == -1) {
		report("coproc: pipe: %s", std::strerror(errno));
		close_if_open(to_child[0]);
		close_if_open(to_child[1]);
		return failed();
	}
	shell_state::coprocess_fds& fds = _state.coprocess();
	std::fflush(nullptr);
	const pid_t pid = fork_child();
	if (pid == -1) {
		report_no_process(errno);
		for (int* fd : {&to_child[0], &to_child[1], &from_child[0], &from_child[1]})
			close_if_open(*fd);
		return failed();
	}
	if (pid == 0) {
		const bool controlled = _state.forms_process_groups();
		join_job(0, /*foreground=*/false, 0);
		_state.enter_subshell();
		if (!controlled)
			_state.signals().ignore_interrupts_for_async();
		::dup2(to_child[0], STDIN_FILENO);
		::dup2(from_child[1], STDOUT_FILENO);
		for (int* fd : {&to_child[0], &to_child[1], &from_child[0], &from_child[1], &fds.read,
		                &fds.write})
			close_if_open(*fd);
		_exit_trap_ran = false;
		claim_last_command(t, t.child_of(self, 0));
		int status = run_node(t, t.child_of(self, 0));
		int from_trap = 0;
		if (run_exit_trap(from_trap))
			status = from_trap;
		std::fflush(nullptr);
		_exit(status);
	}
	place_in_group(pid, pid);
	::close(to_child[0]);
	::close(from_child[1]);
	// The previous coprocess's ends are the parent's when a layer started this
	// one (#331): they come back at its boundary.
	if (in_layer()) [[unlikely]] {
		for (const int fd : {fds.read, fds.write})
			if (fd >= 0)
				(void)save_fd_for_layer(fd);
	}
	close_if_open(fds.read);
	close_if_open(fds.write);
	fds.read = move_high(from_child[0]);
	fds.write = move_high(to_child[1]);
	start_job(t, n, {&pid, 1});
	const tl::decimal digits{pid};
	std::ignore = _state.set("!", digits);
	if (_state.current_emulation().shell == emulation::bash) {
		const std::string_view name = self.aux == syntax::kCoprocUnnamed
		                                  ? std::string_view{"COPROC"}
		                                  : t.text_of_token(t.token_at(self.aux));
		const tl::decimal read_fd{fds.read};
		const tl::decimal write_fd{fds.write};
		const std::string_view pair[2] = {read_fd, write_fd};
		tl::string pid_name{name};
		pid_name.append("_PID");
		if (!_state.set_array(name, pair) || !_state.set(pid_name.view(), digits))
			return 1;
	}
	return 0;
}

} // namespace lesh::runtime
