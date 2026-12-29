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
// Whether the shell runs a stage is decided before anything forks
// (stage_runs_at_prompt): one that starts no process and runs no code but its
// own - builtins, assignments and the constructs around them. Any other is a
// process, as every stage was before.

#include "runtime/executor.h"

#include "runtime/builtins.h"
#include "runtime/signals.h"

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
constexpr auto kPromptSubst = static_cast<size_t>(zsh_opt::row("promptsubst"));

// The builtins that start no process, run no code and leave the jobs alone.
// Sorted. `eval`, `.`, `trap`, `wait` and `fg` are not among them.
constexpr std::string_view kPlain[] = {
	":",        "[",       "alias",     "break",     "cd",     "chdir",    "continue", "declare",
	"echo",     "exit",    "export",    "false",     "float",  "getopts",  "integer",  "let",
	"local",    "popd",    "print",     "printf",    "pushd",  "pwd",      "read",     "readonly",
	"return",   "set",     "setopt",    "shift",     "test",   "true",     "typeset",  "umask",
	"unalias",  "unset",   "unsetopt",  "vared",
};
static_assert(std::is_sorted(std::begin(kPlain), std::end(kPlain)));

// Whether expanding `text` can run nothing that the text itself shows: no `$( )`,
// no backquote, no process substitution, no `${(e)x}` or `${(%)x}`, which expand a
// value, and no glob qualifier with code (`*(e:cmd:)`, `*(+f)`). `calls`: the shell
// has math functions of its own, which `$(( ))` may call.
// `depth`: how many parentheses of arithmetic it begins in.
[[nodiscard]] bool expands_without_commands(std::string_view text, bool calls,
                                            uint32_t depth = 0) noexcept {
	bool quoted = false;   // in "..."
	uint32_t braces = 0;   // in ${ }, where a quote says nothing here
	char before = '\0';
	for (size_t i = 0; i < text.size(); before = text[i++]) {
		const std::string_view rest = text.substr(i);
		const char c = rest[0];
		if (c == '\\') {
			++i;
			if (i == text.size())
				break;
			continue;
		}
		if (c == '`')
			return false;
		if (rest.starts_with("$((")) {
			if (calls)
				return false;
			i += 2;
			depth += 2;
			continue;
		}
		if (rest.starts_with("$("))
			return false;
		if (rest.starts_with("${")) {
			++braces;
			if (rest.starts_with("${(") &&
			    rest.substr(0, rest.find(')')).find_first_of("e%") != std::string_view::npos)
				return false;
			++i;
			continue;
		}
		if (c == '}' && braces != 0)
			--braces;
		if (depth != 0) {  // no word, and so no glob
			depth += c == '(' ? 1 : c == ')' ? -1 : 0;
			continue;
		}
		if (c == '"' && braces == 0)
			quoted = !quoted;
		if (quoted)
			continue;
		if (c == '\'' && braces == 0) {
			const size_t end = text.find('\'', i + 1);
			i = end == std::string_view::npos ? text.size() - 1 : end;
			continue;
		}
		if (rest.starts_with("<(") || rest.starts_with(">("))
			return false;
		// `=(cmd)` begins a word, and `a=(x)` does not.
		const bool begins = before == '\0' || std::string_view{" \t\n(="}.find(before) != std::string_view::npos;
		if (begins && rest.starts_with("=("))
			return false;
		if (c == '(' && braces == 0 && !begins && before != '[' && before != '|' &&
		    rest.substr(0, rest.rfind(')')).find_first_of("e+") != std::string_view::npos)
			return false;
	}
	return true;
}

// Whether the stage redirects its own standard input: under multios that and the
// pipe are read together, by a process.
[[nodiscard]] bool reads_more_than_the_pipe(const tree& t, node_index stage) noexcept {
	for (uint32_t i = 0; i < t[stage].children_count; ++i) {
		const node& r = t[t.child_of(t[stage], i)];
		if (r.kind == node_kind::redirect && (r.aux == 0xFFFFFFFFu || r.aux == 0) &&
		    t.text_of_token(syntax::redirect_operator(t, r)).starts_with('<'))
			return true;
	}
	return false;
}

