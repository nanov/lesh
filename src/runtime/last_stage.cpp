// The last stage of a pipeline typed at a prompt, run by the shell (#523).
//
// `echo a | read x` sets x at a prompt as it does in a script (#399). The stages
// before the last one are a job of processes in a group of their own, with the
// terminal, and the shell runs the last one behind them:
//
//   - THE TERMINAL is the group's while one of its processes is left, and the
//     shell's after that. A read of the shell's own from the terminal
//     (`read y </dev/tty`, `vared`) has it for its length (stage_terminal).
//   - A CTRL-C goes to the group. The shell hears of it from a process that
//     died of it, and its own stage ends as if the key had come to it: 130, and
//     the line is abandoned. One that catches the key and ends as it likes
//     (`ping`) leaves the stage to read what it still said. One that catches it
//     and goes on tells the shell nothing: a loop that reads it goes on too,
//     where a stage of its own process died of the key. Ctrl-Z stops them.
//   - A CTRL-Z stops the group. When every process left of it has stopped, the
//     shell forks where it is, inside `read` or between two commands. The CHILD
//     joins the group, stops, and is the job's last stage from then on: `fg`
//     and `bg` find what they would have found had the stage been a process all
//     along. The shell keeps the variables as they were and abandons the line.
//
//   - A PROGRAM the stage starts, and a `( )`, joins the group while one of its
//     processes is left, as in zsh, and all of them are one job: a key comes to
//     the program and to them. Stopped with it, they are one entry of `jobs`, and
//     what is left of the stage and of the line waits in a child for the program
//     alone (suspend_stage_in_program): the others may be waiting for the stage to
//     read. So does whatever else the stage forks, the child of a `$( )` and the
//     program of a trap: nothing takes the terminal from the producers. Nothing
//     stops in those, and the Ctrl-Z is answered once they are over.
//   - A BUILTIN OF LESHNICI'S that would read the pipe or the terminal is a child in
//     the group. The others run in the shell, and it asks them to end or to stop
//     when the producers did (look_in_utility).
//
// With no producer left a program is a job of its own, as one typed at the prompt,
// and is forked as that is (#532). Keeping the last producer unreaped, so that its
// group could still be joined by a spawn, loses keys: one that comes to a group with
// no living process, between tcsetpgrp and the spawn, is seen by nobody.
//
// A KEY CAN BE LOST in two places, and typed again it works:
//
//   - in a producer's exec, a Ctrl-Z: Darwin drops a SIGTSTP that comes to a process
//     in the middle of it (75 of 900 sent within 1.5 ms of the fork by a C program
//     without a shell, so about 0.13 ms; SIGINT 0 of 600). It can stop the shell's
//     stage and not the producer, or neither;
//   - at the end of the last producer, a Ctrl-Z and a Ctrl-C: from its exit until the
//     shell has heard of it and taken the terminal, 0.65 ms in the middle and 4.3 at
//     the most of 100. The key goes to a group in which nobody can take it, and
//     leaves no trace: no event, no signal in the status, nothing on the terminal but
//     the echo. A stage that reads to the end of its input has waited for the
//     producer there (stage_input_ended); one that computes goes on. zsh loses both
//     keys there as well.
//
// Whether the shell runs a stage is decided before anything forks
// (stage_runs_at_prompt): all that a script's shell runs, but for `exec cmd` and
// leshnici's builtins (stage_wants_process).

#include "runtime/executor.h"

#include "runtime/builtins.h"
#include "runtime/jobs.h"
#include "runtime/signals.h"
#include "syntax/deparse.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <iterator>

#include <sys/wait.h>
#include <unistd.h>

