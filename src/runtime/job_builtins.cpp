// Job control (#275): who waits for a job, who gets the terminal, and `jobs`,
// `fg`, `bg`, `disown` and the `%n` of `kill` and `wait`. The table is jobs.h.

#include "runtime/executor.h"

#include "leshtl/decimal.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/signals.h"
#include "substrate/numeric.h"
#include "syntax/deparse.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace lesh::runtime {
namespace {

using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::tree;

// What a wait answers for a child the kernel no longer knows.
constexpr int kNoChild = 127 << 8;

[[nodiscard]] job_style style_of(const shell_state& state) noexcept {
	if (state.like_zsh())
		return job_style::zsh;
	return state.current_emulation().shell == emulation::bash ? job_style::bash : job_style::dash;
}

// One of zsh's options that only jobs read, so none has a bit of its own.
[[nodiscard]] bool option_on(const shell_state& state, std::string_view name) noexcept {
	return state.zsh_option_on(static_cast<size_t>(zsh_opt::row(name)));
}

void put(std::string_view text) noexcept {
	std::fflush(stdout);
	std::fwrite(text.data(), 1, text.size(), stderr);
	std::fflush(stderr);
}

// Whether `n` stands inside a construct of `t` - a loop, a group, an `if` - and
// not only in the list and the `&&`s of its top level.
[[nodiscard]] bool inside_a_construct(const tree& t, node_index n) noexcept {
	const uint32_t offset = t.span_of(t[n]).offset;
	node_index at = t.root();
	while (at != n) {
		const node& self = t[at];
		switch (self.kind) {
			case node_kind::program:
			case node_kind::and_or:
			case node_kind::negation:
			case node_kind::timed_pipeline: break;
			case node_kind::compound_list:
				if (at == t.root())
					break;
				return true;
			default: return true;
		}
		node_index next = syntax::no_node;
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const syntax::span span = t.span_of(t[t.child_of(self, i)]);
			if (offset >= span.offset && offset < span.offset + span.length)
				next = t.child_of(self, i);
		}
		if (next == syntax::no_node)
			return false;
		at = next;
	}
	return false;
}

// The command of `t`'s top level that `offset` is in, below its `&&`s.
[[nodiscard]] node_index running_command(const tree& t, uint32_t offset) noexcept {
	node_index at = t.root();
	for (;;) {
		const node& self = t[at];
		if (self.kind != node_kind::program && self.kind != node_kind::and_or &&
		    (self.kind != node_kind::compound_list || at != t.root()))
			return at;
		node_index next = syntax::no_node;
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const syntax::span span = t.span_of(t[t.child_of(self, i)]);
			if (offset >= span.offset && offset < span.offset + span.length)
				next = t.child_of(self, i);
		}
		if (next == syntax::no_node)
			return at;
		at = next;
	}
}

[[nodiscard]] bool is_number(std::string_view text) noexcept {
	return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos;
}

} // namespace

// THE CHILD'S SIDE OF EVERY JOB (#275): its group, the terminal for one the
// shell waits for, and the signals the shell ignores for itself at their
// defaults again. FROM HERE ON THE CHILD HAS NO JOB CONTROL: what it runs
// stays in its group, so a Ctrl-Z, a Ctrl-C and `kill %1` reach all of the
// job, as in zsh and bash. Before the child's own redirections, which may move
// the terminal, and before anything in it can start a process.
void tree_walking_executor::join_job(pid_t group, bool foreground, pid_t shell) noexcept {
	if (!_state.forms_process_groups())
		return;
	(void)::setpgid(0, group);
	const int tty = _state.tty_fd();
	if (foreground)
		take_terminal_in_child(tty, shell);
	reset_job_control_signals(tty);
	_state.set_forms_process_groups(false);
}

job_table* tree_walking_executor::own_jobs() noexcept {
	// A forked subshell's copy is the parent's table: to read, not to wait for.
	if (_jobs != nullptr && _jobs->owner() != ::getpid())
		_outer_jobs = _jobs.release();
	return _jobs.get();
}

job_table& tree_walking_executor::jobs_to_add_to() {
	job_table* const own = own_jobs();
	if (own != nullptr)
		return *own;
	_jobs = tl::make_unique<job_table>(::getpid());
	return *_jobs;
}

// The table `jobs` and `kill` read: this shell's own, or in a subshell that has
// started none the shell's above it - in a script of zsh's, none.
const job_table* tree_walking_executor::jobs_in_sight() noexcept {
	if (const job_table* const own = own_jobs(); own != nullptr && !own->empty())
		return own;
	const emulation shell = _state.current_emulation().shell;
	return shell == emulation::bash || (_state.like_zsh() && _state.interactive()) ? _outer_jobs
	                                                                               : nullptr;
}

void tree_walking_executor::poll_job(job& one) noexcept {
	const bool heard = _state.traps_sigchld();
	const job_phase was = heard ? one.phase() : job_phase::running;
	bool news = false;
	for (job_process& p : one.processes) {
		while (p.now != job_phase::ended) {
			int status = 0;
			const pid_t got = reap(p.pid, WNOHANG | WUNTRACED | WCONTINUED, &status);
			if (got == 0)
				break;
			(void)one.note(p.pid, got > 0 ? status : kNoChild);
			news = true;
		}
	}
	if (heard && news) [[unlikely]]
		note_job_for_trap(one, was);
	go_on_with_rest(one);
}

void tree_walking_executor::poll_jobs(job_table* table) noexcept {
	if (table != nullptr && table->owner() == ::getpid())
		for (const tl::unique<job>& one : table->all())
			poll_job(*one);
}

void tree_walking_executor::look_at_jobs() noexcept { poll_jobs(own_jobs()); }