[[nodiscard]] bool stopped_by_the_terminal(int wait_status) noexcept {
	return WIFSTOPPED(wait_status) &&
	       (WSTOPSIG(wait_status) == SIGTTIN || WSTOPSIG(wait_status) == SIGTTOU);
}

} // namespace

// A simple command first, by its name: that is what `a | b` of two programs is,
// and all it pays.
bool tree_walking_executor::stage_runs_at_prompt(const tree& t, node_index stage) const {
	if (!stage_is_plain(t, stage) || !_state.like_zsh() ||
	    !_state.opts().on(zsh_opt::opt::lastpipe))
		return false;
	// LESH_SUBSHELL=fork: the stage is a process again.
	if (!_state.subshells_in_layer())
		return false;
	// Without SIGCHLD nothing says what became of the other stages.
	return _state.signals().disposition_of(SIGCHLD) != disposition::ignore && !in_layer() &&
	       _capture_layers == 0 && _state.captured_output() == nullptr &&
	       !reads_more_than_the_pipe(t, stage);
}

// WHAT THE TEXT DOES NOT SHOW may still run a program in the stage: a value that is
// a glob with code (`${~x}`), an array subscript with one, a trap's commands. It
// runs as in any command of the shell. A `$( )` has the terminal for its length
// (stage_lease), and a program its own group and the terminal: both can read it, and
// a Ctrl-C ends the stage and the producers with 130. A Ctrl-Z in a `$( )` is
// answered when that is over, as a prompt's `$( )` never stops. One in a program
// stops the program with the rest of the line, and the producers as a second job.
bool tree_walking_executor::stage_is_plain(const tree& t, node_index n) const {
	const node& self = t[n];
	const bool calls = (_state.recorded_mode() & arith_calls) != 0;
	switch (self.kind) {
		case node_kind::simple_command: return stage_command_is_plain(t, n);
		case node_kind::word:
		case node_kind::assignment:
		case node_kind::extended_assignment:
		case node_kind::redirect:
		case node_kind::arith_command:
			if ((self.kind == node_kind::arith_command && calls) ||
			    !expands_without_commands(t.text_of(self), calls,
			                              self.kind == node_kind::arith_command ? 1 : 0))
				return false;
			break;
		case node_kind::for_arith:
			if (calls || !expands_without_commands(t.text_of_token(t.token_at(self.first_token + 1)), calls, 1))
				return false;
			break;
		case node_kind::compound_list:
		case node_kind::and_or:
		case node_kind::negation:
		case node_kind::if_clause:
		case node_kind::while_loop:
		case node_kind::until_loop:
		case node_kind::for_loop:
		case node_kind::repeat_loop:
		case node_kind::case_clause:
		case node_kind::case_item:
		case node_kind::brace_group:
		case node_kind::try_always:
		case node_kind::conditional:
		case node_kind::cond_unary:
		case node_kind::cond_binary:
		case node_kind::cond_not:
		case node_kind::cond_and:
		case node_kind::cond_or: break;
		default: return false;
	}
	uint32_t redirections = 0;
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		redirections += t[child].kind == node_kind::redirect ? 1 : 0;
		if (!stage_is_plain(t, child))
			return false;
	}
	return redirections < 2;  // two may be one multios, and that a process
}

