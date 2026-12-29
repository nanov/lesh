// The job table and its words (#275); see jobs.h.

#include "runtime/jobs.h"

#include "leshtl/decimal.h"
#include "runtime/zsh_tables.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <csignal>
#include <cstring>

#include <sys/wait.h>
#include <unistd.h>

namespace lesh::runtime {

job::~job() {
	if (go >= 0)
		::close(go);
	if (go_reader >= 0)
		::close(go_reader);
}

job_phase job::phase() const noexcept {
	bool stopped = false;
	for (const job_process& one : processes) {
		// It waits for the command that stopped, and says nothing of the job.
		if (one.pid == rest && go >= 0)
			continue;
		if (one.now == job_phase::running)
			return job_phase::running;
		stopped = stopped || one.now == job_phase::stopped;
	}
	return stopped ? job_phase::stopped : job_phase::ended;
}

int job::wait_status() const noexcept {
	if (processes.empty())
		return 0;
	if (phase() == job_phase::stopped) {
		for (size_t i = processes.size(); i-- > 0;)
			if (processes[i].now == job_phase::stopped)
				return processes[i].status;
	}
	if (pipefail)
		for (size_t i = processes.size(); i-- > 0;)
			if (processes[i].status != 0)
				return processes[i].status;
	return processes.back().status;
}

int job::status() const noexcept {
	const int s = wait_status();
	if (WIFSTOPPED(s))
		return 128 + WSTOPSIG(s);
	return WIFSIGNALED(s) ? 128 + WTERMSIG(s) : WEXITSTATUS(s);
}

job_process* job::process(pid_t pid) noexcept {
	for (job_process& one : processes)
		if (one.pid == pid)
			return &one;
	return nullptr;
}

void job::append_text(tl::string& out) const {
	if (named_whole && go >= 0) {
		out.append(whole.view());
		return;
	}
	bool first = true;
	for (const job_process& one : processes) {
		if ((one.pid == rest && go >= 0) || one.within)
			continue;
		if (!first)
			out.append(" | ");
		first = false;
		out.append(one.text.view());
	}
}

bool job::note(pid_t pid, int wait_status) noexcept {
	job_process* const one = process(pid);
	if (one == nullptr)
		return false;
	const job_phase was = phase();
	if (WIFCONTINUED(wait_status)) {
		one->now = job_phase::running;
		one->status = 0;
	} else {
		one->now = WIFSTOPPED(wait_status) ? job_phase::stopped : job_phase::ended;
		one->status = wait_status;
	}
	const job_phase is = phase();
	// Started again by someone else, a job is no news: zsh and bash say nothing.
	if (is == job_phase::running)
		changed = false;
	else if (is != was)
		changed = true;
	return true;
}

void job::goes_on() noexcept {
	for (job_process& p : processes)
		if (p.now == job_phase::stopped) {
			p.now = job_phase::running;
			p.status = 0;
		}
}

job& job_table::add(bool lowest) {
	uint32_t number = 1;
	size_t at = 0;
	if (lowest) {
		while (at < _jobs.size() && _jobs[at]->number == number) {
			++at;
			++number;
		}
	} else if (!_jobs.empty()) {
		at = _jobs.size();
		number = _jobs.back()->number + 1;
	}
	_jobs.push_back(tl::make_unique<job>());
	for (size_t i = _jobs.size() - 1; i > at; --i)
		std::swap(_jobs[i], _jobs[i - 1]);
	_jobs[at]->number = number;
	return *_jobs[at];
}

void job_table::erase(const job& one) {
	const uint32_t number = one.number;
	for (size_t i = 0; i < _jobs.size(); ++i)
		if (_jobs[i].get() == &one) {
			_jobs.erase(_jobs.begin() + i);
			break;
		}
	if (_current == number) {
		_current = _previous;
		settle_previous();
	} else if (_previous == number) {
		settle_previous();
	}
}

job* job_table::numbered(uint32_t number) const noexcept {
	if (number != 0)
		for (const tl::unique<job>& one : _jobs)
			if (one->number == number)
				return one.get();
	return nullptr;
}

job* job_table::with_process(pid_t pid) const noexcept {
	for (const tl::unique<job>& one : _jobs)
		if (one->process(pid) != nullptr)
			return one.get();
	return nullptr;
}

// The newest job that has stopped, or the newest there is, not the current one.
void job_table::settle_previous(bool ended_too) noexcept {
	_previous = 0;
	for (const job_phase wanted : {job_phase::stopped, job_phase::running})
		for (size_t i = _jobs.size(); i-- > 0;)
			if (_jobs[i]->number != _current && ((ended_too && wanted == job_phase::running) ||
			                                     _jobs[i]->phase() == wanted)) {
				_previous = _jobs[i]->number;
				return;
			}
}

void job_table::started(const job& one, bool over_ended) noexcept {
	const job* const now = current();
	if (now == nullptr || now->phase() != job_phase::stopped) {
		_current = one.number;
		settle_previous(!over_ended);
	} else if (const job* const before = previous();
	           before == nullptr || before->phase() != job_phase::stopped) {
		_previous = one.number;
	}
}

void job_table::stopped(const job& one) noexcept {
	if (_current == one.number)
		return;
	_previous = _current;
	_current = one.number;
	if (_previous == 0)
		settle_previous();
}

void job_table::resumed(const job& one, bool background) noexcept {
	if (_current == one.number) {
		_current = _previous;
		_previous = background ? 0 : one.number;
	}
	if (_previous == one.number || _previous == 0)
		settle_previous();
	if (_current == 0) {
		_current = _previous;
		settle_previous();
	}
}

job_table::lookup job_table::find(std::string_view spec, job_style style,
                                  job*& out) const noexcept {
	if (spec.starts_with('%'))
		spec.remove_prefix(1);
	if (spec.empty() || spec == "%" || spec == "+") {
		out = current();
		return out != nullptr ? lookup::found : lookup::no_current;
	}
	if (spec == "-") {
		out = previous();
		// bash's `%-` is the current job where there is no other.
		if (out == nullptr && style == job_style::bash)
			out = current();
		return out != nullptr ? lookup::found : lookup::no_previous;
	}
	if (const digit_run run = scan_digits(spec, 10, UINT32_MAX); run.consumed == spec.size()) {
		out = run.overflowed ? nullptr : numbered(static_cast<uint32_t>(run.value));
		return out != nullptr ? lookup::found : lookup::none;
	}
	const bool anywhere = spec.front() == '?';
	if (anywhere)
		spec.remove_prefix(1);
	out = nullptr;
	tl::string text;
	for (size_t i = _jobs.size(); i-- > 0;) {
		text.clear();
		_jobs[i]->append_text(text);
		if (anywhere ? text.view().find(spec) == std::string_view::npos
		             : !text.view().starts_with(spec))
			continue;
		if (out != nullptr)
			return lookup::ambiguous;
		out = _jobs[i].get();
		// zsh takes the newest; bash and dash want one.
		if (style == job_style::zsh)
			break;
	}
	return out != nullptr ? lookup::found : lookup::no_name;
}

void job_table::remember(const job& one) {
	const int status = one.status();
	for (const job_process& p : one.processes)
		remember(p.pid, status);
}

void job_table::remember(pid_t pid, int status) {
	constexpr size_t kKept = 1024;
	for (ended& known : _ended)
		if (known.pid == pid) {
			known.status = status;
			return;
		}
	if (_ended.size() >= kKept)
		_ended.erase(_ended.begin(), _ended.begin() + kKept / 2);
	_ended.push_back({pid, status});
}

bool job_table::recall(pid_t pid, bool keep, int& status) noexcept {
	for (size_t i = 0; i < _ended.size(); ++i)
		if (_ended[i].pid == pid) {
			status = _ended[i].status;
			if (!keep)
				_ended.erase(_ended.begin() + i);
			return true;
		}
	return false;
}

bool job_table::sweep_due() noexcept {
	constexpr size_t kFew = 16;
	if (_jobs.size() >= kFew && _jobs.size() < _sweep_at)
		return false;
	_sweep_at = _jobs.size() * 2;
	return true;
}

// --- words --------------------------------------------------------------------

namespace {

std::string_view zsh_signal_text(int signo) noexcept {
	switch (signo) {
		case SIGHUP: return "hangup";
		case SIGINT: return "interrupt";
		case SIGQUIT: return "quit";
		case SIGILL: return "illegal hardware instruction";
		case SIGTRAP: return "trace trap";
		case SIGABRT: return "abort";
		case SIGFPE: return "floating point exception";
		case SIGKILL: return "killed";
		case SIGBUS: return "bus error";
		case SIGSEGV: return "segmentation fault";
		case SIGSYS: return "invalid system call";
		case SIGPIPE: return "broken pipe";
		case SIGALRM: return "alarm";
		case SIGTERM: return "terminated";
		case SIGURG: return "urgent condition";
		case SIGSTOP: return "suspended (signal)";
		case SIGTSTP: return "suspended";
		case SIGCONT: return "continued";
		case SIGCHLD: return "death of child";
		case SIGTTIN: return "suspended (tty input)";
		case SIGTTOU: return "suspended (tty output)";
		case SIGIO: return "i/o ready";
		case SIGXCPU: return "cpu limit exceeded";
		case SIGXFSZ: return "file size limit exceeded";
		case SIGVTALRM: return "virtual time alarm";
		case SIGPROF: return "profile signal";
		case SIGWINCH: return "window size changed";
		case SIGUSR1: return "user-defined signal 1";
		case SIGUSR2: return "user-defined signal 2";
#if defined(SIGEMT)
		case SIGEMT: return "EMT instruction";
#endif
#if defined(SIGINFO)
		case SIGINFO: return "status request from keyboard";
#endif
		default: return "unknown signal";
	}
}

void pad(tl::string& out, size_t count) {
	for (; count > 0; --count)
		out.push_back(' ');
}

void append_padded(tl::string& out, std::string_view text, size_t width) {
	out.append(text);
	if (text.size() < width)
		pad(out, width - text.size());
}

// Whether two processes of a pipeline share a line of zsh's.
bool same_state(const job_process& a, const job_process& b) noexcept {
	return a.now == b.now && (a.now == job_phase::running || a.status == b.status);
}

void append_zsh_state(tl::string& out, const job_process& p, bool continued) {
	if (p.now == job_phase::running) {
		out.append(continued ? "continued" : "running");
	} else if (WIFSTOPPED(p.status)) {
		out.append(zsh_signal_text(WSTOPSIG(p.status)));
	} else if (WIFSIGNALED(p.status)) {
		out.append(zsh_signal_text(WTERMSIG(p.status)));
		if (WCOREDUMP(p.status))
			out.append(" (core dumped)");
	} else if (const int code = WEXITSTATUS(p.status); code != 0) {
		out.append("exit ");
		append_padded(out, tl::decimal{code}, 4);
	} else {
		out.append("done");
	}
}

// The system's words, which bash and dash print.
void append_signal(tl::string& out, int signo) {
	const char* const text = ::strsignal(signo);
	out.append(text != nullptr ? text : "Unknown signal");
}

} // namespace

void append_directory(tl::string& out, std::string_view path, std::string_view home) {
	if (under_directory(path, home)) {
		out.push_back('~');
		path.remove_prefix(home.size());
	}
	out.append(path);
}

void append_state(tl::string& out, const job_process& p) {
	append_zsh_state(out, p, false);
	while (out.back() == ' ')
		out.pop_back();  // `exit 3   `
}

void job_table::show(tl::string& out, const job& one, const job_line& how) const {
	switch (how.style) {
		case job_style::zsh: return show_zsh(out, one, how);
		case job_style::bash: return show_bash(out, one, how);
		case job_style::dash: return show_dash(out, one, how);
	}
}

// zsh's printjob: processes with one state share a line while the terminal has
// room, and the texts of a job's lines start in one column.
void job_table::show_zsh(tl::string& out, const job& one, const job_line& how) const {
	const auto shown = [&one](const job_process& p) {
		return !p.within && (p.pid != one.rest || one.go < 0);
	};
	const bool by_name = one.named_whole && one.go >= 0;
	size_t width = 9;
	tl::string state;
	for (const job_process& p : one.processes) {
		if (!shown(p) || p.now == job_phase::running)
			continue;
		state.clear();
		append_zsh_state(state, p, false);
		width = std::max(width, state.size());
	}
	width += 2;
	const size_t margin = one.number > 9 ? 8 : 7;
	size_t leader_room = 0;
	bool first = true;
	for (size_t i = 0; i < one.processes.size();) {
		const job_process& p = one.processes[i];
		if (!shown(p)) {
			++i;
			continue;
		}
		size_t end = i + 1;
		if (how.listing == job_listing::plain) {
			if (by_name)
				end = one.processes.size();
			size_t taken = p.text.size() + width + (how.foreground ? how.shell.size() + 2 : margin);
			while (end < one.processes.size() && shown(one.processes[end]) &&
			       same_state(p, one.processes[end]) &&
			       (taken += one.processes[end].text.size() + 3) <= how.columns)
				++end;
		}
		if (how.foreground) {
			out.append(how.shell);
			out.append(": ");
		} else if (first) {
			out.push_back('[');
			out.append(tl::decimal{one.number});
			out.append("]  ");
			out.push_back(one.number == _current ? '+' : one.number == _previous ? '-' : ' ');
			out.push_back(' ');
		} else {
			pad(out, margin);
		}
		if (how.listing == job_listing::pids) {
			out.append(tl::decimal{p.pid});
			out.push_back(' ');
		} else if (how.listing == job_listing::leader && first) {
			const tl::decimal leader{one.group != 0 ? one.group : p.pid};
			out.append(leader);
			out.push_back(' ');
			leader_room = std::string_view{leader}.size() + 1;
		} else {
			pad(out, leader_room);
		}
		first = false;
		state.clear();
		append_zsh_state(state, p, how.continued);
		append_padded(out, state.view(), width);
		if (by_name)
			out.append(one.whole.view());
		for (; i < end; ++i) {
			if (by_name)
				continue;
			out.append(one.processes[i].text.view());
			if (i + 1 < one.processes.size() && shown(one.processes[i + 1]))
				out.append(" | ");
		}
		out.push_back('\n');
	}
	if (how.directory) {
		out.append("(pwd : ");
		append_directory(out, one.directory, how.home);
		out.append(")\n");
	}
}

void job_table::show_bash(tl::string& out, const job& one, const job_line& how) const {
	constexpr size_t kField = 27;
	const auto state_of = [](tl::string& into, job_phase phase, int status, bool as_signal) {
		if (phase == job_phase::running) {
			into.append("Running");
		} else if (phase == job_phase::stopped) {
			if (as_signal)
				append_signal(into, WSTOPSIG(status));
			else
				into.append("Stopped");
		} else if (WIFSIGNALED(status)) {
			append_signal(into, WTERMSIG(status));
			if (WCOREDUMP(status))
				into.append(" (core dumped)");
		} else if (const int code = WEXITSTATUS(status); code != 0) {
			into.append("Exit ");
			into.append(tl::decimal{code});
		} else {
			into.append("Done");
		}
	};
	tl::string state;
	if (!how.foreground) {
		out.push_back('[');
		out.append(tl::decimal{one.number});
		out.push_back(']');
		out.push_back(one.number == _current ? '+' : one.number == _previous ? '-' : ' ');
		out.push_back(' ');
	}
	if (how.listing == job_listing::pids) {
		bool first = true;
		for (const job_process& p : one.processes) {
			if (!first)
				out.append("\n     ");
			out.append(tl::decimal{p.pid});
			out.push_back(' ');
			state.clear();
			if (first || !same_state(p, one.processes[0]))
				state_of(state, p.now, p.status, true);
			append_padded(out, state.view(), kField);
			if (!first)
				out.append("| ");
			out.append(p.text.view());
			first = false;
		}
	} else {
		if (!how.foreground)
			out.push_back(' ');
		state_of(state, one.phase(), one.wait_status(), false);
		append_padded(out, state.view(), kField);
		one.append_text(out);
	}
	if (one.phase() == job_phase::running)
		out.append(" &");
	if (one.directory.view() != how.here && !how.here.empty()) {
		out.append(how.listing == job_listing::pids || !how.foreground ? "  (wd: " : "  (wd now: ");
		append_directory(out, how.foreground ? how.here : one.directory.view(), how.home);
		out.push_back(')');
	}
	out.push_back('\n');
}

void job_table::show_dash(tl::string& out, const job& one, const job_line& how) const {
	constexpr size_t kColumn = 33;
	const size_t start = out.size();
	tl::string state;
	const int status = one.wait_status();
	switch (one.phase()) {
		case job_phase::running: state.append("Running"); break;
		case job_phase::stopped: append_signal(state, WSTOPSIG(status)); break;
		case job_phase::ended:
			if (WIFSIGNALED(status)) {
				append_signal(state, WTERMSIG(status));
				if (WCOREDUMP(status))
					state.append(" (core dumped)");
			} else if (const int code = WEXITSTATUS(status); code != 0) {
				state.append("Done(");
				state.append(tl::decimal{code});
				state.push_back(')');
			} else {
				state.append("Done");
			}
			break;
	}
	out.push_back('[');
	out.append(tl::decimal{one.number});
	out.append(one.number == _current ? "] + " : one.number == _previous ? "] - " : "]   ");
	const size_t indent = out.size() - start;
	const bool pids = how.listing == job_listing::pids;
	if (pids) {
		out.append(tl::decimal{one.processes[0].pid});
		out.push_back(' ');
	}
	append_padded(out, state.view(), 0);
	size_t column = out.size() - start;
	pad(out, column < kColumn ? kColumn - column : 1);
	if (!pids) {
		one.append_text(out);
		out.push_back('\n');
		return;
	}
	for (size_t i = 0; i < one.processes.size(); ++i) {
		if (i != 0) {
			out.append(" |\n");
			const size_t line = out.size();
			pad(out, indent);
			out.append(tl::decimal{one.processes[i].pid});
			out.push_back(' ');
			column = out.size() - line;
			pad(out, column < kColumn ? kColumn - column : 1);
		}
		out.append(one.processes[i].text.view());
	}
	out.push_back('\n');
}

} // namespace lesh::runtime