// The command that stopped has ended: the rest of its construct runs.
//
// NOT AFTER A CTRL-C OR A CTRL-\ (#542). The terminal signals the job's processes one
// after the other: the command may be dead of the key and reaped before the rest, which
// waits in the same group, has its own. So it is sent that here, and dies of it before it
// reads the "go". A `kill` of the command alone looks the same, and does the same in zsh.
// The rest has no trap yet (enter_subshell), so it cannot hear one key twice; where it
// ignores the signal, it goes on.
void tree_walking_executor::go_on_with_rest(job& one) noexcept {
	if (one.go < 0)
		return;
	int ended = 0;  // of the stage that decides, as for a pipeline that never stopped
	for (const job_process& p : one.processes) {
		if (p.pid == one.rest || p.beside)
			continue;
		if (p.now != job_phase::ended)
			return;
		if (!one.pipefail || p.status != 0)
			ended = p.status;
	}
	if (one.process(one.rest)->now == job_phase::running) {
		if (WIFSIGNALED(ended) && (WTERMSIG(ended) == SIGINT || WTERMSIG(ended) == SIGQUIT))
			(void)::kill(one.rest, WTERMSIG(ended));
		const char go = 'g';
		(void)::write(one.go, &go, 1);
		one.changed = false;
	}
	::close(std::exchange(one.go, -1));
	::close(std::exchange(one.go_reader, -1));
	tl::erase_if(one.processes,
	             [&one](const job_process& p) { return p.pid != one.rest && !p.beside; });
	one.process(one.rest)->text = std::move(one.whole);
}

// Outside a prompt, which has yet to tell of them.
void tree_walking_executor::forget_ended_jobs(job_table& table) {
	if (_state.interactive())
		return;
	for (size_t i = table.all().size(); i-- > 0;)
		if (const job& one = *table.all()[i]; one.phase() == job_phase::ended)
			forget_job(table, one, /*waited_for=*/false);
}

// Drops a job that has ended, keeping its status for a later `wait`.
void tree_walking_executor::forget_job(job_table& table, const job& one, bool waited_for) {
	if (!waited_for || style_of(_state) != job_style::zsh)
		table.remember(one);
	table.erase(one);
}

// zsh's go to the terminal, wherever the output of the `&`, `wait` or `fg` goes; bash's
// to standard error (#537).
void tree_walking_executor::tell_of_job(std::string_view said) const {
	if (_state.like_zsh() && _state.tty_fd() >= 0)
		write_to_terminal(_state, said);
	else
		put(said);
}

// Whether a `&` says `[1] 4242`. zsh: wherever it stands, unless `unsetopt monitor`.
// bash: with `set +m` too, but not in a `.`, a trap or $PROMPT_COMMAND. dash: never.
bool tree_walking_executor::tells_of_start() const noexcept {
	if (!_state.interactive())
		return false;
	switch (style_of(_state)) {
	case job_style::zsh:
		return _state.forms_process_groups() && _state.opts().job_notices;
	case job_style::bash:
		return !_state.in_subshell() && !in_layer() && !_in_prompt_command && _trap_running.none() &&
		       !_state.in_sourced_file();
	case job_style::dash:
		return false;
	}
	return false;
}

// Whether the end of one is told. bash's `set +m` says nothing of it.
bool tree_walking_executor::tells_of_end() const noexcept {
	return _state.like_zsh() ? _state.opts().job_notices
	                         : _state.forms_process_groups() || style_of(_state) != job_style::bash;
}

void tree_walking_executor::start_job(const tree& t, node_index n, std::span<const pid_t> pids) {
	job_table& table = jobs_to_add_to();
	const job_style style = style_of(_state);
	if (table.sweep_due()) {
		poll_jobs(&table);
		// bash and dash keep one until `jobs` or `wait` has told of it.
		if (style == job_style::zsh || table.size() >= 16)
			forget_ended_jobs(table);
	}
	job& one = table.add(style != job_style::bash);
	fill_job(one, t, n, pids);
	one.pipefail = _state.opts().pipefail;
	// bash's `%-` is never one that has ended.
	if (style == job_style::bash && table.previous() == nullptr && table.current() != nullptr)
		poll_job(*table.current());
	if (style != job_style::zsh || !_state.in_subshell())  // zsh's subshell has no current job
		table.started(one, style == job_style::bash);
	if (!tells_of_start())
		return;
	tl::string said{"["};
	said.append(tl::decimal{one.number});
	said.push_back(']');
	for (size_t i = style == job_style::zsh ? 0 : pids.size() - 1; i < pids.size(); ++i) {
		said.push_back(' ');
		said.append(tl::decimal{pids[i]});
	}
	said.push_back('\n');
	tell_of_job(said);
}

void tree_walking_executor::fill_job(job& one, const tree& t, node_index n,
                                     std::span<const pid_t> pids) {
	one.group = _state.forms_process_groups() ? pids.front() : 0;
	one.directory.assign(_state.logical_working_directory().view());
	const bool stages = t[n].kind == node_kind::pipeline && t[n].children_count >= pids.size();
	for (size_t i = 0; i < pids.size(); ++i) {
		job_process p;
		p.pid = pids[i];
		syntax::deparse_job(p.text, t, stages ? t.child_of(t[n], static_cast<uint32_t>(i)) : n);
		one.processes.push_back(std::move(p));
	}
}

