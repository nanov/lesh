#pragma once

// THE JOB TABLE (#275): what runs in the background or has stopped, the
// numbers `%n` names it by, and the words each shell reports it in.
//
// BEHIND ONE POINTER of the executor's that stays null until the first `&` or
// the first stop, so a shell without a job allocates nothing and asks the
// kernel nothing. The table holds facts; who waits, signals and hands over the
// terminal is the executor (job_builtins.cpp).

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <termios.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <sys/types.h>

namespace lesh::runtime {

enum class job_phase : uint8_t { running, stopped, ended };

struct job_process {
	pid_t pid = 0;
	job_phase now = job_phase::running;
	int status = 0;  // the wait status, of a stop or of the end
	// A producer of the pipeline whose last stage the job's rest is: that does
	// not wait for it (#523).
	bool beside = false;
	bool within = false;  // of a command inside that stage, and not shown
	tl::string text;
};

struct job {
	LESH_TL_CLASS_HEAP
	uint32_t number = 0;
	pid_t group = 0;  // 0: in the shell's own, without job control
	tl::vector<job_process> processes;
	tl::small_string directory;  // where it was started
	// The terminal as the job left it when it stopped, which `fg` puts back.
	tl::unique<termios> modes;
	// A command that stopped inside a function, a loop or a group: the child
	// that holds the rest of the construct, the pipe it waits on, and the
	// construct's text, which names the job once the command has ended.
	pid_t rest = 0;
	int go = -1;
	int go_reader = -1;  // so that a child killed meanwhile is no SIGPIPE
	tl::string whole;
	bool named_whole = false;  // by it from the start: a function's
	bool pipefail = false;
	bool changed = false;  // since it was last shown
	bool no_hangup = false;  // bash's `disown -h`

	job() = default;
	job(const job&) = delete;
	job& operator=(const job&) = delete;
	~job();

	// Running while one process runs, ended when all have.
	[[nodiscard]] job_phase phase() const noexcept;
	// The wait status that names the job: the stop's, or the pipeline's end.
	[[nodiscard]] int wait_status() const noexcept;
	// `$?` for it: 128 and the signal, or the exit status.
	[[nodiscard]] int status() const noexcept;
	[[nodiscard]] job_process* process(pid_t pid) noexcept;
	void append_text(tl::string& out) const;
	// What waitpid said of one of its processes. True when it was one.
	bool note(pid_t pid, int wait_status) noexcept;
	// A SIGCONT was sent: what of it was stopped is running.
	void goes_on() noexcept;
};

// Which shell's formats and messages.
enum class job_style : uint8_t { zsh, bash, dash };

enum class job_listing : uint8_t {
	plain,
	pids,    // `jobs -l`, zsh's longlistjobs
	leader,  // zsh's `jobs -p`
};

struct job_line {
	job_style style = job_style::zsh;
	job_listing listing = job_listing::plain;
	bool foreground = false;  // the job the shell waited for: `zsh: suspended  x`
	bool continued = false;   // just started again by `fg` or `bg`
	bool directory = false;   // zsh's `jobs -d`
	size_t columns = 0;       // zsh breaks a pipeline's line there: 0 without a terminal
	std::string_view shell = "lesh";
	std::string_view here;  // the shell's directory, for bash's `(wd: d)`
	std::string_view home;
};

class job_table {
public:
	LESH_TL_CLASS_HEAP
	explicit job_table(pid_t owner) noexcept : _owner(owner) {}

	// The shell the jobs are children of: a forked subshell only reads them.
	[[nodiscard]] pid_t owner() const noexcept { return _owner; }
	[[nodiscard]] bool empty() const noexcept { return _jobs.empty(); }
	[[nodiscard]] size_t size() const noexcept { return _jobs.size(); }
	// By number.
	[[nodiscard]] tl::vector<tl::unique<job>>& all() noexcept { return _jobs; }
	[[nodiscard]] const tl::vector<tl::unique<job>>& all() const noexcept { return _jobs; }

	// A new job. zsh and dash give it the lowest free number, bash the one
	// after the highest.
	job& add(bool lowest);
	void erase(const job& one);
	[[nodiscard]] job* numbered(uint32_t number) const noexcept;
	[[nodiscard]] job* with_process(pid_t pid) const noexcept;
	[[nodiscard]] job* current() const noexcept { return numbered(_current); }
	[[nodiscard]] job* previous() const noexcept { return numbered(_previous); }

	// `%+` and `%-` as the shells keep them: a job that stops is the current
	// one, and one that starts only where the current one has not stopped.
	void started(const job& one, bool over_ended) noexcept;
	void stopped(const job& one) noexcept;
	// `fg` and `bg`: the job is no longer the one to go on with.
	void resumed(const job& one, bool background) noexcept;

	enum class lookup : uint8_t { found, no_current, no_previous, none, no_name, ambiguous };
	// `%n`, `%%`, `%+`, `%`, `%-`, `%text` and `%?text`; the `%` may be missing.
	[[nodiscard]] lookup find(std::string_view spec, job_style style, job*& out) const noexcept;

	// The status of a process that ended before anyone waited for it, kept for
	// the `wait` that asks. bash answers a second one too.
	void remember(const job& one);
	void remember(pid_t pid, int status);
	void forget_ended() noexcept { _ended.clear(); }
	[[nodiscard]] bool recall(pid_t pid, bool keep, int& status) noexcept;

	// Whether a new job should look for ended ones first: often while there
	// are few, and at each doubling after that.
	[[nodiscard]] bool sweep_due() noexcept;

	// One job as `jobs`, a notice or `fg` shows it, with its newline.
	void show(tl::string& out, const job& one, const job_line& how) const;

private:
	void settle_previous(bool ended_too = true) noexcept;
	void show_zsh(tl::string& out, const job& one, const job_line& how) const;
	void show_bash(tl::string& out, const job& one, const job_line& how) const;
	void show_dash(tl::string& out, const job& one, const job_line& how) const;

	struct ended {
		pid_t pid;
		int status;
	};
	tl::vector<tl::unique<job>> _jobs;
	tl::vector<ended> _ended;
	uint32_t _current = 0;
	uint32_t _previous = 0;
	pid_t _owner;
	size_t _sweep_at = 0;
};

// zsh's words for a process: `running`, `exit 3`, `suspended`, `terminated`.
void append_state(tl::string& out, const job_process& p);
// `~/src` for a path below `home`.
void append_directory(tl::string& out, std::string_view path, std::string_view home);

} // namespace lesh::runtime