namespace lesh::runtime {
namespace {

using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::tree;

// What a wait answers for a child the kernel no longer knows.
constexpr int kNoChild = 127 << 8;
// What came to two processes within it was one key.
constexpr auto kOneKey = std::chrono::seconds{keyboard_relay::kHandoffBound};
// How long a producer may take to die of a key. Known to have died later than this
// after a program joined its group, it had a key the program had too. Within it a
// key typed after the join comes to the program twice: to many the second Ctrl-C
// means "at once", so it is short.
constexpr auto kDying = std::chrono::milliseconds{50};

[[nodiscard]] bool stopped_by_the_terminal(int wait_status) noexcept {
	return WIFSTOPPED(wait_status) &&
	       (WSTOPSIG(wait_status) == SIGTTIN || WSTOPSIG(wait_status) == SIGTTOU);
}

} // namespace

// A simple command first, by its name: that is what `a | b` of two programs is,
// and all it pays.
bool tree_walking_executor::stage_runs_at_prompt(const tree& t, node_index stage) const {
	if (!last_stage_in_shell(t, stage) || stage_wants_process(t, stage) || !_state.like_zsh() ||
	    !_state.opts().on(zsh_opt::opt::lastpipe))
		return false;
	// LESH_SUBSHELL=fork: the stage is a process again.
	if (!_state.subshells_in_layer())
		return false;
	// Without SIGCHLD nothing says what became of the other stages.
	return _state.signals().disposition_of(SIGCHLD) != disposition::ignore && !in_layer() &&
	       _capture_layers == 0 && _state.captured_output() == nullptr;
}

// `exec cmd` as the whole stage: nobody means to close the terminal with a
// pipeline. And a builtin of leshnici's, which reads the pipe and may be stopped
// there as the program it stands for.
bool tree_walking_executor::stage_wants_process(const tree& t, node_index stage) const {
	const node& self = t[stage];
	if (self.kind != node_kind::simple_command)
		return false;
	bool execs = false;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node& one = t[t.child_of(self, i)];
		if (one.kind != node_kind::word)
			continue;
		if (execs)
			return true;
		if (one.first_token != one.last_token ||
		    (t.token_at(one.first_token).flags & syntax::flag_literal) == 0)
			return false;
		const std::string_view name = t.text_of(one);
		if (_state.has_function(name))
			return false;
		if ((name == "-" || name == "noglob") && reads_modifiers())
			continue;
		execs = name == "exec";
		if (!execs)
			return find_builtin(_state, name).extension;
	}
	return false;
}

int tree_walking_executor::run_last_stage_at_prompt(stage_job& job, node_index stage,
                                                    int input_fd) {
	job.outer = _stage_job;
	job.callbacks = _callback_depth;
	_stage_job = &job;
	int status = 0;
	{
		stage_watch watch{_state.signals(), job.pids, job.tty,
		                  [](void* self) { return static_cast<tree_walking_executor*>(self)->look_in_utility(); },
		                  this};
		status = run_last_stage_in_shell(*job.t, stage, input_fd, stage_place::shell);
	}
	_stage_job = job.outer;
	if (_stage_job == nullptr)
		_stage_stop_owed = _stage_look_owed = false;
	if (job.in_child) {
		if (job.leaves)
			leave_rest(status);
		return status;
	}
	if (job.cut_by == SIGTSTP) {
		uint32_t offset = 0;
		_flow = control_flow::normal;
		// A hook or a widget goes on, with the status.
		if (job.callbacks == 0 && place_in_line(*job.t, job.n, offset) != line_place::nowhere)
			abandon_line(job.status);
		return job.status;
	}
	if (job.cut_by == SIGQUIT) {
		_flow = control_flow::normal;
		return 128 + SIGQUIT;
	}
	// By the key, or by a TRAPINT that said so.
	if (_flow == control_flow::interrupted &&
	    (!_abandoned_with.has_value() || _interrupter == -SIGINT)) {
		status = 128 + SIGINT;
		if (_abandoned_with.has_value())
			_abandoned_with = status;
		// The shell had the key, or a `kill`, and the others did not.
		if (!job.interrupted && job.left != 0)
			(void)::kill(-job.group, SIGINT);
	}
	return status;
}

void tree_walking_executor::note_stage(stage_job& job, size_t which, int wait_status) {
	job.ended[which] = wait_status;
	if (WIFSTOPPED(wait_status)) {
		job.now[which] = job_phase::stopped;
		return;
	}
	if (WIFCONTINUED(wait_status)) {
		job.now[which] = job_phase::running;
		return;
	}
	job.now[which] = job_phase::ended;
	--job.left;
	if (is_timed(*job.t, job.n)) [[unlikely]]
		timed_stage_over(which);
}