job_line tree_walking_executor::line_for_jobs() const {
	job_line how;
	how.style = style_of(_state);
	how.home = _state.home_directory();
	if (option_on(_state, "longlistjobs"))
		how.listing = job_listing::pids;
	if (struct winsize size {}; _state.tty_fd() >= 0 &&
	                            ::ioctl(_state.tty_fd(), TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
		how.columns = size.ws_col;
	return how;
}

// A foreground job did not simply exit: a process of it stopped, or died of a
// signal. `status` is what the pipeline answers; `ended` are the wait statuses.
int tree_walking_executor::foreground_job_news(const tree& t, node_index n,
                                               std::span<const pid_t> pids,
                                               std::span<const int> ended, int status) {
	bool stopped = false;
	bool said = false;
	for (const int s : ended) {
		stopped = stopped || WIFSTOPPED(s);
		said = said || (WIFSIGNALED(s) && WTERMSIG(s) != SIGINT && WTERMSIG(s) != SIGPIPE);
	}
	const bool at_a_prompt = _state.interactive() && _state.forms_process_groups();
	if (!stopped) {
		if (!said || !at_a_prompt)
			return status;
		job_table table{0};
		job& one = table.add(true);
		fill_job(one, t, n, pids);
		for (size_t i = 0; i < pids.size(); ++i)
			(void)one.note(pids[i], ended[i]);
		say_death(table, one);
		return status;
	}
	if (_stage_job != nullptr && in_the_stage()) [[unlikely]]
		return suspend_stage_in_program(t, n, pids, ended);
	job_table& table = jobs_to_add_to();
	job& one = table.add(style_of(_state) != job_style::bash);
	fill_job(one, t, n, pids);
	one.pipefail = _state.opts().pipefail;
	for (size_t i = 0; i < pids.size(); ++i)
		(void)one.note(pids[i], ended[i]);
	status = one.status();
	const bool rest = at_a_prompt && hold_rest(t, n, one);
	if (rest && one.go < 0)
		return status;  // the child, told to go on
	job_has_stopped(table, one);
	if (rest)
		abandon_line(status);
	else if (_loop_depth > 0 && _state.interactive() && style_of(_state) == job_style::bash) {
		// bash leaves the loops, and goes on after them.
		_flow = control_flow::break_loop;
		_flow_level = _loop_depth;
	}
	return status;
}

// A job the shell was waiting for has stopped: it is the current one now, the
// terminal's modes are its, and the shell's own come back.
void tree_walking_executor::job_has_stopped(job_table& table, job& one) {
	table.stopped(one);
	one.changed = false;
	const int tty = _state.tty_fd();
	if (struct termios left {}; tty >= 0 && ::tcgetattr(tty, &left) == 0) {
		const struct termios* const own = _state.shell_modes();
		// The shell kept its line editing from the job (#500): no wish of the job's.
		if (_state.line_editing_withheld())
			left.c_lflag |= ICANON;
		one.modes = tl::make_unique<termios>(left);
		if (own != nullptr && own->c_cflag != 0)
			(void)::tcsetattr(tty, TCSADRAIN, own);
	}
	if (!_state.interactive())
		return;
	job_line how = line_for_jobs();
	how.foreground = how.style == job_style::zsh && how.listing == job_listing::plain;
	tl::string said{"\n"};  // after the terminal's `^Z`
	table.show(said, one, how);
	const tl::string here = _state.logical_working_directory();
	if (how.foreground && one.directory.view() != here.view()) {
		said.append("(pwd now: ");
		append_directory(said, here.view(), how.home);
		said.append(")\n");
	}
	tell_of_job(said);
}

void tree_walking_executor::say_death(const job_table& table, const job& one) {
	job_line how = line_for_jobs();
	how.foreground = how.listing == job_listing::plain;
	const int ended = one.wait_status();
	tl::string said;
	if (how.style == job_style::dash) {
		const char* const words = ::strsignal(WTERMSIG(ended));
		if (!WIFSIGNALED(ended) || words == nullptr)
			return;
		said.append(words);
		said.push_back('\n');
	} else {
		if (how.style == job_style::bash && !WIFSIGNALED(ended))
			return;
		table.show(said, one, how);
	}
	tell_of_job(said);
}

// WHAT IS LEFT OF A FUNCTION, A LOOP OR A GROUP when a command in it stops at a
// prompt: zsh's superjob. The shell forks here, from whatever depth it is at.
// The child is one more process of the job. It waits until the command has
// ended, and then runs what follows it, up to the end of the command the line
// is at. The shell abandons the line. True in both: the child has `go` closed.
//
// zsh and lesh presets; bash and dash go on in the shell. So does zsh in a
// `.` script, and after a command of the line's own list.
bool tree_walking_executor::hold_rest(const tree& t, node_index n, job& one) {
	uint32_t offset = 0;
	// The rest has gone with a job already (#523).
	if (_abandoned_with.has_value()) [[unlikely]]
		return false;
	if (place_in_line(t, n, offset) != line_place::inside || !fork_rest(one, false, false))
		return false;
	if (one.go < 0)
		return true;
	syntax::deparse_job(one.whole, *_line_tree, running_command(*_line_tree, offset));
	// A function's name says more than the command inside it.
	one.named_whole = _function_depth > 0;
	return true;
}

// `of_stage`: of a pipeline's last stage. `leaves`: the child ends with that and
// not with the line.
bool tree_walking_executor::fork_rest(job& one, bool of_stage, bool leaves) {
	int ends[2];
	if (::pipe(ends) != 0)
		return false;
	for (int& end : ends) {
		const int high = ::fcntl(end, F_DUPFD_CLOEXEC, 10);
		if (high < 0)
			continue;
		::close(std::exchange(end, high));
	}
	std::fflush(nullptr);
	const pid_t pid = fork_child();
	if (pid < 0) {
		report_no_process(errno);
		::close(ends[0]);
		::close(ends[1]);
		return false;
	}
	if (pid == 0) {
		::close(ends[1]);
		join_job(one.group, /*foreground=*/false, 0);
		_state.enter_subshell(/*pipeline_stage=*/of_stage);
		drop_unhanded_process_subs();
		_exit_trap_ran = false;
		(void)own_jobs();
		goes_on_in_child(of_stage && leaves);
		char go = 0;
		ssize_t got = 0;
		while ((got = ::read(ends[0], &go, 1)) < 0 && errno == EINTR) {
		}
		::close(ends[0]);
		if (got <= 0)
			_exit(128 + SIGHUP);  // the shell is gone
		if (!leaves)
			become_rest();
		one.go = -1;
		return true;
	}
	(void)::setpgid(pid, one.group);
	one.go_reader = ends[0];
	one.go = ends[1];
	one.rest = pid;
	job_process p;
	p.pid = pid;
	one.processes.push_back(std::move(p));
	return true;
}

// Where `n` stands in the line typed at the prompt, under zsh's rules for a stop:
// `nowhere` in a trap, a startup file, or with no line. `offset` is where the line
// is at.
auto tree_walking_executor::place_in_line(const tree& t, node_index n, uint32_t& offset) const
	-> line_place {
	if (_line_tree == nullptr || !_state.like_zsh())
		return line_place::nowhere;
	offset = t.span_of(t[n]).offset;
	bool inside = inside_a_construct(t, n);
	using kind = shell_state::call_frame::kind;
	for (const shell_state::call_frame* f = &_state.call_frame_now(); f != nullptr; f = f->outer) {
		if (f->what == kind::trap || f->what == kind::startup)
			return line_place::nowhere;
		inside = inside || f->what == kind::function || f->what == kind::eval;
		if (f->caller != nullptr && f->caller->tree == _line_tree)
			offset = f->caller->offset;
	}
	return inside ? line_place::inside : line_place::at_top;
}

// In a child that goes on with the line: it ends with the command it is at, and
// the child with it.
void tree_walking_executor::become_rest() noexcept {
	const_cast<tree*>(_line_tree)->end_at_running_command();
	_input_ended = true;
	_holds_rest = true;
}

[[noreturn]] void tree_walking_executor::leave_rest(int status) {
	int from_trap = 0;
	if (run_exit_trap(from_trap))
		status = from_trap;
	std::fflush(nullptr);
	finish_orphan_writers();
	_exit(status & 0xFF);
}

// Waits for a job in the foreground until none of its processes runs.
void tree_walking_executor::await_job(job& one) {
	while (one.phase() == job_phase::running) {
		int status = 0;
		pid_t got = one.group != 0 ? reap(-one.group, WUNTRACED, &status) : -1;
		if (got <= 0) {
			// None is left in the group: one that made its own, by its pid.
			for (const job_process& p : one.processes)
				if (p.now == job_phase::running && (p.pid != one.rest || one.go < 0)) {
					got = p.pid;
					break;
				}
			if (got <= 0)
				return;
			if (reap(got, WUNTRACED, &status) <= 0)
				status = kNoChild;
		}
		(void)one.note(got, status);
		go_on_with_rest(one);
	}
}

// The stages of a foreground pipeline under job control, until each has stopped
// or ended, whichever says so first: a stage that stopped, wherever it stands,
// ends the wait once no other stage runs (#161 left the middle one hanging).
void tree_walking_executor::await_stages(pid_t group, std::span<const pid_t> pids,
                                         std::span<int> ended, bool timed,
                                         std::span<const job_phase> now) {
	tl::arena_array<bool> settled{_pool, pids.size()};
	size_t left = 0;
	for (size_t i = 0; i < pids.size(); ++i) {
		settled.push(!now.empty() && now[i] != job_phase::running);
		left += settled[i] ? 0 : 1;
	}
	while (left > 0) {
		int status = 0;
		pid_t got = 0;
		if (live_stage() != nullptr) [[unlikely]] {
			// Inside such a stage the group has its producers too.
			tl::arena_array<pid_t> waited{_pool, pids.size()};
			for (size_t i = 0; i < pids.size(); ++i)
				if (!settled[i])
					waited.push(pids[i]);
			got = reap_in_stage({waited.data(), waited.size()}, WUNTRACED, &status);
		} else {
			got = reap(-group, WUNTRACED, &status);
		}
		size_t which = 0;
		if (got > 0) {
			while (which < pids.size() && pids[which] != got)
				++which;
			if (which == pids.size())
				continue;  // no stage: not this pipeline's to answer for
		} else {
			// None is left in the group: a stage that made its own, by its pid.
			while (settled[which])
				++which;
			(void)reap(pids[which], WUNTRACED, &status);
		}
		ended[which] = status;
		if (timed) [[unlikely]]
			timed_stage_over(which);
		left -= settled[which] ? 0 : 1;
		settled[which] = true;
	}
}

// `fg` and `bg`. A stopped job goes on; `fg` hands it the terminal with the
// modes it left and waits.
int tree_walking_executor::continue_job(job_table& table, job& one, bool background) {
	const bool was_stopped = one.phase() == job_phase::stopped;
	one.goes_on();
	one.changed = false;
	table.resumed(one, background);
	job_line how = line_for_jobs();
	how.continued = was_stopped;
	tl::string said;
	const tl::string here = _state.logical_working_directory();
	if (how.style == job_style::zsh) {
		how.directory = !background && one.directory.view() != here.view();
		table.show(said, one, how);
		tell_of_job(said);
	} else {
		if (background) {
			said.push_back('[');
			said.append(tl::decimal{one.number});
			said.push_back(']');
			if (how.style == job_style::bash)
				said.append(&one == table.current() ? "+" : &one == table.previous() ? "-" : " ");
			said.push_back(' ');
		}
		one.append_text(said);
		if (background && how.style == job_style::bash)
			said.append(" &");
		if (!background && how.style == job_style::bash && one.directory.view() != here.view()) {
			said.append("\t(wd: ");
			said.append(one.directory.view());
			said.push_back(')');
		}
		said.push_back('\n');
		write_captured(said);
		std::fflush(stdout);
	}
	if (background) {
		if (one.group != 0)
			(void)::kill(-one.group, SIGCONT);
		return 0;
	}
	const int tty = _state.tty_fd();
	keyboard_relay relay;
	if (hands_over_terminal())
		relay.begin(_state.signals(), tty);
	if (tty >= 0) {
		if (one.modes != nullptr) {
			struct termios modes = *one.modes;
			if (_state.line_editing_withheld()) {
				modes.c_lflag &= ~static_cast<tcflag_t>(ICANON);
				modes.c_cc[VMIN] = 1;
				modes.c_cc[VTIME] = 0;
			}
			(void)::tcsetattr(tty, TCSADRAIN, &modes);
		}
		(void)::tcsetpgrp(tty, one.group);
	}
	relay.to(one.group);
	(void)::kill(-one.group, SIGCONT);
	await_job(one);
	relay.end();
	reclaim_terminal();
	const int ended = one.wait_status();
	const int status = one.status();
	if (one.phase() == job_phase::stopped) {
		job_has_stopped(table, one);
		return status;
	}
	note_interrupt_after_handoff(ended);
	if (WIFSIGNALED(ended) && WTERMSIG(ended) != SIGINT && WTERMSIG(ended) != SIGPIPE &&
	    _state.interactive())
		say_death(table, one);
	forget_job(table, one, /*waited_for=*/true);
	return status;
}

// A builtin's output, into the `$( )` it runs in when there is one.
void tree_walking_executor::write_captured(std::string_view text) {
	if (tl::string* const sink = _state.captured_output(); sink != nullptr)
		sink->append(text);
	else
		(void)std::fwrite(text.data(), 1, text.size(), stdout);
}

// The job a `%` word names, or the complaint each shell makes. The status is
// the caller's.
job* tree_walking_executor::job_named(const job_table* table, const char* who, const char* spec) {
	const job_style style = style_of(_state);
	job* found = nullptr;
	// A script of zsh's has no job any more once it ended. `wait %1` still
	// answers for one: the status would be lost.
	if (style == job_style::zsh && table != nullptr && table == own_jobs() &&
	    std::strcmp(who, "wait") != 0)
		forget_ended_jobs(*own_jobs());
	using lookup = job_table::lookup;
	const std::string_view text{spec};
	lookup how = lookup::none;
	if (table != nullptr)
		how = table->find(text, style, found);
	else if (text.empty() || text == "%" || text == "%%" || text == "%+")
		how = lookup::no_current;
	else if (text == "%-")
		how = lookup::no_previous;
	else if (!is_number(text.substr(text.starts_with('%'))))
		how = lookup::no_name;
	if (how == lookup::found)
		return found;
	if (style == job_style::zsh) {
		if (_state.opts().on(zsh_opt::opt::posixbuiltins) && std::strcmp(who, "wait") == 0)
			return nullptr;  // zsh's `wait` says nothing then
		if (how == lookup::no_current)
			report_zsh(who, "no current job");
		else if (how == lookup::no_previous)
			report_zsh(who, "no previous job");
		else if (how == lookup::no_name)
			report_zsh(who, "job not found: %s", spec + (spec[0] == '%' ? 1 : 0));
		else
			report_zsh(who, "%s%s: no such job", spec[0] == '%' ? "" : "%", spec);
	} else if (style == job_style::bash) {
		if (how == lookup::ambiguous)
			report("%s: %s: ambiguous job spec", who, spec + (spec[0] == '%' ? 1 : 0));
		if (how == lookup::ambiguous && std::strcmp(who, "jobs") != 0)
			return nullptr;
		if (how == lookup::no_current && text.empty())
			report("%s: current: no such job", who);
		else
			report("%s: %s: no such job", who, spec);
	} else if (how == lookup::no_current) {
		report("%s: No current job", who);
	} else if (how == lookup::no_previous) {
		report("%s: No previous job", who);
	} else if (how == lookup::ambiguous) {
		report("%s: %s: ambiguous", who, spec);
	} else {
		report("%s: No such job: %s", who, spec);
	}
	return nullptr;
}

int tree_walking_executor::run_fg_bg(char* const* argv, bool background) {
	const char* const who = background ? "bg" : "fg";
	const job_style style = style_of(_state);
	size_t at = 1;
	if (argv[at] != nullptr && argv[at][0] == '-' && argv[at][1] != '\0') {
		if (std::strcmp(argv[at], "--") == 0) {
			++at;
		} else if (style == job_style::zsh) {
			report_zsh(who, "bad option: -%c", argv[at][1]);
			return 1;
		} else {
			report(style == job_style::bash ? "%s: -%c: invalid option" : "%s: Illegal option -%c",
			       who, argv[at][1]);
			return 2;
		}
	}
	job_table* const table = own_jobs();
	if (!_state.forms_process_groups()) {
		if (style == job_style::zsh) {
			report_zsh(who, "no job control in this shell.");
			return 1;
		}
		if (style == job_style::bash) {
			report("%s: no job control", who);
			return 1;
		}
		const char* const named = argv[at] != nullptr ? argv[at] : "%%";
		if (const job* const one = job_named(table, who, named); one != nullptr)
			report("%s: job %s not created under job control", who, named);
		return 2;
	}
	poll_jobs(table);
	int status = 0;
	const char* const none[] = {"", nullptr};
	const char* const* specs = argv[at] != nullptr ? argv + at : none;
	for (; *specs != nullptr; ++specs) {
		job* const one = job_named(table, who, *specs);
		if (one == nullptr) {
			status = style == job_style::zsh ? (**specs == '\0' ? 1 : 127)
			                                 : style == job_style::bash ? 1 : 2;
			if (style == job_style::zsh)
				return status;
			continue;
		}
		if (background && one->phase() == job_phase::running && style != job_style::dash) {
			if (style == job_style::zsh) {
				report_zsh(who, "job already in background");
				status = 1;
			} else {
				report("bg: job %u already in background", one->number);
			}
			continue;
		}
		if (one->phase() == job_phase::ended) {
			if (style == job_style::zsh)
				report_zsh(who, "job has terminated");
			else
				report("%s: job has terminated", who);
			forget_job(*table, *one, /*waited_for=*/false);
			status = 1;
			continue;
		}
		if (one->group == 0) {
			if (style == job_style::zsh)
				report_zsh(who, "job %u started without job control", one->number);
			else
				report("%s: job %u started without job control", who, one->number);
			status = 1;
			continue;
		}
		status = continue_job(*table, *one, background);
		if (!background && _flow != control_flow::normal)
			return status;
	}
	return status;
}

// `%2` as a command is `fg %2`, in every shell but dash. Under zsh's
// autoresume a word that a stopped job's command starts with is, too.
int tree_walking_executor::resume_by_name(char* const* argv) {
	if (style_of(_state) == job_style::dash)
		return -1;
	if (argv[0][0] != '%') {
		job_table* const table = own_jobs();
		if (argv[1] != nullptr || table == nullptr || !_state.forms_process_groups() ||
		    !option_on(_state, "autoresume"))
			return -1;
		poll_jobs(table);
		tl::string text;
		for (const tl::unique<job>& one : table->all()) {
			text.clear();
			one->append_text(text);
			if (one->phase() == job_phase::stopped && text.view().starts_with(argv[0]))
				return continue_job(*table, *one, /*background=*/false);
		}
		return -1;
	}
	char name[] = "fg";
	tl::vector<char*> words;
	words.push_back(name);
	for (; *argv != nullptr; ++argv)
		words.push_back(*argv);
	words.push_back(nullptr);
	return run_fg_bg(words.data(), /*background=*/false);
}

int tree_walking_executor::background_by_name(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.kind != node_kind::simple_command || self.children_count != 1 ||
	    t[t.child_of(self, 0)].kind != node_kind::word)
		return -1;
	const tl::string word{t.text_of(self)};
	char name[] = "bg";
	char* const argv[] = {name, const_cast<char*>(word.c_str()), nullptr};
	return run_fg_bg(argv, /*background=*/true);
}

int tree_walking_executor::run_jobs(char* const* argv) {
	const job_style style = style_of(_state);
	job_line how = line_for_jobs();
	how.listing = job_listing::plain;  // longlistjobs is about notices
	_listed_jobs = _listed_jobs || (style != job_style::dash && !_state.in_subshell());
	bool running = false;
	bool stopped = false;
	bool pids_alone = false;
	bool changed_only = false;
	size_t at = 1;
	for (; is_option_word(_state, argv[at]); ++at) {
		if (ends_options(_state, argv[at])) {
			++at;
			break;
		}
		for (const char* c = argv[at] + 1; *c != '\0'; ++c) {
			if (*c == 'l') {
				how.listing = job_listing::pids;
			} else if (*c == 'p') {
				pids_alone = style != job_style::zsh;
				how.listing = job_listing::leader;
			} else if (*c == 'r' && style != job_style::dash) {
				running = true;
			} else if (*c == 's' && style != job_style::dash) {
				stopped = true;
			} else if (*c == 'd' && style == job_style::zsh) {
				how.directory = true;
			} else if (*c == 'n' && style == job_style::bash) {
				changed_only = true;
			} else if (*c == 'x' && style == job_style::bash) {
				return run_jobs_command(argv + at + 1);
			} else if (style == job_style::zsh) {
				report_zsh("jobs", "bad option: -%c", *c);
				return 1;
			} else if (style == job_style::bash) {
				report("jobs: -%c: invalid option", *c);
				std::fputs("jobs: usage: jobs [-lnprs] [jobspec ...] or jobs -x command [args]\n",
				           stderr);
				return 2;
			} else {
				report("jobs: Illegal option -%c", *c);
				return 2;
			}
		}
	}
	job_table* const table = const_cast<job_table*>(jobs_in_sight());
	poll_jobs(table);
	const tl::string here = _state.logical_working_directory();
	how.here = here.view();
	tl::string said;
	const bool own = table != nullptr && table == own_jobs();
	const auto show = [&](job& one) {
		if (own && one.phase() == job_phase::ended && style == job_style::zsh) {
			// zsh told of it when it ended, or says nothing in a script.
			if (!_state.interactive()) {
				forget_job(*table, one, /*waited_for=*/false);
				return;
			}
		}
		if ((running != stopped &&
		     one.phase() != (running ? job_phase::running : job_phase::stopped)) ||
		    (changed_only && !one.changed))
			return;
		if (pids_alone) {
			said.append(tl::decimal{one.group != 0 ? one.group : one.processes[0].pid});
			said.push_back('\n');
			return;
		}
		table->show(said, one, how);
		one.changed = false;
		if (own && one.phase() == job_phase::ended)
			forget_job(*table, one, /*waited_for=*/false);
	};
	int status = 0;
	if (argv[at] != nullptr) {
		for (; argv[at] != nullptr; ++at) {
			if (job* const one = job_named(table, "jobs", argv[at]); one != nullptr) {
				show(*one);
				continue;
			}
			status = style == job_style::zsh ? 127 : style == job_style::bash ? 1 : 2;
			if (style != job_style::bash)
				break;
		}
	} else if (table != nullptr) {
		tl::vector<uint32_t> order;
		// dash lists the current one first, then the one before.
		if (style == job_style::dash) {
			for (const job* const first : {table->current(), table->previous()})
				if (first != nullptr)
					order.push_back(first->number);
			for (size_t i = table->all().size(); i-- > 0;)
				if (const uint32_t n = table->all()[i]->number;
				    std::ranges::find(order, n) == order.end())
					order.push_back(n);
		} else {
			for (const tl::unique<job>& one : table->all())
				order.push_back(one->number);
		}
		for (const uint32_t n : order)
			show(*table->numbered(n));
	}
	write_captured(said);
	return status;
}

// bash's `jobs -x command args`: each `%n` becomes its job's group leader.
int tree_walking_executor::run_jobs_command(char* const* argv) {
	if (*argv == nullptr)
		return 0;
	tl::string line{"command"};
	const auto quote = [&line](std::string_view word) {
		line.append(" '");
		for (const char c : word)
			line.append(c == '\'' ? std::string_view{"'\\''"} : std::string_view{&c, 1});
		line.push_back('\'');
	};
	for (; *argv != nullptr; ++argv) {
		job* one = nullptr;
		if (job_table* const table = own_jobs();
		    (*argv)[0] == '%' && table != nullptr &&
		    table->find(*argv, job_style::bash, one) == job_table::lookup::found)
			quote(tl::decimal{one->group != 0 ? one->group : one->processes[0].pid});
		else
			quote(*argv);
	}
	return run_source(line);
}

// `kill %n`: to the group under job control, to each process without.
int tree_walking_executor::signal_job(const char* spec, int signo) {
	const job_table* const table = jobs_in_sight();
	poll_jobs(const_cast<job_table*>(table));
	job* const one = job_named(table, "kill", spec);
	if (one == nullptr)
		return style_of(_state) == job_style::dash ? 2 : 1;
	bool sent = false;
	if (one->group != 0) {
		sent = ::kill(-one->group, signo) == 0;
	} else {
		for (const job_process& p : one->processes)
			if (p.now != job_phase::ended)
				sent = ::kill(p.pid, signo) == 0 || sent;
	}
	if (!sent) {
		const int error = one->phase() == job_phase::ended ? ESRCH : errno;
		if (_state.like_zsh()) {
			tl::string what{"kill "};
			what.append(spec);
			what.append(" failed");
			report_zsh_reason("kill", what.view(), error);
		} else {
			report("kill: (%d) - %s", static_cast<int>(one->processes[0].pid), std::strerror(error));
		}
		return 1;
	}
	// A stopped job acts on a signal once it runs.
	if (one->phase() == job_phase::stopped && signo != 0 && signo != SIGKILL && signo != SIGCONT &&
	    signo != SIGSTOP && signo != SIGTSTP && signo != SIGTTIN && signo != SIGTTOU) {
		(void)::kill(one->group != 0 ? -one->group : one->processes[0].pid, SIGCONT);
		// Running to zsh from here on, so a `wait` waits for its end; bash and
		// dash have it as stopped until they hear of it.
		if (_state.like_zsh())
			one->goes_on();
	}
	return 0;
}

// --- wait ---------------------------------------------------------------------

// Until every process of the job has ended: its status, or 128 and the signal
// that came first, with the job still there to wait for.
int tree_walking_executor::wait_for_job(job_table& table, job& one, int& signo,
                                        bool by_pid) {
	for (;;) {
		// Under job control it may have ended or stopped since; else the wait
		// below says all there is to know, in one call.
		if (_state.forms_process_groups())
			poll_job(one);
		const auto left = std::ranges::find_if(one.processes, [&one](const job_process& p) {
			return p.now != job_phase::ended && (p.pid != one.rest || one.go < 0);
		});
		if (left == one.processes.end())
			break;
		const pid_t pid = left->pid;
		if ((signo = await_exit(pid)) != 0)
			return 128 + signo;
		if (hung_up()) [[unlikely]]
			return 128 + SIGHUP;
		if (_state.traps_sigchld()) [[unlikely]] {
			// The trap ran `wait` or `disown` itself.
			if (table.with_process(pid) != &one) {
				int known = 0;
				return table.recall(pid, /*keep=*/!_state.like_zsh(), known) ? known : 0;
			}
			if (one.process(pid)->now == job_phase::ended)
				continue;  // reaped with the other jobs
		}
		const job_phase was = one.phase();
		int status = 0;
		const pid_t got = reap(pid, foreground_flags(), &status);
		if (got <= 0 && hung_up()) [[unlikely]]
			return 128 + SIGHUP;
		(void)one.note(pid, got > 0 ? status : kNoChild);
		if (_state.traps_sigchld()) [[unlikely]] {
			note_job_for_trap(one, was);
			if (_state.current_emulation().shell == emulation::sh)
				await_sigchld();
		}
		if (one.phase() == job_phase::stopped)
			return one.status();
	}
	const int status = one.status();
	if (_state.interactive() && _state.forms_process_groups() && tells_of_end()) {
		// `unsetopt notify`: at the next prompt.
		if (_state.like_zsh() && !_state.opts().notify) {
			one.changed = true;
			return status;
		}
		tl::string said;
		table.show(said, one, line_for_jobs());
		tell_of_job(said);
	}
	// zsh and dash answer a later `wait` for its pid as well.
	forget_job(table, one, by_pid);
	return status;
}

// zsh's `wait` for a job that has stopped sends it on, or it would wait for ever, with
// job control and without (#535).
void tree_walking_executor::let_go_on(job& one) noexcept {
	poll_job(one);
	if (one.phase() != job_phase::stopped)
		return;
	if (one.group != 0)
		(void)::kill(-one.group, SIGCONT);
	else
		for (const job_process& p : one.processes)
			if (p.now == job_phase::stopped)
				(void)::kill(p.pid, SIGCONT);
	one.goes_on();
}

// --- disown -------------------------------------------------------------------

void tree_walking_executor::disown_job(job_table& table, const job& one) {
	for (const job_process& p : one.processes)
		if (p.now != job_phase::ended)
			_disowned.push_back(p.pid);
	table.erase(one);
}

int tree_walking_executor::run_disown(char* const* argv) {
	const job_style style = style_of(_state);
	bool all = false;
	bool running = false;
	bool no_hangup = false;
	size_t at = 1;
	for (; argv[at] != nullptr && argv[at][0] == '-' && argv[at][1] != '\0'; ++at) {
		if (std::strcmp(argv[at], "--") == 0) {
			++at;
			break;
		}
		for (const char* c = argv[at] + 1; *c != '\0'; ++c) {
			if (style == job_style::bash && *c == 'a') {
				all = true;
			} else if (style == job_style::bash && *c == 'r') {
				running = true;
			} else if (style == job_style::bash && *c == 'h') {
				no_hangup = true;
			} else if (style == job_style::bash) {
				report("disown: -%c: invalid option", *c);
				std::fputs("disown: usage: disown [-h] [-ar] [jobspec ... | pid ...]\n", stderr);
				return 2;
			} else {
				report_zsh("disown", "bad option: -%c", *c);
				return 1;
			}
		}
	}
	job_table* const table = own_jobs();
	poll_jobs(table);
	const auto disown = [&](job& one) {
		if (no_hangup) {
			one.no_hangup = true;
			return;
		}
		if (one.phase() == job_phase::stopped) {
			const int leader = static_cast<int>(one.group != 0 ? one.group : one.processes[0].pid);
			if (style == job_style::bash)
				report("warning: deleting stopped job %u with process group %d", one.number, leader);
			else if (option_on(_state, "autocontinue"))
				(void)::kill(-leader, SIGCONT);
			else
				report_zsh("disown", "warning: job is suspended, use `kill -CONT -%d' to resume",
				           leader);
		}
		disown_job(*table, one);
	};
	if (argv[at] == nullptr && (all || running)) {
		for (size_t i = table != nullptr ? table->all().size() : 0; i-- > 0;)
			if (job& one = *table->all()[i]; !running || one.phase() == job_phase::running)
				disown(one);
		return 0;
	}
	if (argv[at] == nullptr) {
		job* const one = table != nullptr ? table->current() : nullptr;
		if (one == nullptr || one->phase() == job_phase::ended) {
			if (style == job_style::bash)
				report("disown: current: no such job");
			else
				report_zsh("disown", "no current job");
			return 1;
		}
		disown(*one);
		return 0;
	}
	int status = 0;
	for (; argv[at] != nullptr; ++at) {
		job* one = nullptr;
		if (argv[at][0] == '%') {
			one = job_named(table, "disown", argv[at]);
		} else {
			// By pid, as bash's; and as zsh's, by the command's name.
			const numeric_result pid = parse_integer(argv[at], numeric_site::wait_pid_operand);
			if (table != nullptr) {
				if (pid.status == numeric_parse::ok) {
					one = table->with_process(static_cast<pid_t>(pid.value));
					if (one == nullptr)
						(void)table->find(argv[at], style, one);
				} else {
					(void)table->find(argv[at], style, one);
				}
			}
			if (one == nullptr) {
				if (style == job_style::bash)
					report("disown: %s: no such job", argv[at]);
				else
					report_zsh("disown", "job not found: %s", argv[at]);
			}
		}
		if (one == nullptr)
			status = style == job_style::zsh ? 127 : 1;
		else
			disown(*one);
	}
	return status;
}

// --- what the session asks ----------------------------------------------------

bool tree_walking_executor::job_news(tl::string& out) {
	job_table* const table = own_jobs();
	if (table == nullptr)
		return false;
	poll_jobs(table);
	job_line how = line_for_jobs();
	const size_t before = out.size();
	for (size_t i = 0; i < table->all().size();) {
		job& one = *table->all()[i];
		if (!one.changed) {
			++i;
			continue;
		}
		one.changed = false;
		if (one.phase() == job_phase::stopped)
			table->stopped(one);
		const tl::string here = _state.logical_working_directory();
		how.here = here.view();
		if (one.phase() == job_phase::stopped || tells_of_end())
			table->show(out, one, how);
		if (one.phase() == job_phase::ended)
			forget_job(*table, one, /*waited_for=*/false);
		else
			++i;
	}
	return out.size() != before;
}

bool tree_walking_executor::has_job_news() {
	job_table* const table = own_jobs();
	if (table == nullptr)
		return false;
	poll_jobs(table);
	if (_state.like_zsh() && _trap_news != 0)
		return true;
	for (const tl::unique<job>& one : table->all())
		if (one->changed)
			return true;
	return false;
}

// zsh's CHECK_JOBS and CHECK_RUNNING_JOBS, of which the first job left decides;
// bash and dash stay for a stopped job, and bash with `shopt -s checkjobs` for
// a running one too, and lists them.
bool tree_walking_executor::jobs_object() {
	job_table* const table = own_jobs();
	if (table == nullptr)
		return false;
	poll_jobs(table);
	const job_style style = style_of(_state);
	const bool checks = option_on(_state, "checkjobs");
	const bool checks_running =
		style == job_style::zsh ? option_on(_state, "checkrunningjobs") : checks;
	const job* running = nullptr;
	const job* stopped = nullptr;
	for (size_t i = table->all().size(); i-- > 0;) {
		const job& one = *table->all()[i];
		if (one.phase() == job_phase::stopped)
			stopped = &one;
		else if (one.phase() == job_phase::running && checks_running)
			running = &one;
	}
	if ((style == job_style::zsh && !checks) || (running == nullptr && stopped == nullptr))
		return false;
	if (style == job_style::zsh) {
		report_zsh("", stopped != nullptr && (running == nullptr || stopped->number < running->number)
		                   ? "you have suspended jobs."
		                   : "you have running jobs.");
		return true;
	}
	if (style == job_style::dash) {
		put("You have stopped jobs.\n");
		return true;
	}
	tl::string out;
	out = stopped != nullptr ? "There are stopped jobs.\n" : "There are running jobs.\n";
	if (checks)
		for (const tl::unique<job>& one : table->all())
			table->show(out, *one, line_for_jobs());
	put(out);
	return true;
}

job_count tree_walking_executor::count_jobs() const {
	job_count count;
	auto* const self = const_cast<tree_walking_executor*>(this);
	// bash's `\j` in a subshell still counts the shell's jobs; zsh's `%j` does not.
	const job_table* const table =
		_state.current_emulation().shell == emulation::bash ? self->jobs_in_sight() : self->own_jobs();
	if (table == nullptr)
		return count;
	self->poll_jobs(const_cast<job_table*>(table));
	for (const tl::unique<job>& one : table->all()) {
		count.running += one->phase() == job_phase::running ? 1 : 0;
		count.stopped += one->phase() == job_phase::stopped ? 1 : 0;
	}
	return count;
}

void tree_walking_executor::list_jobs(tl::vector<shell_state::job_row>& out) const {
	const job_table* const table = const_cast<tree_walking_executor*>(this)->jobs_in_sight();
	const_cast<tree_walking_executor*>(this)->poll_jobs(const_cast<job_table*>(table));
	if (table == nullptr)
		return;
	for (const tl::unique<job>& one : table->all()) {
		if (one->phase() == job_phase::ended)
			continue;
		shell_state::job_row row;
		row.number = one->number;
		row.stopped = one->phase() == job_phase::stopped;
		row.directory.assign(one->directory.view());
		one->append_text(row.text);
		row.state.append(row.stopped ? "suspended:" : "running:");
		row.state.append(one.get() == table->current()    ? "+"
		                 : one.get() == table->previous() ? "-"
		                                                  : "");
		for (const job_process& p : one->processes) {
			row.state.push_back(':');
			row.state.append(tl::decimal{p.pid});
			row.state.push_back('=');
			append_state(row.state, p);
		}
		out.push_back(std::move(row));
	}
}

std::size_t tree_walking_executor::hang_up_jobs() noexcept {
	job_table* const table = own_jobs();
	if (table == nullptr)
		return 0;
	poll_jobs(table);
	std::size_t told = 0;
	for (const tl::unique<job>& one : table->all()) {
		if (one->phase() == job_phase::ended || one->no_hangup)
			continue;
		const bool stopped = one->phase() == job_phase::stopped;
		const pid_t leader = one->group != 0 ? one->group : one->processes[0].pid;
		const bool sent = ::kill(-leader, SIGHUP) == 0 || ::kill(leader, SIGHUP) == 0;
		// A stopped one dies of it only when it runs, and is not counted: zsh.
		if (stopped)
			(void)::kill(-leader, SIGCONT);
		else
			told += sent ? 1 : 0;
	}
	return told;
}

pid_t tree_walking_executor::abandon_child(pid_t got, pid_t pid, int* status) noexcept {
	// A job, told with the others or not at all (no_hup).
	if (pid <= 0 || (_jobs != nullptr && _jobs->with_process(pid) != nullptr))
		return got;
	siginfo_t info{};
	if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0)
		return got;  // no child
	// What a script waited for lives on (#536).
	if (_state.signals().ended_by() == 0 && ::kill(-pid, SIGHUP) != 0)
		(void)::kill(pid, SIGHUP);
	if (status != nullptr)
		*status = hung_up_by();
	return pid;
}