bool tree_walking_executor::stage_command_is_plain(const tree& t, node_index n) const {
	const node& self = t[n];
	uint32_t redirections = 0;
	enum class at : uint8_t { name, after_builtin, words, no_words } where = at::name;
	bool prints = false;  // `print`, under promptsubst
	for (uint32_t i = 0; i < self.children_count; ++i) {
		const node_index child = t.child_of(self, i);
		const node& one = t[child];
		if (one.kind != node_kind::word || where == at::words) {
			redirections += one.kind == node_kind::redirect ? 1 : 0;
			if (redirections > 1 || !stage_is_plain(t, child))
				return false;
			// `print -P $v` runs the `$( )` in it.
			if (const std::string_view word = t.text_of(one);
			    prints && one.kind == node_kind::word && word.starts_with('-') &&
			    word.find('P') != std::string_view::npos)
				return false;
			continue;
		}
		// `exec 3<f`, and never `exec cmd`: nobody means to close the terminal
		// with a pipeline.
		if (where == at::no_words)
			return false;
		if (one.first_token != one.last_token ||
		    (t.token_at(one.first_token).flags & syntax::flag_literal) == 0)
			return false;
		const std::string_view name = t.text_of(one);
		if (where != at::after_builtin && _state.has_function(name))
			return false;
		if (name == "noglob" || name == "-" || name == "builtin") {
			where = name == "builtin" ? at::after_builtin : where;
			continue;
		}
		if (name == "exec" && where == at::name) {
			where = at::no_words;
			continue;
		}
		if (!std::ranges::binary_search(kPlain, name))
			return false;
		const builtin_lookup found = find_builtin(_state, name);
		if (found.kind == builtin_kind::none || found.extension)
			return false;
		// They run the chpwd hook.
		if ((name == "cd" || name == "chdir" || name == "pushd" || name == "popd") &&
		    _state.has_hook(shell_state::hook_function::chpwd))
			return false;
		// So do the prompts of `vared`.
		if (_state.zsh_option_on(kPromptSubst)) [[unlikely]] {
			if (name == "vared")
				return false;
			prints = name == "print";
		}
		if (name == "let" && (_state.recorded_mode() & arith_calls) != 0)
			return false;
		where = at::words;
	}
	return true;
}

int tree_walking_executor::run_last_stage_at_prompt(stage_job& job, node_index stage,
                                                    int input_fd) {
	job.outer = _stage_job;
	job.callbacks = _callback_depth;
	_stage_job = &job;
	int status = 0;
	{
		stage_watch watch{_state.signals()};
		status = run_last_stage_in_shell(*job.t, stage, input_fd, stage_place::shell);
	}
	_stage_job = job.outer;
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
	// A program of the stage stopped, a job of its own: the prompt does not wait
	// for the producers, which stop as well.
	if (_flow == control_flow::interrupted && _abandoned_with == 128 + SIGTSTP && job.left != 0)
		(void)::kill(-job.group, SIGTSTP);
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
		    !job.has_terminal && ::tcgetpgrp(_state.tty_fd()) == job.group) {
			job.now[which] = job_phase::running;
			(void)::kill(-job.group, SIGCONT);
		}
	}
}

// What became of the other stages, and what that means for the shell's own.
void tree_walking_executor::look_at_stages() {
	g_stage_news = 0;
	for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
		// Once it has stopped, the job table waits for them.
		for (size_t i = 0; at->cut_by != SIGTSTP && i < at->pids.size(); ++i)
			look_at_stage(*at, i);
	if (_stage_job == nullptr || _stage_job->in_child || _stage_job->cut_by != 0)
		return;
	stage_job& job = *_stage_job;
	if (job.left == 0 && !std::exchange(job.reclaimed, true))
		reclaim_terminal();

	bool interrupted = false;
	bool quit = take_key_quit();
	bool running = false;
	for (size_t i = 0; i < job.pids.size(); ++i) {
		const int ended = job.ended[i];
		if (job.now[i] == job_phase::ended && WIFSIGNALED(ended)) {
			interrupted = interrupted || WTERMSIG(ended) == SIGINT;
			quit = quit || WTERMSIG(ended) == SIGQUIT;
		}
		running = running || job.now[i] == job_phase::running ||
		          (job.now[i] == job_phase::stopped && stopped_by_the_terminal(ended));
	}
	// Once, however many of them it killed.
	if (interrupted && !std::exchange(job.interrupted, true))
		note_interrupt_after_handoff(SIGINT);

	// Not inside a trap's commands or a hook's: they are not the stage.
	const bool in_the_stage = _trap_running.none() && !in_layer() && _capture_layers == 0 &&
	                          _callback_depth == job.callbacks;
	if (quit && in_the_stage && !interrupted &&
	    _state.signals().disposition_of(SIGQUIT) != disposition::handler) {
		job.cut_by = SIGQUIT;
		_flow = control_flow::interrupted;
		return;
	}
	const bool key = take_key_stop();
	if (job.left != 0 && (running || key)) {
		// The shell had the terminal, and the key: they stop first.
		if (key)
			(void)::kill(-job.group, SIGTSTP);
		return;
	}
	if (job.left == 0 && !key)
		return;
	if (in_the_stage)
		return suspend_stage(job);
	if (job.left == 0) {
		g_key_stop = 1;  // the next job's
		return;
	}
	job.stop_owed = true;
	(void)::kill(-job.group, SIGCONT);
}