void tree_walking_executor::look_at_stage(stage_job& job, size_t which) {
	while (job.now[which] != job_phase::ended) {
		int status = 0;
		const pid_t got = reap(job.pids[which], WNOHANG | WUNTRACED | WCONTINUED, &status);
		if (got == 0)
			return;
		note_stage(job, which, got > 0 ? status : kNoChild);
		// It wanted the terminal while the shell had it, and has it now.
		if (job.now[which] == job_phase::stopped && stopped_by_the_terminal(status) &&
		    !_stage_terminal_taken && ::tcgetpgrp(job.tty) == job.group) {
			job.now[which] = job_phase::running;
			(void)::kill(-job.group, SIGCONT);
		}
	}
}

// Whether the shell is in the commands of the innermost stage itself: not in a
// trap's, a hook's or a `$( )`'s.
bool tree_walking_executor::in_the_stage() const noexcept {
	return _stage_job != nullptr && !_stage_job->in_child && _stage_job->cut_by == 0 &&
	       _stage_job->callbacks == _callback_depth && _trap_running.none() && !in_layer() &&
	       _capture_layers == 0;
}

// And, for a Ctrl-Z, in those of every stage whose producers it stops.
bool tree_walking_executor::stage_can_stop() const noexcept {
	if (!in_the_stage())
		return false;
	for (const stage_job* at = _stage_job->outer; at != nullptr && !at->in_child; at = at->outer)
		if (at->left != 0 && at->callbacks != _callback_depth)
			return false;
	return true;
}

// The Ctrl-Z came where nothing can stop, as in a prompt's `$( )`: the others go
// on, and it is answered as soon as the stage's own commands do.
void tree_walking_executor::stop_later(pid_t group) noexcept {
	_stage_stop_owed = true;
	look_later();
	(void)::kill(-group, SIGCONT);
}

void tree_walking_executor::pay_owed_stop() noexcept {
	if (!stage_can_stop())
		return look_later();
	_stage_stop_owed = false;
	if (const pid_t group = stage_group(); group != 0) {
		(void)::kill(-group, SIGTSTP);
		return;
	}
	g_key_stop = 1;
	look_later();
}

void tree_walking_executor::interrupt_noted() noexcept {
	const auto now = tl::steady_clock::now();
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		at->noted = now;
}

// A Ctrl-C the producers had and the shell had not: its own from here on.
void tree_walking_executor::note_key_interrupt() noexcept {
	interrupt_noted();
	_state.signals().note_pending(SIGINT);
}

// Once, however many of them it killed, and the program beside them.
bool tree_walking_executor::interrupt_among_producers() noexcept {
	bool interrupted = false;
	const auto now = tl::steady_clock::now();
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer) {
		bool key = false;
		for (size_t i = 0; i < at->pids.size(); ++i)
			key = key || (at->now[i] == job_phase::ended && WIFSIGNALED(at->ended[i]) &&
			              WTERMSIG(at->ended[i]) == SIGINT);
		if (key && !std::exchange(at->interrupted, true))
			interrupted = interrupted || now - at->noted > kOneKey;
	}
	return interrupted;
}

void tree_walking_executor::look_while_waiting() noexcept {
	g_stage_news = 0;
	if (_stage_job == nullptr || _stage_job->in_child)
		return;
	(void)look_at_producers();
	if (const pid_t group = stage_group(); group != 0 && producer_stopped())
		stop_later(group);
	if (interrupt_among_producers())
		note_key_interrupt();
	look_later();
}