void tree_walking_executor::reap_disowned() noexcept {
	tl::erase_if(_disowned, [this](pid_t pid) {
		int ignored = 0;
		return reap(pid, WNOHANG, &ignored) != 0;
	});
}

bool shell_state::line_editing_withheld() const noexcept {
	return _shell_modes != nullptr && _shell_modes->c_cflag != 0
	       && (_shell_modes->c_lflag & ICANON) == 0;
}

bool shell_state::keeps_line_editing_off([[maybe_unused]] int tty) noexcept {
#if defined(__APPLE__)
	if (_shell_modes == nullptr || _shell_modes->c_cflag == 0 || ::getpid() != process_id_value()
	    || (tty != tty_fd() && ::tcgetpgrp(tty) != ::tcgetpgrp(tty_fd())))
		return false;
	int queued = 0;
	const bool keeps = ::ioctl(tty, FIONREAD, &queued) != 0 || queued != 0;
	if (keeps)
		_shell_modes->c_lflag &= ~static_cast<tcflag_t>(ICANON);
	else
		_shell_modes->c_lflag |= ICANON;
	return keeps;
#else
	return false;
#endif
}

void shell_state::set_job_control(bool on) noexcept {
	if (on == _forms_process_groups)
		return;
	_forms_process_groups = on;
	if (!on) {
		_tty_fd = -1;
		return;
	}
	const int fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	_tty_fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
	::close(fd);
	if (_tty_fd >= 0 && ::tcgetpgrp(_tty_fd) != ::getpgrp()) {
		::close(_tty_fd);
		_tty_fd = -1;
	}
	if (_tty_fd < 0)
		return;
	// The shell takes the terminal back from its jobs, and is not one of them.
	for (const int signo : {SIGTTOU, SIGTTIN, SIGTSTP})
		(void)::signal(signo, SIG_IGN);
}

} // namespace lesh::runtime