void tree_walking_executor::suspend_stage(stage_job& job) {
	uint32_t offset = 0;
	const line_place place =
		job.callbacks == 0 ? place_in_line(*job.t, job.n, offset) : line_place::nowhere;
	std::fflush(nullptr);
	refresh_jobs();
	const pid_t group = job.left != 0 ? job.group : 0;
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
		g_stage_watch = 0;
		g_stage_news = 0;
		job.in_child = true;
		job.leaves = place != line_place::inside;
		if (!job.leaves)
			become_rest();
		(void)::raise(SIGTSTP);
		return;
	}
	place_in_group(pid, group != 0 ? group : pid);
	int ended = 0;
	if (reap(pid, WUNTRACED, &ended) <= 0)
		ended = kNoChild;
	job.cut_by = SIGTSTP;  // the terminal is the shell's again
	g_stage_watch = 0;
	reclaim_terminal();
	tl::arena_array<pid_t> pids{_pool, job.pids.size() + 1};
	for (const pid_t one : job.pids)
		pids.push(one);
	pids.push(pid);
	job_table& table = jobs_to_add_to();
	runtime::job& one = table.add(true);
	fill_job(one, *job.t, job.n, {pids.data(), pids.size()});
	one.group = group != 0 ? group : pid;
	one.pipefail = _state.opts().pipefail;
	for (size_t i = 0; i < job.pids.size(); ++i)
		if (job.now[i] != job_phase::running)
			(void)one.note(job.pids[i], job.ended[i]);
	(void)one.note(pid, ended);
	job.status = one.status();
	job_has_stopped(table, one);
	_flow = control_flow::interrupted;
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
		note_stage(*job, i, reap(job->pids[i], 0, &status) > 0 ? status : kNoChild);
		news = true;
	}
	if (news)
		note_stage_news();
	return news;
}

bool tree_walking_executor::take_stage_terminal() {
	stage_job* const job = _stage_job;
	if (job == nullptr || job->in_child || job->left == 0 || job->has_terminal)
		return false;
	job->has_terminal = true;
	reclaim_terminal();
	return true;
}

void tree_walking_executor::give_stage_terminal_back() {
	stage_job* const job = _stage_job;
	if (job == nullptr || job->in_child || job->cut_by == SIGTSTP)
		return;
	job->has_terminal = false;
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
	(void)::tcsetpgrp(_state.tty_fd(), job.group);
	bool wanted = false;
	for (size_t i = 0; i < job.pids.size(); ++i)
		if (job.now[i] == job_phase::stopped && stopped_by_the_terminal(job.ended[i])) {
			job.now[i] = job_phase::running;
			wanted = true;
		}
	if (wanted)
		(void)::kill(-job.group, SIGCONT);
	note_stage_news();
}

} // namespace lesh::runtime