// The same while a builtin of leshnici's runs in the shell: the signal that ends
// it, or 0. The terminal is the shell's once the producers are gone, and a reader
// of its own stops where it is.
int tree_walking_executor::look_in_utility() noexcept {
	if (_stage_job == nullptr || _stage_job->in_child)
		return 0;
	g_stage_news = 0;
	(void)look_at_producers();
	const pid_t group = stage_group();
	if (group == 0)
		reclaim_terminal();
	else if (producer_stopped()) {
		if (reader_can_stop() && stage_can_stop())
			g_key_stop = 1;
		else
			stop_later(group);
	}
	int ended = 0;
	if (interrupt_among_producers()) {
		note_key_interrupt();
		ended = SIGINT;
	}
	for (const stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		for (size_t i = 0; ended == 0 && i < at->pids.size(); ++i)
			if (at->now[i] == job_phase::ended && WIFSIGNALED(at->ended[i]) &&
			    WTERMSIG(at->ended[i]) == SIGQUIT)
				ended = SIGQUIT;
	look_later();
	return ended;
}

pid_t tree_walking_executor::join_producers() noexcept {
	if (_stage_job->in_child)
		return 0;
	// From here on the end of the last one no longer brings the terminal back.
	const bool had_one = std::exchange(g_stage_beside, 1) != 0;
	if (!had_one && g_stage_news != 0) {
		g_stage_news = 0;
		if (const int key = look_at_producers(); key != 0)
			_stage_key = key;
		look_later();
	}
	const pid_t group = stage_group();
	if (group == 0 && !had_one) {
		g_stage_beside = 0;
		reclaim_terminal();
	}
	return group;
}

void tree_walking_executor::put_in_stage(pid_t pid) noexcept {
	const pid_t group = stage_group();
	if (group == 0)
		return;
	(void)::setpgid(pid, group);
	// The key came before it was among them.
	int key = look_at_producers();
	if (key == 0)
		key = _stage_key;
	_stage_key = 0;
	if (key == SIGINT || key == SIGQUIT)
		(void)::kill(pid, key);
	look_later();
}

void tree_walking_executor::leave_stages_in_child() noexcept {
	if (const pid_t group = stage_group(); group != 0)
		(void)::setpgid(0, group);
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		at->in_child = true;
	_stage_terminal_taken = _stage_stop_owed = _stage_look_owed = false;
	g_stage_watch = 0;
	g_stage_news = 0;
	g_stage_beside = 0;
}

// What became of the other stages, and what that means for the shell's own.
void tree_walking_executor::look_at_stages() {
	g_stage_beside = 0;
	g_stage_news = 0;
	_stage_look_owed = false;
	_stage_key = 0;
	(void)look_at_producers();
	if (_stage_job == nullptr || _stage_job->in_child || _stage_job->cut_by != 0)
		return;
	stage_job& job = *_stage_job;
	bool over = false;
	const bool interrupted = interrupt_among_producers();
	bool quit = take_key_quit();
	bool running = false;
	for (stage_job* at = &job; at != nullptr && !at->in_child; at = at->outer) {
		over = (at->left == 0 && !std::exchange(at->reclaimed, true)) || over;
		for (size_t i = 0; i < at->pids.size(); ++i) {
			const int ended = at->ended[i];
			quit = quit || (at->now[i] == job_phase::ended && WIFSIGNALED(ended) &&
			                WTERMSIG(ended) == SIGQUIT);
			running = running || at->now[i] == job_phase::running ||
			          (at->now[i] == job_phase::stopped && stopped_by_the_terminal(ended));
		}
	}
	if (over)
		reclaim_terminal();
	if (interrupted)
		note_key_interrupt();

	const pid_t group = stage_group();
	if (quit && !interrupted && in_the_stage() &&
	    _state.signals().disposition_of(SIGQUIT) != disposition::handler) {
		job.cut_by = SIGQUIT;
		_flow = control_flow::interrupted;
		return;
	}
	const bool key = take_key_stop();
	if (group != 0 && running) {
		// The shell had the terminal, and the key: they stop first.
		if (key)
			(void)::kill(-group, SIGTSTP);
		return;
	}
	if (group == 0 && !key)
		return;
	if (stage_can_stop())
		return suspend_stage();
	if (group == 0)
		g_key_stop = 1;  // the next job's
	else
		stop_later(group);
}

// Looks at every producer that is left. The signal of a key that ended or
// stopped one of them since the last look, or 0.
int tree_walking_executor::look_at_producers() noexcept {
	int key = 0;
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		// Once it has stopped, the job table waits for them.
		for (size_t i = 0; at->cut_by != SIGTSTP && i < at->pids.size(); ++i) {
			const job_phase was = at->now[i];
			look_at_stage(*at, i);
			if (at->now[i] == was)
				continue;
			const int status = at->ended[i];
			if (at->now[i] == job_phase::stopped && WSTOPSIG(status) == SIGTSTP)
				key = SIGTSTP;
			else if (at->now[i] == job_phase::ended && WIFSIGNALED(status) &&
			         (WTERMSIG(status) == SIGINT || WTERMSIG(status) == SIGQUIT))
				key = WTERMSIG(status);
		}
	return key;
}

// A PROGRAM OF THE STAGE, and a `( )`, joins the producers' group: one job, as in
// zsh. THE TERMINAL STAYS THEIRS MEANWHILE, and is not the shell's for the fork as
// at a prompt: a `cat` that comes to read it just then stops, and on macOS its
// read fails with EINTR when it goes on. A key typed before the child is among
// them is one typed before the command, and what it did to them is passed on to
// the child (reap_in_stage).

// THE WAIT FOR CHILDREN WHILE PRODUCERS RUN. It ends as waitpid does, and looks
// at the producers whenever something became of one:
//
//   - one that wanted the terminal while the shell had it goes on;
//   - a key that ended or stopped one before the children were among them is the
//     children's as well (kDying);
//   - a stop where the shell cannot be left, in a trap or a `$( )`, is owed.
//
// For the children by their pids and not by the group: the producers are in it,
// and a program may have made its own.
pid_t tree_walking_executor::reap_in_stage(std::span<const pid_t> pids, int flags,
                                           int* status) noexcept {
	const int until = WEXITED | ((flags & WUNTRACED) != 0 ? WSTOPPED : 0);
	const auto joined = tl::steady_clock::now();
	const bool foreground = (flags & WUNTRACED) != 0;
	bool first = true;
	for (;;) {
		g_stage_news = 0;
		int key = look_at_producers();
		if (first && key == 0)
			key = _stage_key;
		_stage_key = 0;
		if (key != 0 && foreground && (first || tl::steady_clock::now() - joined < kDying))
			for (const pid_t pid : pids)
				(void)::kill(pid, key);
		first = false;
		const pid_t group = stage_group();
		const bool stops = stage_can_stop();
		if (group != 0 && !stops && producer_stopped())
			stop_later(group);
		// Typed while the shell expanded the program's words.
		if (_stage_stop_owed && foreground && stops && group != 0)
			pay_owed_stop();
		pid_t over = 0;
		for (size_t i = 0; over == 0 && i < pids.size(); ++i)
			over = still_running(pids[i], until) ? 0 : pids[i];
		// With no producer left, a child's own end is all there is to wait for.
		if (over == 0 && (hung_up() || (group == 0 && pids.size() == 1)))
			over = pids[0];
		if (over == 0) {
			// Any other's SIGCHLD ends the wait as well.
			const int fd = exit_descriptor({pids.data(), 1});
			{
				const interruptible_wait wait{fd};
				if (fd >= 0 && g_stage_news == 0 && !hung_up()) {
					before_blocking();
					const int watched[] = {fd};
					_state.cooperation().await_deadline(-1, watched);
				}
			}
			if (fd >= 0)
				::close(fd);
			else if (still_running(pids[0], until))
				over = pids[0];  // no descriptor to be had
			if (over == 0)
				continue;
		}
		const pid_t got = reap_now(over, flags, status);
		if (got > 0 && WIFSTOPPED(*status) && group != 0 && ::getpgid(got) == group) {
			if (!stops) {
				stop_later(group);
				continue;
			}
			if (stopped_by_the_terminal(*status)) {
				(void)::kill(-group, SIGCONT);
				continue;
			}
		}
		// At a prompt a `$( )` is in the shell's group, and the key comes to both. Here
		// it came to the producers', which had the terminal, and may all be over.
		if (!foreground && got > 0 && WIFSIGNALED(*status) && WTERMSIG(*status) == SIGINT &&
		    !_stage_job->in_child && ::tcgetpgrp(_stage_job->tty) != ::getpgrp())
			note_key_interrupt();
		look_later();  // the next boundary looks at what this only waited past
		return got;
	}
}

bool tree_walking_executor::producer_stopped() const noexcept {
	for (const stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		for (size_t i = 0; at->cut_by != SIGTSTP && i < at->pids.size(); ++i)
			if (at->now[i] == job_phase::stopped && !stopped_by_the_terminal(at->ended[i]))
				return true;
	return false;
}

// The producers of the pipelines that stop here, the outermost first. That one
// names the job, with its stages that are over. The last answer is it.
auto tree_walking_executor::add_producers(job& one, const stage_job* at) -> const stage_job* {
	if (at == nullptr || at->in_child)
		return nullptr;
	const stage_job* const outer = add_producers(one, at->outer);
	if (at->callbacks != _callback_depth)
		return nullptr;
	for (size_t i = 0; i < at->pids.size(); ++i) {
		if (outer != nullptr && at->now[i] == job_phase::ended)
			continue;
		job_process p;
		p.pid = at->pids[i];
		p.now = at->now[i];
		p.status = p.now == job_phase::running ? 0 : at->ended[i];
		p.beside = true;
		p.within = outer != nullptr;
		syntax::deparse_job(p.text, *at->t, at->t->child_of((*at->t)[at->n], static_cast<uint32_t>(i)));
		one.processes.push_back(std::move(p));
	}
	return outer != nullptr ? outer : at;
}

// The stages end here for the shell, which has the terminal again.
void tree_walking_executor::cut_stages() noexcept {
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		if (at->callbacks == _callback_depth)
			at->cut_by = SIGTSTP;
	g_stage_watch = 0;
	_stage_terminal_taken = false;
	reclaim_terminal();
	_flow = control_flow::interrupted;
}

// In the child that goes on with them.
void tree_walking_executor::goes_on_in_child(bool leaves) noexcept {
	stage_job* outermost = nullptr;
	for (stage_job* at = _stage_job; at != nullptr; at = at->outer) {
		at->cut_by = 0;
		if (at->callbacks == _callback_depth)
			outermost = at;
	}
	if (leaves && outermost != nullptr)
		outermost->leaves = true;
	_flow = control_flow::normal;
}

int tree_walking_executor::stopped_with_stages(job_table& table, job& one) {
	const int status = one.status();
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		if (at->cut_by == SIGTSTP)
			at->status = status;
	job_has_stopped(table, one);
	return status;
}

// Between two commands of the stage, or in one that waits or reads: the shell forks, and
// the child, which goes on from here, stops as the last process of the job.
void tree_walking_executor::suspend_stage() {
	uint32_t offset = 0;
	const bool leaves = place_in_line(*_stage_job->t, _stage_job->n, offset) != line_place::inside ||
	                    _stage_job->callbacks != 0;
	std::fflush(nullptr);
	refresh_jobs();
	const pid_t group = stage_group();
	const pid_t pid = fork_child();
	if (pid == -1) {
		report_no_process(errno);
		if (group != 0)
			(void)::kill(-group, SIGCONT);
		return;
	}
	if (pid == 0) {
		join_job(group, /*foreground=*/false, 0);
		_state.enter_subshell(/*pipeline_stage=*/true);
		drop_unhanded_process_subs();
		_exit_trap_ran = false;
		(void)own_jobs();
		goes_on_in_child(leaves);
		if (!leaves)
			become_rest();
		(void)::raise(SIGTSTP);
		return;
	}
	place_in_group(pid, group != 0 ? group : pid);
	int ended = 0;
	if (reap_now(pid, WUNTRACED, &ended) <= 0)
		ended = kNoChild;
	cut_stages();
	job_table& table = jobs_to_add_to();
	job& one = table.add(true);
	one.directory.assign(_state.logical_working_directory().view());
	one.pipefail = _state.opts().pipefail;
	one.group = group != 0 ? group : pid;
	const stage_job& named = *add_producers(one, _stage_job);
	job_process rest;
	rest.pid = pid;
	syntax::deparse_job(rest.text, *named.t,
	                    named.t->child_of((*named.t)[named.n], (*named.t)[named.n].children_count - 1));
	one.processes.push_back(std::move(rest));
	(void)one.note(pid, ended);
	(void)stopped_with_stages(table, one);
}

// Command `n` of the stage stopped, `pids` with `ended`: the producers stop too, and
// a child of the shell waits for it with what is left of the stage and of the line,
// as for one that stops in a function (hold_rest).
int tree_walking_executor::suspend_stage_in_program(const tree& t, node_index n,
                                                    std::span<const pid_t> pids,
                                                    std::span<const int> ended) {
	uint32_t offset = 0;
	const bool leaves = place_in_line(*_stage_job->t, _stage_job->n, offset) != line_place::inside ||
	                    _stage_job->callbacks != 0;
	pid_t group = stage_group();
	if (group != 0) {
		(void)::kill(-group, SIGTSTP);
		for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
			for (size_t i = 0; i < at->pids.size(); ++i)
				while (at->now[i] == job_phase::running) {
					int status = 0;
					const pid_t got = reap_now(at->pids[i], WUNTRACED, &status);
					note_stage(*at, i, got > 0 ? status : kNoChild);
				}
	}
	for (size_t i = 0; group == 0 && i < pids.size(); ++i)
		if (WIFSTOPPED(ended[i]))
			group = ::getpgid(pids[i]);
	job_table& table = jobs_to_add_to();
	job& one = table.add(true);
	const stage_job& named = *add_producers(one, _stage_job);
	syntax::deparse_job(one.whole, *named.t,
	                    named.t->child_of((*named.t)[named.n], (*named.t)[named.n].children_count - 1));
	fill_job(one, t, n, pids);
	one.group = group;
	one.pipefail = _state.opts().pipefail;
	for (size_t i = 0; i < pids.size(); ++i)
		(void)one.note(pids[i], ended[i]);
	// Shown as the stage it is in, as when that was a process.
	for (size_t i = one.processes.size() - pids.size(); i + 1 < one.processes.size(); ++i)
		one.processes[i].within = true;
	one.processes.back().text.assign(one.whole.view());
	const int status = one.status();
	if (fork_rest(one, /*of_stage=*/true, leaves) && one.go < 0)
		return status;  // the child, told to go on
	cut_stages();
	return stopped_with_stages(table, one);
}

// In the middle of a reader of leshnici's. False when it reads on.
bool tree_walking_executor::stop_reader_in_stage() {
	if (!stage_can_stop() || nested_in_extension() || std::fflush(nullptr) != 0)
		return false;
	(void)take_key_stop();
	suspend_stage();
	if (_stage_job->in_child)
		goes_on_in_a_stage();
	else if (_stage_job->cut_by == SIGTSTP)
		reader_went_to_a_job();
	return true;
}

bool tree_walking_executor::stage_input_ended() {
	stage_job* const job = _stage_job;
	if (job == nullptr || job->in_child || job->cut_by == SIGTSTP)
		return false;
	bool news = false;
	for (size_t i = 0; i < job->pids.size(); ++i) {
		if (job->now[i] != job_phase::running || !process_is_leaving(job->pids[i]))
			continue;
		int status = 0;
		note_stage(*job, i, reap_now(job->pids[i], 0, &status) > 0 ? status : kNoChild);
		news = true;
	}
	if (news)
		note_stage_news();
	return news;
}

bool tree_walking_executor::take_stage_terminal() {
	if (_stage_terminal_taken || live_stage() == nullptr)
		return false;
	_stage_terminal_taken = true;
	reclaim_terminal();
	return true;
}

void tree_walking_executor::give_stage_terminal_back() {
	_stage_terminal_taken = false;
	reclaim_terminal();
}

// The terminal is the other stages' again, which the shell had for a read or a
// trap's command for its length. One that wanted it meanwhile has stopped: known
// already, or news.
void tree_walking_executor::return_stage_terminal(stage_job& job) noexcept {
	// A Ctrl-C that came to the shell is theirs first: one that goes on to read
	// before it dies takes what was typed after the key.
	if (_state.signals().pending(SIGINT) && !std::exchange(job.interrupted, true))
		(void)::kill(-job.group, SIGINT);
	(void)::tcsetpgrp(job.tty, job.group);
	bool wanted = false;
	for (stage_job* at = &job; at != nullptr && !at->in_child; at = at->outer)
		for (size_t i = 0; at->cut_by != SIGTSTP && i < at->pids.size(); ++i)
			if (at->now[i] == job_phase::stopped && stopped_by_the_terminal(at->ended[i])) {
				at->now[i] = job_phase::running;
				wanted = true;
			}
	if (wanted)
		(void)::kill(-job.group, SIGCONT);
	note_stage_news();
}

} // namespace lesh::runtime
