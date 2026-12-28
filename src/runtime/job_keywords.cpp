// zsh's and bash's job keywords: `time`, `coproc`, and the disowning `&|`.
//
// Nothing here is reached unless the tree holds one of them: the dispatch in
// run_node has a case per node kind, and the async paths test one bit.

#include "runtime/executor.h"

#include "runtime/diagnostic.h"
#include "runtime/job_report.h"
#include "leshtl/vector.h"
#include "runtime/zsh_options.h"
#include "syntax/deparse.h"
#include "leshtl/decimal.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <tuple>
#include <utility>

#include <cstdio>
#include <ctime>
#ifdef __APPLE__
#include <sys/event.h>
#endif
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

namespace {
// A `( )`, one with redirections behind it as well.
bool is_subshell(const tree& t, node_index n) noexcept {
	return t[n].kind == node_kind::subshell ||
	       (t[n].kind == node_kind::brace_group && t[n].children_count != 0 &&
	        t[t.child_of(t[n], 0)].kind == node_kind::subshell);
}
} // namespace

// What run_timed_zsh measures: the pipeline's stages, as they end.
struct tree_walking_executor::timed_job {
	timespec started{};
	rusage children{};  // what the children had used when the last stage was over
	tl::vector<time_report> stages;
	bool last_is_process = false;
};

// Command `n` is about to be a process, so it has a line in the report.
void tree_walking_executor::timed_process(const tree& t, node_index n) noexcept {
	if (is_timed(t, n))
		_timed_node = syntax::no_node;
	else if (_timed_tree == &t && _stage_tree == &t && _stage_command == n)
		_timed->last_is_process = true;
}

// Stage `stage` is over and waited for.
void tree_walking_executor::timed_stage_over(size_t stage) {
	timed_job& job = *_timed;
	while (job.stages.size() <= stage)
		job.stages.push_back({});
	rusage children{};
	::getrusage(RUSAGE_CHILDREN, &children);
	time_report& r = job.stages[stage];
	r.elapsed = seconds_between(job.started, now());
	add_usage(r, job.children, children);
	job.children = children;
}

// Waits for the stages of a timed pipeline as they end, so that each has its own
// time. An interactive shell without job control waits in their order instead: its
// loop may have to run meanwhile, and `reap` knows how. With job control it is
// await_stages that waits. A pid of 0 is a stage that is over.
void tree_walking_executor::await_timed(std::span<const pid_t> pids, std::span<int> ended) {
	tl::arena_array<bool> settled{_pool, pids.size()};
	size_t left = 0;
	for (const pid_t pid : pids) {
		settled.push(pid <= 0);
		left += pid > 0 ? 1 : 0;
	}
	const auto finish = [&](size_t which) {
		(void)reap(pids[which], 0, &ended[which]);
		settled[which] = true;
		--left;
		timed_stage_over(which);
	};
#ifdef __APPLE__
	const int queue = _state.interactive() ? -1 : ::kqueue();
	if (queue >= 0) {
		for (size_t i = 0; i < pids.size(); ++i) {
			if (settled[i])
				continue;
			struct kevent64_s ask {};
			EV_SET64(&ask, static_cast<uint64_t>(pids[i]), EVFILT_PROC, EV_ADD | EV_ONESHOT,
			         NOTE_EXIT, 0, 0, 0, 0);
			// Refused for one that has ended, or has begun to: `reap` hardly waits.
			if (::kevent64(queue, &ask, 1, nullptr, 0, 0, nullptr) != 0)
				finish(i);
		}
		while (left > 0) {
			struct kevent64_s event {};
			if (::kevent64(queue, nullptr, 0, &event, 1, 0, nullptr) != 1)
				break;  // a signal, which `reap` answers
			for (size_t i = 0; i < pids.size(); ++i)
				if (!settled[i] && static_cast<uint64_t>(pids[i]) == event.ident)
					finish(i);
		}
		::close(queue);
	}
#endif
	for (size_t i = 0; i < pids.size(); ++i)
		if (!settled[i])
			finish(i);
}

// A line for every stage that was a process. The last one in the shell was none,
// but for a `( )`.
void tree_walking_executor::report_timed_stages(const tree& t, node_index n, bool last_in_shell) {
	if (_aborting)
		return;  // a bad pattern in the last stage ends the line, and zsh's report
	std::string_view format = kZshTimeFormat;
	if (std::string_view set; _state.lookup("TIMEFMT", set))
		format = set;
	timed_job& job = *_timed;
	const uint32_t count = t[n].children_count;
	while (job.stages.size() < count)
		job.stages.push_back({});
	tl::string text;
	tl::string name;
	for (uint32_t i = 0; i < count; ++i) {
		const node_index stage = t.child_of(t[n], i);
		if (last_in_shell && i + 1 == count && !job.last_is_process && !is_subshell(t, stage))
			break;
		name.clear();
		syntax::deparse_job(name, t, stage);
		format_zsh_time(format, job.stages[i], name.view(), text);
	}
	write_report(text);
}

// zsh's `time pipeline`. zsh times a job (#379): a program, a `( )`, or the
// processes of a pipeline, each on a line of its own (#511). A builtin, a function
// and any other command run in the shell are no job, and nothing is said of them.
//
// They run all the same. zsh 5.9 does not run what it calls simple (`time x=1`,
// `time (( n++ ))`, a loop of these) and answers 0, but on lines 2, 34, 66, ...
// of a text it does: nothing a script can rely on, and lesh loses no command.
int tree_walking_executor::run_timed_zsh(const tree& t, node_index n) {
	const node_index operand = t.child_of(t[n], 0);
	node_index timed = operand;
	while (t[timed].kind == node_kind::negation && t[timed].children_count != 0)
		timed = t.child_of(t[timed], 0);
	timed_job job;
	job.started = now();
	rusage self_before{};
	::getrusage(RUSAGE_SELF, &self_before);
	::getrusage(RUSAGE_CHILDREN, &job.children);
	timed_job* const outer = std::exchange(_timed, &job);
	const tree* const outer_tree = std::exchange(_timed_tree, &t);
	const node_index outer_node = std::exchange(_timed_node, timed);
	const int status = run_operand(t, operand);
	const bool was_process = _timed_node != timed;
	_timed = outer;
	_timed_tree = outer_tree;
	_timed_node = outer_node;
	if (!was_process && !is_subshell(t, timed))
		return status;
	time_report r;
	r.elapsed = seconds_between(job.started, now());
	rusage self_after{};
	rusage children_after{};
	::getrusage(RUSAGE_SELF, &self_after);
	::getrusage(RUSAGE_CHILDREN, &children_after);
	add_usage(r, self_before, self_after);
	add_usage(r, job.children, children_after);
	std::string_view format = kZshTimeFormat;
	if (std::string_view set; _state.lookup("TIMEFMT", set))
		format = set;
	tl::string name;
	syntax::deparse_job(name, t, timed);
	tl::string text;
	format_zsh_time(format, r, name.view(), text);
	write_report(text);
	return status;
}

// `time pipeline`: the pipeline runs as it would have, and its status is the
// keyword's; the report goes to standard error afterwards. The shell's own CPU
// time is counted with its children's, so a builtin or a function reports
// what it cost, as in bash. zsh's is run_timed_zsh.
int tree_walking_executor::run_timed(const tree& t, node_index n) {
	const node& self = t[n];
	const bool bash = _state.current_emulation().shell == emulation::bash;
	if (self.children_count == 0 && !bash) {
		report_shell_times();
		return 0;
	}
	if (!bash && _state.current_emulation().shell != emulation::sh)
		return run_timed_zsh(t, n);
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
