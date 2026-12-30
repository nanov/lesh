#pragma once

#include "runtime/builtins.h"
#include "substrate/process_room.h"
#include "substrate/stack_room.h"
#include "substrate/unwind_canary.h"
#include "leshtl/clock.h"
#include "leshtl/heap.h"
#include "runtime/expander.h"
#include "runtime/history_expand.h"
#include "runtime/jobs.h"
#include "runtime/regex_cache.h"
#include "runtime/shell_state.h"
#include "syntax/ast.h"
#include "syntax/parser.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <bitset>
#include <csignal>
#include <optional>



#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace lesh {
struct completion_question;
struct completion_reply;
}

namespace lesh::runtime {

// How much of its own input the shell is allowed to keep. See issue #67.
//
// POSIX 1.4, "Input Files": when a shell's input is a SEEKABLE file, the shell
// shall not consume more of it than the command it is about to run needs. That
// is not a quality-of-implementation note - four assertions turn on it. A
// command reading fd 0 must get the bytes that FOLLOW it, so `read a` takes the
// next line and `cat | tail -n 1` is fed the lines under it rather than watching
// the shell swallow them and then try to EXECUTE them.
//
// THE SHELL STILL BUFFERS THE WHOLE FILE, and that is deliberate. Spans are
// offsets into one contiguous source, and #21 has the parser collect a
// here-document body as a RANGE of that source precisely so the lexer never
// reads and never seeks; handing the parser a line at a time would break both.
// What is restored instead is the only thing any other reader of the descriptor
// can observe - the FILE OFFSET, put back to the end of the command about to run
// and picked up again afterwards, because the command may have read some itself.
// Granularity of CONSUMPTION therefore lives in the read loop, and the front end
// is untouched.
//
// A NON-SEEKABLE input - a pipe, a terminal, a socket - leaves this inert, and
// the shell reads ahead exactly as it did before. That is not a gap: POSIX
// permits it, for the reason that a pipe cannot be un-read. The path is explicit
// rather than accidental, so `printf 'read x\ndata\n' | lesh` and
// `lesh < script` are two documented behaviours rather than one that happens to
// depend on what fstat said.
//
// In bash and zsh a script on a pipe is read a line at a time instead: script_feed.
// dash reads ahead there, and so does the sh preset.
//
// dash and zsh do not implement any of this; bash and yash do. ADR-0001 makes
// dash authoritative for the POSIX floor and this is the case it cannot settle,
// so the argument is POSIX plus the two shells that follow it.
class script_input {
public:
	// Binds to `fd` if the shell may hand input back on it. Must be constructed
	// BEFORE a byte is read, because the offset it records is where the script
	// begins - the shell reads to EOF immediately afterwards.
	explicit script_input(int fd) noexcept;

	// Puts back everything from `consumed` on, so the command about to run reads
	// the bytes after itself. Nothing is written and nothing is re-read: the
	// bytes are already in memory and only the offset moves.
	void hand_back(size_t consumed) noexcept;

	// Where the command that just ran left the descriptor, as an offset into the
	// source. `fallback` - the position the shell parsed up to - is returned
	// whenever the descriptor cannot answer, which is what keeps a non-seekable
	// input on the old path.
	[[nodiscard]] size_t resume_at(size_t fallback, size_t limit) noexcept;

	// bash and dash step over a NUL as they read. Dropped here, the offsets above
	// have to count it still.
	void drop_nul_bytes(tl::string& script);

	// `exec <other` took the descriptor away (#530): the commands are read from
	// there now. As of the last resume_at, so an input that stays asks nothing.
	[[nodiscard]] bool elsewhere() const noexcept;
	bool too_large = false;  // what was read from there; see script_feed

private:
	int _from;  // as it was given; `_fd` is the one that is tracked
	// -1 once the input is known not to be seekable, or once it has stopped being
	// the file the script came from. One field for both, because the shell's
	// answer to either is the same: stop tracking and read on from memory.
	int _fd = -1;
	tl::vector<size_t> _dropped;  // where each stood, in the text without them
	off_t _origin = 0;
	// Which file the script arrived on. A script may run `exec < other`, and an
	// offset read back from THAT file measured against this origin would send the
	// shell to an arbitrary point in its own source. Checked rather than assumed:
	// the failure would be silent and would look like a parser bug.
	dev_t _device = 0;
	ino_t _inode = 0;

	// True while fd still refers to the file the script was read from. Latches
	// the descriptor closed when it does not, so the question is asked once.
	[[nodiscard]] bool still_the_script() noexcept;
};

// Whether the last byte is a `\\` that no other escapes.
[[nodiscard]] inline bool ends_escaped(std::string_view text) noexcept {
	size_t slashes = 0;
	while (slashes < text.size() && text[text.size() - 1 - slashes] == '\\')
		++slashes;
	return slashes % 2 != 0;
}

// A script on a pipe, read a line at a time and a byte at a read, as bash and zsh
// read one: what follows the command being read is still in the pipe for that
// command - `ssh host lesh <<X` with a `read` or another shell in it. The text
// stays where it is as it grows, in room that is reserved and not yet taken.
class script_feed final : public syntax::source_feed {
public:
	// Bound to `fd` when that is a pipe, a socket or a terminal; see usable.
	// `zsh` keeps a NUL and joins a last line ending in `\\` with nothing; bash
	// drops the one and prints the other.
	script_feed(int fd, bool zsh) noexcept;
	// Bound to whatever `fd` is, behind the text that was `read` before (#530).
	script_feed(int fd, bool zsh, std::string_view read) noexcept;
	~script_feed();
	script_feed(const script_feed&) = delete;
	script_feed& operator=(const script_feed&) = delete;

	[[nodiscard]] bool usable() const noexcept { return _text != nullptr; }
	[[nodiscard]] std::string_view text() const noexcept { return {_text, _size}; }
	[[nodiscard]] bool ended() const noexcept { return _ended; }
	// It ended because the shell may hold no more (#493).
	[[nodiscard]] bool too_large() const noexcept { return _too_large; }
	[[nodiscard]] bool more(std::string_view& source) noexcept override;

private:
	void reserve() noexcept;

	static constexpr size_t kStep = size_t{1} << 20;
	int _fd;
	char* _text = nullptr;
	size_t _size = 0;
	size_t _counted = 0;  // what of the room the memory limit knows about
	bool _ended = false;
	bool _too_large = false;
	bool _zsh;
};

// Runs a parse tree. See issues #12 and #18.
//
// AN INTERFACE, so the back end stays a genuine choice. A tree-walking
// implementation ships first; an own bytecode VM or lowering to the extension
// runtime remain open, and nothing above this depends on which is behind it.
class executor {
public:
	virtual ~executor() = default;
	LESH_TL_CLASS_HEAP

	// Returns the exit status of the last command, which is what `$?` and a
	// non-interactive shell's own exit status are defined to be.
	[[nodiscard]] virtual int run(const syntax::tree& t) = 0;
};

// Records when the shell began, for zsh's bare `time` (job_keywords.cpp).
void note_shell_started() noexcept;

// One word of a `set -x` line, quoted as zsh's and bash's xtrace quote it.
void put_trace_word(tl::string& out, std::string_view word, emulation shell);
void append_traced_pattern(tl::string& to, std::string_view pattern, bool zsh);

// Whether this child has not ended. Reaps nothing.
[[nodiscard]] bool still_running(pid_t pid, int until = WEXITED) noexcept;
// A descriptor that poll finds readable once one of `pids` has exited, or -1.
[[nodiscard]] int exit_descriptor(std::span<const pid_t> pids) noexcept;

// How many jobs run and how many have stopped.
struct job_count {
	std::size_t running = 0;
	std::size_t stopped = 0;
};

// How reading a spawned command's capture ended: at the pipe's end (`eof`),
// or at the command's exit with the pipe ended too (`exited`) or still held
// open by something it left running (`held`). The command is never reaped
// here: in every case it is the caller's to reap, and after an exit the
// reap does not block.
enum class drain_end : uint8_t { eof, exited, held };

class tree_walking_executor final : public executor, private shell_state::hook_runner {
public:
	// THE WAY OUT OF A SESSION WITH JOBS (#460), for the session to decide on.
	[[nodiscard]] bool has_jobs() const noexcept { return _jobs != nullptr && !_jobs->empty(); }
	// Moves with every child waited for: whether a widget ran a program (#515).
	[[nodiscard]] std::uint32_t children_seen() const noexcept { return _children_seen; }
	// Whether it was the `exit` builtin that asked, rather than errexit.
	[[nodiscard]] bool exit_called() const noexcept { return _exit_called; }
	// Whether a command ran since begin_line: an empty line and a line with a
	// syntax error leave the warning standing.
	void begin_line() noexcept {
		_ran_command = _exit_called = _listed_jobs = false;
		// What a Ctrl-C ended in `precmd` or another hook is behind the shell.
		if (_flow == control_flow::interrupted) [[unlikely]]
			_flow = control_flow::normal;
		_abandoned_with.reset();
		_interrupter = 0;
	}
	// The signal that ended the line since begin_line: SIGINT without a trap, or
	// minus the signal whose TRAPxxx said so. 0 for none.
	[[nodiscard]] int interrupter() const noexcept { return _interrupter; }
	// Whether it is still ending the line: what runs commands of its own - Lua's
	// `lesh.cmd` - is to end as well.
	[[nodiscard]] bool line_given_up() const noexcept { return _flow == control_flow::interrupted; }
	[[nodiscard]] bool ran_command() const noexcept { return _ran_command; }
	// `jobs` told of them, so the next `exit` need not: zsh's and bash's rule.
	[[nodiscard]] bool listed_jobs() const noexcept { return _listed_jobs; }
	// The shell warned instead of leaving.
	void take_back_exit() noexcept {
		_exit_requested = _exit_called = false;
		_state.set_last_status(0);
	}
	// SIGHUP to every job that still runs; how many got it.
	std::size_t hang_up_jobs() noexcept;
	[[nodiscard]] std::size_t live_jobs() const override {
		const job_count count = count_jobs();
		return count.running + count.stopped;
	}
	[[nodiscard]] job_count count_jobs() const;
	// What the jobs did since it was last asked, in the preset's words (#275):
	// a job that ended leaves the table. False, and nothing asked, without jobs.
	bool job_news(tl::string& out);
	// Whether a job did something `job_news` has not told of, or the CHLD trap not heard.
	[[nodiscard]] bool has_job_news();
	void tell_of_job(std::string_view said) const;
	[[nodiscard]] bool tells_of_start() const noexcept;
	[[nodiscard]] bool tells_of_end() const noexcept;
	// Whether running or stopped jobs keep the first `exit` from leaving, which
	// is said in the preset's words.
	bool jobs_object();

	// Installs itself as the state's hook runner (#368) for as long as it
	// lives, and puts back the one it displaced.
	tree_walking_executor(tl::buffer_pool& pool, shell_state& state) noexcept
		: _pool(pool), _state(state), _runner(*this),
		  _displaced_hook_runner(state.exchange_hook_runner(this)) {
		note_shell_started();
	}
	~tree_walking_executor() override { (void)_state.exchange_hook_runner(_displaced_hook_runner); }
	tree_walking_executor(const tree_walking_executor&) = delete;
	tree_walking_executor& operator=(const tree_walking_executor&) = delete;

	[[nodiscard]] int run(const syntax::tree& t) override;

	// Reads and runs a whole input the way POSIX says a shell reads one: ONE
	// COMPLETE COMMAND at a time, each executed before the next is read.
	//
	// That timing is observable, and not only by aliases: `alias e=echo` takes
	// effect for the line after it and not for the rest of its own line, `set -v`
	// echoes each command as it is read, and a syntax error halfway down a script
	// runs everything above it. Parsing the whole input first got all three wrong -
	// alias-p.tst scored 13/67 for that one reason, with a working substitution
	// mechanism behind it (#40).
	//
	// Takes the source rather than a tree, because it does the parsing itself: it
	// is the read loop, and the trees it produces have to outlive it.
	//
	// `input`, when given, is the descriptor the source was read from, and this
	// loop is where the shell hands back what it has not run (#67). Null for
	// `-c`, which has no input file, and for a script named as an operand, whose
	// descriptor nothing else shares.
	[[nodiscard]] int run_input(std::string_view source, bool echo_when_verbose = true,
	                            script_input* input = nullptr, script_feed* feed = nullptr);

	// THE INPUT IS ALL THE SHELL WILL RUN (#420): `lesh -c`, whose process ends
	// with it. Its last command may then replace the shell instead of being
	// spawned and waited for, as dash, bash and zsh do - under #306's rules
	// plus the shell's own (see may_replace_child). Main's to set, never a unit
	// test's: a test's executor runs in the test process.
	void set_last_in_place(bool on) noexcept { _input_is_the_shell = on; }

	// A STARTUP FILE (#469): `.` on `path`, saying nothing when it is not
	// there. The caller asks exit_requested() before it goes on.
	void run_startup_file(std::string_view path);
	// THE ENV FILE (#355), open at `fd`, which this closes; `path` is its name in
	// messages. Read as zsh reads .zshenv: an error ends the file and not the
	// shell, and `set -e` ends nothing. What runs next finds `$?`, `$_`, `$0`, the
	// positional parameters, errexit and noexec as if there were no file, and a
	// $PATH without repeats. The shell's status when the file called `exit`.
	[[nodiscard]] std::optional<int> run_env_file(int fd, const char* path);
	// Lua's `lesh.source` (#486): `.` on exactly the file `path` names, which the
	// caller found readable, with no search of $PATH. False when an error ended
	// it early, which was reported.
	[[nodiscard]] bool run_named_file(std::string_view path, int& status);
	// bash's interactive shell on input that is not a terminal: before each
	// command `run_input` reads, $PROMPT_COMMAND runs and $PS1 goes to stderr.
	void set_prompts_on_pipe(bool on) noexcept { _prompts_on_pipe = on; }
	// zsh's interactive shell on such input (#347): each line `run_input` reads
	// goes into the history, its `!` expanded first.
	void set_typed_on_pipe(bool on) noexcept { _typed_on_pipe = on; }
	// What a line typed at the terminal is with its `!` expanded, when
	// `editor_expands_history` says it may hold one.
	[[nodiscard]] history_answer expand_typed(std::string_view line, tl::string& run,
	                                          tl::string& shown, bool trial = false) {
		return expand_history(_state, _runner, _pool, line, run, shown, trial);
	}
	// $PROMPT_COMMAND on its own: the terminal session's, before each prompt.
	void run_prompt_command();

	// `eval SOURCE` without the word: in this environment, one command at a
	// time, under the same 500-deep bound as `eval` and `.`. Lua's `lesh.cmd`
	// (#258) is the caller - a foreign entry that re-enters the shell is a
	// nesting like any other, and counts against the same limit.
	[[nodiscard]] int run_eval(std::string_view source) {
		const callback_scope callback{*this};
		const int status = run_source(source);
		// An error's abort ends the text, as it ends an `eval`, and not the shell.
		return contain_abort() ? _state.last_status() : status;
	}

	// --- The interactive caller (#134) ---------------------------------------
	//
	// An INTERACTIVE shell reads many inputs through ONE executor - one per line
	// the user accepts - where `-c` and a script read exactly one. The three
	// members below are the whole of what that difference costs; everything else
	// about running a command is identical, which is the point.

	// Whether `exit` has been asked for. The interactive session ends when it
	// answers true; a script's `run_input` has already stopped by then.
	[[nodiscard]] bool exit_requested() const noexcept { return _exit_requested; }

	// zsh's error abort - a refused write, a bad expansion - ends what was
	// running and never an interactive shell (#486). A line contains its own; the
	// session calls this after what it runs between two lines: a hook.
	void end_abort() noexcept { (void)contain_abort(); }

	// The EXIT trap belongs to the SESSION, not to any one line.
	//
	// `run_input` and `run` both run it on the way out of the input they were
	// given, which is right for a script and wrong for a prompt: it would fire
	// after the first line and, being once-only, never again. The interactive
	// caller defers it and runs it itself when the session ends. Off by default,
	// so nothing about `-c` or a script changes.
	void defer_exit_trap(bool v) noexcept { _defer_exit_trap = v; }

	// Runs the deferred EXIT trap, once. Answers the status the shell should
	// leave with when the trap BODY exited, and `status` unchanged otherwise.
	[[nodiscard]] int finish(int status);

	// Ctrl-C at the prompt (#98 decisions 2 and 3, the zsh way).
	//
	// `$?` becomes 130 and any INT trap fires - at a command boundary, which is
	// where a trap body belongs (#33) and is exactly what the prompt is. The
	// unwind an UNCAUGHT interrupt raises is consumed here rather than left
	// standing: `run_input`'s loop normally consumes it after the command it
	// abandoned, and there is no command here to abandon, only a prompt to
	// return to.
	void interrupt_at_prompt();
	// The traps of the signals that came while a line is edited, `$?` left alone.
	// Not 0 when one of them gave the line up: the N of its `return N`. A trap
	// that is no function gives it up with `return 0` too, and that says 1.
	[[nodiscard]] int traps_at_prompt();
	// Tab's question to a completion function (#487), between two commands.
	void complete_at_prompt(const completion_question& asked, completion_reply& into);

	// How many commands started with `posix_spawn` rather than a fork (#290).
	[[nodiscard]] uint64_t spawned_without_fork() const noexcept { return _spawned_without_fork; }
	// How many `$( )` bodies ran in this process: a builtin (#291), or the read
	// of `$(<file)` (#296).
	[[nodiscard]] uint64_t captured_in_process() const noexcept { return _captured_in_process; }
	// How many pipelines ran on the pipeline lane, with no fork (never-fork phase 1).
	[[nodiscard]] uint64_t pipelines_without_fork() const noexcept { return _pipelines_without_fork; }
	// How many `$( )` bodies ran in a layer of this process (#331 phase 3).
	[[nodiscard]] uint64_t captured_in_layer() const noexcept { return _captured_in_layer; }
	// How many of those forked partway, out of their layer (#331 phase 4).
	[[nodiscard]] uint64_t forked_out_of_layer() const noexcept { return _forked_out_of_layer; }
	// How many external commands and pipelines a layered body spawned instead
	// of forking out (#331 phase 5).
	[[nodiscard]] uint64_t spawned_in_layer() const noexcept { return _spawned_in_layer; }
	// How many `( )` ran in a layer of their own rather than a fork (#331
	// phase 6); one inside a layered `$( )` or `( )` counts nowhere.
	[[nodiscard]] uint64_t subshells_layered() const noexcept { return _subshells_layered; }
	// How many last stages of a pipeline ran in a layer (#347).
	[[nodiscard]] uint64_t stages_layered() const noexcept { return _stages_layered; }

	// --- the layer's executor half (#331 phase 2) -----------------------------
	//
	// `source` run as a subshell runs it, IN THIS PROCESS: inside a layer of
	// the state (shell_state::enter_layer), with the boundary a forked child's
	// `_exit` would be. Whatever unwind reaches it stops there - `exit`, errexit,
	// `${x?}`, zsh's error abort, a `break`, `continue` or `return` with nothing
	// inside to take it - and the status is the body's, as `( )` reports it. An
	// EXIT trap the body set runs at the boundary. `exec`'s redirections last
	// until the boundary, not for the life of the shell, and a job started
	// inside is no longer the parent's to `wait` for.
	//
	// The unit tests' entry; `$( )` takes the same two halves, enter_layer and
	// leave_layer, in capture_in_layer (#331 phase 3). kLayerRefused, having
	// run nothing, at the layer depth cap - where a caller forks instead.
	static constexpr int kLayerRefused = -1;
	[[nodiscard]] int run_in_layer(std::string_view source);

private:
	// Where a spawned process sends its output and takes its input, and which
	// process group it joins.
	//
	// PROCESS GROUPS. Every child goes in a group, and every member of a PIPELINE
	// goes in the SAME group - that is what makes Ctrl-C kill a whole pipeline
	// rather than one stage, and it is most of the machinery job control would
	// need. Job control is out of scope, but reaping is not: #4 established that
	// lesh must supply its own, whatever conformance corpus it runs.
	// An fd displaced by a redirection, so a builtin's redirections can be undone.
	//
	// `saved` holds `closed` when the displaced fd was NOT OPEN. Recording that
	// is the whole point of the field being a sentinel rather than just a copy:
	// with `{original, saved}` alone, a dup that failed because there was nothing
	// to dup was indistinguishable from "nothing needed saving", so nothing was
	// pushed and restore_fds never closed the fd the redirection had just opened.
	// That is issue #34 - `{ :; } 3>&2; echo foo >&3` printed foo instead of
	// failing, because fd 3 outlived the brace group that opened it.
	//
	// `original` holds `writer` for an entry that is not an fd at all: `saved`
	// is then the pid of a multio's writer, which restore_fds reaps after every
	// fd is back (#353).
	struct saved_fd {
		static constexpr int closed = -1;
		static constexpr int writer = -2;
		// fd 1 redirected inside a layered `$( )` (#331 phase 3): the capture's
		// sink stood aside for the redirection, and comes back with the restore.
		static constexpr int sink = -3;
		// As `writer`, for the process that feeds a multio's inputs, which is
		// told that the command is over instead of waited for to its end (#524).
		static constexpr int feeder = -4;
		int original;
		int saved;
		// The original held FD_CLOEXEC. dup2 clears the flag on the fd it
		// writes, so restore_fds sets it again: without that, a redirection
		// over a descriptor the shell keeps for itself handed it to every
		// command run after the construct.
		bool cloexec = false;
		// A command's save made inside a layer: _layer_fds's size then, so the
		// command's restore can drop what an `exec` inside it recorded for the
		// same fd since (restore_fds). kNoLayer otherwise.
		// A writer's entry keeps the size _process_subs had before the command's
		// redirections instead (#466).
		static constexpr uint32_t kNoLayer = UINT32_MAX;
		uint32_t layer_mark = kNoLayer;
	};

	// MULTIOS (#353): one command's redirections as apply_redirections walks
	// them. See the definition there.
	enum class target_kind : uint8_t { output, input, other };
	// An fd with more than one target in one direction: the command sees a
	// pipe on `fd`, and a writer copies between the pipe's other end and the
	// members. Both ends are kept as spare copies until the writer is forked.
	struct multio {
		int fd;  // -1 once dropped
		bool input;
		int command_end;
		int writer_end;
	};
	// One target (or source) of the multio on `fd`, as a spare copy, in order.
	struct multio_member {
		int fd;
		int copy;  // -1 once closed
	};
	struct redirect_walk {
		redirect_walk(tl::buffer_pool& pool, bool on) noexcept
			: multios(on), list(pool, 0), members(pool, 0), _high(pool, 0) {}
		// What this command has done to an fd: saved it, and given it a target
		// in either direction.
		static constexpr uint8_t saved = 1, output = 2, input = 4;
		[[nodiscard]] static constexpr uint8_t flag_for(target_kind kind) noexcept {
			return kind == target_kind::output ? output
			       : kind == target_kind::input ? input : 0;
		}
		[[nodiscard]] uint8_t flags(int fd) const noexcept;
		void set(int fd, uint8_t flags) noexcept;

		bool multios;
		// The highest fd a redirection here named: every holder of this command's
		// pipes is at or below it.
		int highest = 2;
		// _process_subs' size before the first redirection.
		uint32_t process_subs = 0;
		tl::arena_array<multio> list;
		tl::arena_array<multio_member> members;

	private:
		// Bits for the fds below 64, which is every fd a script names in practice,
		// and a list for the rest.
		struct high_fd {
			int fd;
			uint8_t flags;
		};
		uint64_t _saved = 0;
		uint64_t _outputs = 0;
		uint64_t _inputs = 0;
		tl::arena_array<high_fd> _high;
	};

	struct spawn_context {
		int input_fd = 0;
		int output_fd = 1;
		pid_t group = 0;  // 0 means "this child becomes the group leader"
		// Whether this child is the FOREGROUND job, and so takes the terminal on
		// its way to exec (#158 decision 1). Default false, because the default
		// must be the one that cannot steal the tty from the editor: a background
		// job, a command substitution and a helper child all leave it alone.
		bool foreground = false;
		// Whether the child stays in the SHELL's process group rather than
		// joining `group`: a `$( )`'s command spawned by the shell itself (#291),
		// which the forked substitution kept in the group it inherited (#237).
		bool in_shells_group = false;
	};

	// A variable's value before an assignment prefix overwrote it, so the command
	// it preceded can put it back. Owns its strings: the state's own storage is
	// what is being overwritten, so a view into it would dangle. An Array is put
	// aside whole (#283): `f=x cmd` must not destroy one.
	using saved_variable = shell_state::saved_value;

	// What a `command` prefix asked for, POSIX XCU `command`:
	// `command [-p] name [argument...]` runs a command with function lookup
	// bypassed, and `command [-p] -v|-V name` describes one instead of running it.
	struct command_prefix {
		bool present = false;        // a prefix was stripped: bypass functions, demote
		bool standard_path = false;  // -p: search the standard path, not $PATH
		char describe = '\0';        // -v or -V, or neither
		char bad_option = '\0';
		bool external = false;       // zsh's `command`: a builtin is not looked at
		size_t operand = 1;          // where the operands begin in argv
	};

	// Reads a `command` prefix's options WITHOUT removing anything.
	//
	// One reading, shared by the caller that strips the prefix to run what follows
	// and by the describing form that reports on its operand. Two readings of
	// `-pv` would eventually disagree, which is the drift the builtin registry
	// exists to prevent (#35).
	[[nodiscard]] command_prefix read_command_options(char* const* argv) const noexcept;

	// Strips every `command` prefix off the front of argv, leaving the command to
	// run. argv is left ALONE when the prefix asked to DESCRIBE a name, because
	// then there is nothing to run and describe_command reads the operand itself.
	command_prefix take_command_prefix(tl::arena_array<char*>& argv);
	void take_zsh_modifiers(tl::arena_array<char*>& argv, command_prefix& opts);
	bool dot_not_found(std::string_view operand, int error, int& status);
	// zsh's autocd: whether `name` was taken as `cd name`, and its status.
	[[nodiscard]] bool run_autocd(const char* name, int& status);
	int run_anonymous_function(const syntax::tree& t, syntax::node_index n);
	[[nodiscard]] bool zsh_command_failed(int status);
	// A command of a list failed: zsh's ZERR trap, then errexit, printexitvalue
	// and errreturn, all out of line. True to end the list, with `$?`.
	[[nodiscard]] bool command_failed(const syntax::tree& t, syntax::node_index n, int status);
	// Runs the ZERR trap for a command that failed with `status`.
	void run_zerr_trap(int status);
	// ZERR for a `return` with a failing status, as the unwind leaves a list.
	void zerr_on_return(int status);
	// THE DEBUG TRAP (#428), all out of line behind signal_state's byte.
	// zsh's: one command of a list, with the trap before it (DEBUG_BEFORE_CMD)
	// or after it; its status.
	int run_list_item_debugged(const syntax::tree& t, syntax::node_index n);
	// zsh's after-mode trap for the command that set DEBUG.
	void debug_after_set();
	// bash's, before `n` when it is a command bash runs it for: true when the
	// command must not run, its status left in `$?`.
	[[nodiscard]] bool debug_before_node(const syntax::tree& t, syntax::node_index n);
	// bash's, for a text of its own: a `for` iteration, a `for (( ))` clause.
	[[nodiscard]] bool debug_before_text(std::string_view text);
	[[nodiscard]] bool debug_before_iteration(const syntax::tree& t, syntax::node_index n);
	// bash's function call and `.`: of the traps `set` (signal_state's
	// call_traps bits), those the body does not keep are put aside, then back.
	// kDebugInBody in the answer says it keeps DEBUG.
	static constexpr uint8_t kDebugInBody = 0x80;
	[[nodiscard]] uint8_t hide_call_traps(uint8_t set, uint8_t kept);
	void unhide_call_traps(uint8_t hidden);
	void run_return_trap(int& status);
	[[nodiscard]] bool debug_before_body(const syntax::tree& t, syntax::node_index body);
	// bash's before a fork: the trap runs in the parent for each simple
	// command a pipeline or a `&` starts, as bash's does; true to skip.
	[[nodiscard]] bool debug_before_fork(const syntax::tree& t, syntax::node_index n);
	int run_pipeline_debugged(const syntax::tree& t, syntax::node_index n, bool background);
	// The trap itself, `text` the command it is before (or after); true when
	// the command must not run.
	[[nodiscard]] bool run_debug_trap(std::string_view text, bool before);
	// zsh's TRAPxxx for `signo`, called by name with the condition's number;
	// its status.
	int call_trap_function(int signo);
	// The EXIT trap the call that just returned set, if it set one (zsh's
	// endtrapscope). `status` is the call's, and a `return` in the trap
	// replaces it.
	void run_function_exit_trap(int& status);
	[[nodiscard]] bool is_modifier_at(const tl::arena_array<std::string_view>& fields,
	                                  size_t at) const;
	int no_command_to_redirect();
	[[nodiscard]] uint32_t noglob_words(const syntax::tree& t, const syntax::node& self) const;
	// `exec -c -l -a NAME` (zsh, bash).
	struct exec_options {
		char* name = nullptr;
		bool login = false;
		bool clear_environment = false;
	};
	bool read_exec_options(const tl::arena_array<char*>& argv, size_t& first, exec_options& opts);
	char* renamed_argv0(char* name, const exec_options& opts);

	// `command -v` and `command -V`. See the definition for why it is here and not
	// in builtins.cpp.
	int describe_command(const command_prefix& opts, char* const* argv);

	// The absolute pathname the command search finds for `name`, or false when
	// there is no executable of that name on the path searched. `standard` picks
	// the path `command -p` guarantees over $PATH.
	[[nodiscard]] bool search_path_for(std::string_view name, bool standard,
	                                   tl::string& out) const;
	// zsh's `=cmd` (#342): see command_runner::command_path.
	[[nodiscard]] bool command_path(std::string_view name, tl::string& out) const;

	// Runs one already-parsed tree, WITHOUT the EXIT trap: read a command at a
	// time, the trap belongs at the end of the input rather than at the end of
	// every command in it.
	//
	// `kind` is the ONE thing the shell's own input and an `eval` operand disagree
	// about, and it is a parameter rather than a second loop because a second loop
	// is what #74 was opened to remove: run_source carried a near-copy of this
	// function, and a guard added here - `run_pending_traps` - was silently absent
	// there for as long as the path existed.
	//
	// The syntax-error exit and the empty-tree answer are this function's; the
	// per-command work below is run_command_list's, which every compound body
	// shares (#77).
	int run_parsed(const syntax::tree& t, source_kind kind = source_kind::shell_input);
	// THE COMMAND LOOP, and after #77 the only one in the shell. Runs the children
	// of `list` one at a time, applying every guard exactly once for every reader:
	// `set -n`, pending traps, the exit and interrupt unwinds, and `set -e`.
	//
	// Three parameters carry everything its readers disagree about. `kind` decides
	// whether an escaping `break`, `continue` or `return` is consumed here - the
	// shell's own input has nothing left to hand it to - or travels outward to the
	// construct that owns it, which is what an `eval` operand and every compound
	// BODY need. `status` is what an empty list answers with: `$?` for the shell's
	// own input, and zero for a body, since POSIX gives an empty `case` item that
	// answer regardless of what ran before it.
	//
	// Three parameters rather than three loops, because three loops is what this
	// shell had: each of the two copies was missing a guard the original had, and
	// in both cases the drift was wider than the symptom anyone had reported.
	int run_command_list(const syntax::tree& t, syntax::node_index list,
	                     source_kind kind, int status);
	void echo_if_verbose(std::string_view unit, bool enabled);
	int run_node(const syntax::tree& t, syntax::node_index n);
	[[gnu::cold, gnu::noinline]] void empty_last_argument();  // `$_`
	// run_node's cases, each a tail call (#485).
	// Out of line, or the largest of them is a part of run_node again.
	template <auto Body, bool Construct = false>
	[[gnu::noinline]] int run_noted(const syntax::tree& t, syntax::node_index n);
	int run_error_node(const syntax::tree& t, syntax::node_index n);
	int run_foreground_pipeline(const syntax::tree& t, syntax::node_index n) {
		return run_pipeline(t, n);
	}
	int run_while(const syntax::tree& t, syntax::node_index n) {
		return run_loop(t, n, /*until=*/false);
	}
	int run_until(const syntax::tree& t, syntax::node_index n) {
		return run_loop(t, n, /*until=*/true);
	}
	int out_of_stack();
	// The same for what has already reported its error.
	int unwind_for_stack();
	// A command no list loop runs - an operand of `&&` or `||`, under `!` or
	// `time` - with bash's DEBUG trap before it (#428), which the list loop
	// gives a command of a list.
	int run_operand(const syntax::tree& t, syntax::node_index n) {
		if ((_state.signals().debug_trap() & signal_state::kDebugNode) != 0) [[unlikely]]
			return run_operand_debugged(t, n);
		return run_node(t, n);
	}
	int run_operand_debugged(const syntax::tree& t, syntax::node_index n);
	int run_simple_command(const syntax::tree& t, syntax::node_index n);
	bool run_function_command(const syntax::tree& t, syntax::node_index n,
	                          tl::arena_array<char*>& argv,
	                          const tl::arena_array<std::string_view>& assignments,
	                          const shell_state::function_definition* function, int& status);
	int run_found_command(const syntax::tree& t, syntax::node_index n, tl::arena_blocks& blocks,
	                      tl::arena_array<char*>& argv,
	                      tl::arena_array<std::string_view>& assignments,
	                      const command_prefix& cmd, const builtin_lookup& builtin);
	int run_external_command(const syntax::tree& t, syntax::node_index n, tl::arena_blocks& blocks,
	                         tl::arena_array<char*>& argv,
	                         tl::arena_array<std::string_view>& assignments,
	                         const command_prefix& cmd);
	// `background` is `a | b &` (#307): the stages are forked from this shell as
	// a background job and not waited for. See run_async.
	int run_pipeline(const syntax::tree& t, syntax::node_index n, bool background = false);
	// A pipeline's last stage under lastpipe (#399): whether the shell runs it
	// itself, and running it there with the pipe on fd 0.
	[[nodiscard]] bool last_stage_in_shell(const syntax::tree& t, syntax::node_index stage) const;
	[[nodiscard]] int refuse_rm_star(const syntax::tree& t, syntax::node_index n,
	                                 tl::arena_blocks& blocks);
	enum class stage_place : uint8_t { process, shell, layer };
	// What a last stage run in the shell leaves in zsh: a status, or none where
	// nothing ran - an assignment, `$empty`, a `noglob` or an `exec` alone.
	// $pipestatus has no element for it then, and $? is the stage's before it
	// unless a command substitution gave one (#511).
	enum class stage_left : uint8_t { status, nothing, substitution };
	// Whether a stage is placed by the word past `noglob` and `-`: the presets
	// with zsh's expansion. The ksh preset takes the two off as well, and places
	// the stage by the word it begins with.
	[[nodiscard]] bool reads_modifiers() const noexcept {
		return _state.opts().on(zsh_opt::opt::zshexpansion);
	}
	[[nodiscard]] stage_place last_stage_place(const syntax::tree& t, syntax::node_index stage) const;
	[[nodiscard]] bool reads_only_the_pipe(const syntax::tree& t, syntax::node_index n) const;
	void say_private_input(const builtin_lookup& builtin, const char* name, const syntax::tree& t,
	                       syntax::node_index n);
	int run_last_stage_in_shell(const syntax::tree& t, syntax::node_index stage, int input_fd,
	                            stage_place place);
	int run_stage_in_layer(const syntax::tree& t, syntax::node_index stage);
	// The pipeline lane (never-fork phase 1): a pipeline of externals and pure
	// builtins run with no fork, at top level or as a whole `$( )` body
	// (`capture`). kLaneRefused, having done nothing, when the fork path must run.
	static constexpr int kLaneRefused = -1;
	// `caught` (#434), from pipeline_in_layer: the signals a subshell resets,
	// held in a spawn_signal_window while the stages run; `ended_by` is then
	// set to a signal one of them sent that ends the layer's body, or 0.
	int run_pipeline_without_fork(const syntax::tree& t, syntax::node_index n,
	                              tl::arena_array<char>* capture, uint64_t caught = 0,
	                              int* ended_by = nullptr);
	// The pipeline lane's streamed first stage (#433): a reader builtin run in
	// the shell with fd 1 on `into`. Its status.
	int run_streamed_stage(char** argv, int into);
	// An unlinked scratch file at 10 or above, close-on-exec; -1, reported.
	[[nodiscard]] int scratch_file();
	void read_scratch_file(int fd, tl::arena_array<char>& out);
	[[nodiscard]] bool stage_fits_lane(const syntax::tree& t, syntax::node_index stage, uint32_t i,
	                                   uint32_t count) const;
	int run_and_or(const syntax::tree& t, syntax::node_index n);
	int run_compound_list(const syntax::tree& t, syntax::node_index n);
	int run_if(const syntax::tree& t, syntax::node_index n);
	int run_loop(const syntax::tree& t, syntax::node_index n, bool until);
	int run_for(const syntax::tree& t, syntax::node_index n);
	// zsh's `for k v in ...`: the names from `name_token` take the items in
	// turn, an absent one the empty string.
	int run_for_several(const syntax::tree& t, syntax::node_index n, uint32_t name_token,
	                    const tl::arena_array<std::string_view>& items);
	// `select name in ...`: a menu on standard error, a line from standard
	// input per pass, until end of input or a `break`.
	int run_select(const syntax::tree& t, syntax::node_index n, std::string_view var,
	               const tl::arena_array<std::string_view>& items);
	// zsh's `{ ... } always { ... }`.
	int run_try_always(const syntax::tree& t, syntax::node_index n);
	[[nodiscard]] int condition_match(expander& ex, std::string_view pattern, std::string_view text);
	[[gnu::noinline, gnu::cold]] int condition_match_dialect(expander& ex, std::string_view pattern,
	                                                         std::string_view text,
	                                                         uint8_t dialect);
	[[gnu::noinline, gnu::cold]] int run_case_dialect(const syntax::tree& t,
	                                                  const syntax::node& self, expander& ex,
	                                                  std::string_view text, bool last);
	int case_pattern_failed(const expander& ex);
	template <bool Dialect>
	[[gnu::always_inline]] int run_case_items(const syntax::tree& t, const syntax::node& self,
	                                          expander& ex,
	                   std::string_view text, bool last);
	// A `case` item's patterns under extendedglob or kshglob, the matching
	// one's (#b) and (#m) published.
	[[gnu::noinline, gnu::cold]] bool case_item_matches(const syntax::tree& t, const syntax::node& item,
	                                                    uint32_t count, expander& ex,
	                                                    std::string_view text, uint8_t dialect);
	// `(( ))` and `for (( ))` (#347).
	int run_arith_command(const syntax::tree& t, syntax::node_index n);
	int run_for_arith(const syntax::tree& t, syntax::node_index n);
	int run_repeat(const syntax::tree& t, syntax::node_index n);
	// One clause of an arithmetic command: 0 for non-zero, 1 for zero, 2 for
	// an expression the evaluator refused. A blank clause is `empty_status`.
	int arith_clause(std::string_view text, int empty_status, bool blank_is_zero = false);
	int arith_clause_traced(std::string_view text, int empty_status, bool blank_is_zero);
	int evaluate_clause(expander& ex, std::string_view text, bool blank_is_zero);
	int run_case(const syntax::tree& t, syntax::node_index n);
	// `[[ ... ]]` (#320), in conditional.cpp. Each helper answers 0 for true, 1
	// for false and anything else for an error that ends the evaluation.
	int run_conditional(const syntax::tree& t, syntax::node_index n);
	void trace_condition_binary(const syntax::tree& t, const syntax::node& self,
	                            std::string_view left, std::string_view right);
	int condition(const syntax::tree& t, syntax::node_index n, expander& ex,
	              tl::arena_array<std::string_view>& scratch);
	int condition_unary(const syntax::tree& t, const syntax::node& self, expander& ex,
	                    tl::arena_array<std::string_view>& scratch);
	int condition_binary(const syntax::tree& t, const syntax::node& self, expander& ex,
	                     tl::arena_array<std::string_view>& scratch);
	[[noreturn]] void run_pty_command(std::string_view source);
	int condition_regex(std::string_view subject, std::string_view pattern);
	int condition_posix_regex(std::string_view subject, std::string_view pattern);
	int condition_files(syntax::cond_op op, std::string_view left, std::string_view right);
	int condition_subscript_set(std::string_view operand, expander& ex);
	int variable_set(std::string_view operand, bool bash, expander& ex);
	int condition_integer(std::string_view text, int64_t& out);
	int condition_number(std::string_view text, arith_value& out);
	bool condition_operand(const syntax::tree& t, syntax::node_index word, expander& ex,
	                       tl::arena_array<std::string_view>& scratch, std::string_view& out);
	int run_subshell(const syntax::tree& t, syntax::node_index n);
	// The `( )` as a forked child: run_subshell when nothing lets it skip the fork.
	int run_subshell_forked(const syntax::tree& t, syntax::node_index n);
	template <class Body>
	int run_in_foreground_child(const syntax::tree& t, syntax::node_index n, Body body);
	// A Ctrl-Z in the middle of a reader makes it a job (#484, see
	// stoppable_reader). Offered to the call about to be made; `stop_reader`
	// asks again whether it may, for the call may have come from elsewhere.
	void offer_stop_to_reader(const syntax::tree& t, syntax::node_index n, const char* name);
	[[nodiscard]] bool reader_may_be_a_job() const noexcept;
	void stop_reader();
	void leave_reader(int status);
	int run_async(const syntax::tree& t, syntax::node_index n);
	// Marks the command `body` ends in as the last thing this forked child
	// runs, so it may replace the child rather than fork from it (#306).
	// `shells_own` when the process is the shell itself, ending with its input
	// (#420); run_if and run_case pass the claim on with the flag it had.
	void claim_last_command(const syntax::tree& t, syntax::node_index body,
	                        bool shells_own = false) noexcept;
	// True when `n` is that command and nothing still needs the shell alive.
	[[nodiscard]] bool may_replace_child(const syntax::tree& t, syntax::node_index n) const;
	// What the shell itself would still do on its way out (#420).
	[[nodiscard]] bool shell_has_more_to_do() const noexcept;
	// True when `n` is that claimed node, whatever the traps say: an `if` or a
	// `case` passes the claim on to the branch it takes (#307).
	[[nodiscard]] bool is_claimed(const syntax::tree& t, syntax::node_index n) const noexcept {
		return _last_tree == t.serial() && _last_node == n;
	}
	int run_function_definition(const syntax::tree& t, syntax::node_index n);
	// The functions a definition whose name is no plain word makes.
	[[nodiscard]] bool define_expanded_functions(const syntax::tree& t, syntax::node_index n,
	                                             const syntax::token& word, std::string_view text);
	[[nodiscard]] bool names_a_file(std::string_view target) const noexcept;
	bool redirect_both(syntax::token_kind op, int fd, std::string_view target,
	                   tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	// The last of zsh's several function names starting at token `first`.
	[[nodiscard]] static uint32_t last_function_name(const syntax::tree& t, uint32_t first) noexcept;
	// Returns false when the name is not a function, so the caller execs instead.
	// `known` is the caller's lookup of argv[0] when nothing has run since that
	// could have changed the table (#326); nullptr looks it up here. `zero_name`
	// is functionargzero's `$0` where that is not the function's name.
	bool try_run_function(const syntax::tree& t, tl::arena_array<char*>& argv, int& status,
	                      const shell_state::function_definition* known = nullptr,
	                      const char* zero_name = nullptr);
	bool export_prefix(const tl::arena_array<std::string_view>& expanded);
	int call_not_found_handler(const shell_state::function_definition& handler,
	                           const tl::arena_array<char*>& argv);
	void enter_flagged_function(const shell_state::function_definition& target, const char* name,
	                            uint32_t& caller_sticky, bool& sticky, int& caller_trace);
	[[nodiscard]] uint32_t traced_fixed_line(const shell_state::function_definition& target) const;
	void report_funcnest(const char* name) const;
	bool consume_loop_flow(bool& should_break);
	// Parses and runs source in this environment. Used by `eval`, `.` and a trap
	// body.
	//
	// `echo_as_read` is `set -v`, and only `.` asks for it: POSIX makes the option
	// write INPUT to standard error as it is read, and dash echoes a dot script's
	// text (per command, as this reads it) while echoing neither an `eval` operand
	// nor a trap body - both of which it has already echoed once as part of the
	// line that carried them.
	//
	// `claim_last` is a forked `$( )` child's (#289): its last command may replace
	// the child, as `( )`'s does. See claim_last_command.
	//
	// `whole` is zsh's `eval` (#398): the source is parsed in one piece before
	// any of it runs, instead of one complete command at a time.
	int run_source(std::string_view source, bool echo_as_read = false,
	               std::string_view file = {}, bool claim_last = false, bool whole = false);
	// `eval`'s operand: run_source under zsh's `(eval)` name for a diagnostic.
	// Out of line so the builtin dispatch that calls it carries no guard.
	[[gnu::noinline]] int run_eval_builtin(std::string_view source);
	int run_eval_operands(char* const* argv);
	// zsh's callhookfunc (#368): the hook function, then each function its
	// `_functions` Array names, in order, with `args`. `$?` is left as it was.
	bool run_hook(shell_state::hook_function which,
	              std::span<const std::string_view> args) override;
	// `name(args)` in arithmetic (#444).
	glob_reply run_glob_code(std::string_view code, std::string_view name,
	                         std::string_view context, tl::vector<tl::small_string>& replies);
	void name_of_directory(std::string_view path,
	                       tl::vector<tl::small_string>& answer) override;
	math_call_end run_math_function(const math_function& f,
	                                std::span<const tl::small_string> args) override;
	bool is_variable_set(std::string_view operand, bool& aborted) override;
	// PROMPT_SUBST and %j (#370), for `runtime/prompt_escapes.cpp`.
	bool substitute_prompt(std::string_view text, lesh::tl::string& out) override;
	bool expand_subscript(std::string_view text, lesh::tl::string& out) override;
	bool find_subscript(std::string_view name, std::string_view text, int64_t& first, int64_t& last,
	                    bool& range) override;
	bool read_searched(std::string_view name, std::string_view subscript,
	                   lesh::tl::string& found) override;
	bool run_in_builtin(std::string_view code, int* status) override;
	bool call_function(std::string_view name, std::span<const std::string_view> args,
	                   int& status) override;
	shell_state::list_text assign_list_text(std::string_view name, std::string_view text,
	                                        bool append) override;
	void list_jobs(tl::vector<shell_state::job_row>& out) const override;
	int signal_job(const char* spec, int signo) override;
	// One hook function by name, through `eval`'s door with every word quoted.
	int call_hook_function(std::string_view name, std::span<const std::string_view> args);
	// `zshexit`, on the main shell's way out after the EXIT trap (#368).
	void run_zshexit(int status);
	// `autoload` (#347).
	int run_autoload(char** argv);
	// `autoload +X`: `name`'s definition read from `file` and installed, or when
	// `file` is empty from the functions lesh brings (own_functions.h). -1 when
	// there is neither.
	int load_function(std::string_view name, const tl::string& file, bool ksh_style,
	                  bool no_aliases);
	void settle_extension(builtin_lookup& found, char** argv,
	                      std::span<const std::string_view> assignments, const command_prefix& cmd);
	// The file `name` loads from (`dir`, then $fpath when `fpath_too` or no
	// `dir`), or empty; and the directory an autoload stub was given.
	tl::string find_function_file(std::string_view name, std::string_view dir, bool fpath_too);
	[[nodiscard]] std::string_view stub_directory(std::string_view name) const;
	void report_not_found(std::string_view name, std::string_view from = {}) const;
	// `exec`. Returns only when there is no command to become, or the exec failed;
	// on success this process IS the command. See the definition for why it is not
	// a builtins.cpp builtin.
	int run_exec(const syntax::tree& t, syntax::node_index n,
	             tl::arena_array<char*>& argv,
	             const tl::arena_array<std::string_view>& assignments, bool demoted);
	// The builtins the executor owns - `command`, `exec`, `wait`, `eval` and `.`.
	// False when the name is none of them. See the definition, and
	// builtin_home::executor in runtime/builtins.h.
	// The test is here and the work out of line: every builtin asks, nearly
	// none is one of these, and the body's frame was paid by all of them.
	[[nodiscard]] bool try_run_executor_builtin(
		const syntax::tree& t, syntax::node_index n, tl::arena_array<char*>& argv,
		const tl::arena_array<std::string_view>& assignments, const command_prefix& cmd,
		const builtin_lookup& builtin, int& status) {
		return builtin.in_executor != executor_builtin::none &&
		       run_executor_builtin(t, n, argv, assignments, cmd, builtin, status);
	}
	bool run_executor_builtin(
		const syntax::tree& t, syntax::node_index n, tl::arena_array<char*>& argv,
		const tl::arena_array<std::string_view>& assignments, const command_prefix& cmd,
		const builtin_lookup& builtin, int& status);
	// `wait`, which needs the executor's record of background jobs.
	int run_wait(char* const* argv);
	int run_wait_with_options(char* const* argv);
	int wait_for_any(std::span<const uint32_t> of, pid_t& ended);
	int wait_for_operand(const char* operand, int& signo);
	// A job until it ends: its status. `signo` when a signal came first.
	int wait_for_job(job_table& table, job& one, int& signo, bool by_pid);
	void let_go_on(job& one) noexcept;

	// JOB CONTROL (#275), job_builtins.cpp.
	void join_job(pid_t group, bool foreground, pid_t shell) noexcept;
	[[nodiscard]] job_table* own_jobs() noexcept;
	[[nodiscard]] job_table& jobs_to_add_to();
	[[nodiscard]] const job_table* jobs_in_sight() noexcept;
	void poll_job(job& one) noexcept;
	void poll_jobs(job_table* table) noexcept;
	// Before a fork whose child may list the jobs it cannot ask about.
	void refresh_jobs() noexcept {
		if (_jobs != nullptr) [[unlikely]]
			look_at_jobs();
	}
	void look_at_jobs() noexcept;
	void go_on_with_rest(job& one) noexcept;
	void forget_job(job_table& table, const job& one, bool waited_for);
	void forget_ended_jobs(job_table& table);
	void start_job(const syntax::tree& t, syntax::node_index n, std::span<const pid_t> pids);
	void fill_job(job& one, const syntax::tree& t, syntax::node_index n,
	              std::span<const pid_t> pids);
	[[nodiscard]] job_line line_for_jobs() const;
	[[gnu::cold, gnu::noinline]] int foreground_job_news(const syntax::tree& t,
	                                                     syntax::node_index n,
	                                                     std::span<const pid_t> pids,
	                                                     std::span<const int> ended, int status);
	void job_has_stopped(job_table& table, job& one);
	void say_death(const job_table& table, const job& one);
	bool hold_rest(const syntax::tree& t, syntax::node_index n, job& one);
	bool fork_rest(job& one, bool of_stage, bool leaves);
	[[noreturn, gnu::cold]] void leave_rest(int status);
	void await_job(job& one);
	int continue_job(job_table& table, job& one, bool background);
	void write_captured(std::string_view text);
	job* job_named(const job_table* table, const char* who, const char* spec);
	[[gnu::noinline]] int run_fg_bg(char* const* argv, bool background);
	[[gnu::noinline]] int run_jobs(char* const* argv);
	int run_jobs_command(char* const* argv);
	void disown_job(job_table& table, const job& one);
	// `%1`, and under zsh's autoresume `vim` for a stopped vim. -1: neither.
	[[gnu::cold, gnu::noinline]] int resume_by_name(char* const* argv);
	[[gnu::cold, gnu::noinline]] int background_by_name(const syntax::tree& t,
	                                                    syntax::node_index n);
	// `$?` for one foreground process, and what else its end says.
	int foreground_result(const syntax::tree& t, syntax::node_index n, pid_t pid,
	                      int wait_status) {
		if (WIFEXITED(wait_status)) [[likely]]
			return WEXITSTATUS(wait_status);
		return foreground_job_news(t, n, {&pid, 1}, {&wait_status, 1}, 128 + WTERMSIG(wait_status));
	}
	// `now`: what is known of each already, from look_at_stages.
	void await_stages(pid_t group, std::span<const pid_t> pids, std::span<int> ended, bool timed,
	                  std::span<const job_phase> now = {});
	// THE LAST STAGE AT A PROMPT (#523), last_stage.cpp: the shell runs it while
	// the stages before it are a job of processes with the terminal. The record
	// lives in run_pipeline's frame, and only for such a stage.
	struct stage_job {
		stage_job* outer = nullptr;
		const syntax::tree* t = nullptr;
		syntax::node_index n{};
		pid_t group = 0;
		int tty = -1;                // the shell's, which it has not in a layer
		std::span<const pid_t> pids;
		std::span<int> ended;        // the wait statuses
		std::span<job_phase> now;
		size_t left = 0;             // how many have not ended
		uint32_t callbacks = 0;      // _callback_depth when it began
		int cut_by = 0;              // SIGQUIT or SIGTSTP: what ended the stage
		int status = 0;              // the stopped job's
		bool reclaimed = false;      // no process is left, and the terminal is back
		bool interrupted = false;    // one of them died of SIGINT
		tl::steady_clock::time_point noted{};  // when a Ctrl-C was, for all of them
		bool in_child = false;       // the process that goes on after a Ctrl-Z
		bool leaves = false;         // and ends with the stage
	};
	[[nodiscard]] bool stage_runs_at_prompt(const syntax::tree& t, syntax::node_index stage) const;
	[[nodiscard]] bool stage_wants_process(const syntax::tree& t, syntax::node_index stage) const;
	int run_last_stage_at_prompt(stage_job& job, syntax::node_index stage, int input_fd);
	[[gnu::cold, gnu::noinline]] void look_at_stages();
	void look_at_stage(stage_job& job, size_t which);
	void note_stage(stage_job& job, size_t which, int wait_status);
	// Such stages nest, in a loop or a trap. Those with a process left share one
	// group, which has the terminal: null and 0 when there is none.
	[[nodiscard]] stage_job* live_stage() const noexcept {
		for (stage_job* at = _stage_job; at != nullptr && !at->in_child; at = at->outer)
			if (at->cut_by != SIGTSTP && at->left != 0)
				return at;
		return nullptr;
	}
	[[nodiscard]] pid_t stage_group() const noexcept {
		const stage_job* const live = live_stage();
		return live != nullptr ? live->group : 0;
	}
	[[nodiscard]] bool in_the_stage() const noexcept;
	[[nodiscard]] bool stage_can_stop() const noexcept;
	// Before a fork or a spawn: the group the child is to join, which keeps the
	// terminal until the next boundary. 0 outside such a stage.
	[[nodiscard]] pid_t join_stage() noexcept {
		return _stage_job != nullptr ? join_producers() : 0;
	}
	[[gnu::cold, gnu::noinline]] pid_t join_producers() noexcept;
	// Whichever of `pids` is first.
	[[gnu::cold, gnu::noinline]] pid_t reap_in_stage(std::span<const pid_t> pids, int flags,
	                                                 int* status) noexcept;
	int look_at_producers() noexcept;
	[[nodiscard]] bool producer_stopped() const noexcept;
	void stop_later(pid_t group) noexcept;
	void pay_owed_stop() noexcept;
	void interrupt_noted() noexcept;
	void note_key_interrupt() noexcept;
	[[nodiscard]] bool interrupt_among_producers() noexcept;
	// In a wait that is no command boundary: a `$( )`'s, an open's.
	[[gnu::cold, gnu::noinline]] void look_while_waiting() noexcept;
	[[gnu::cold, gnu::noinline]] int look_in_utility() noexcept;
	bool stop_reader_in_stage();
	void look_later() noexcept {
		_stage_look_owed = true;
		g_any_pending = 1;
	}
	// The child of a `$( )` was started: in the producers' group, as a program is.
	void join_capture(pid_t pid) noexcept {
		if (_stage_job != nullptr && pid > 0) [[unlikely]]
			put_in_stage(pid);
	}
	[[gnu::cold, gnu::noinline]] void put_in_stage(pid_t pid) noexcept;
	// Every child of the shell, first thing: the producers are not its, and it is
	// beside them until it makes a group of its own.
	[[gnu::cold, gnu::noinline]] void leave_stages_in_child() noexcept;
	// `read` of a capture. EINTR when a signal or the producers have news.
	[[nodiscard]] ssize_t read_capture(int fd, char* into, size_t size) noexcept {
		if (g_stage_news != 0) [[unlikely]]
			look_while_waiting();
		return read_unless(fd, into, size, [] { return hung_up() || g_stage_news != 0; });
	}
	void read_to_end(int fd, tl::string& sink) noexcept;
	drain_end read_while_running(int fd, pid_t pid, tl::string& sink) noexcept;
	void suspend_stage();
	int suspend_stage_in_program(const syntax::tree& t, syntax::node_index n,
	                             std::span<const pid_t> pids, std::span<const int> ended);
	void goes_on_in_child(bool leaves) noexcept;
	void cut_stages() noexcept;
	int stopped_with_stages(job_table& table, job& one);
	const stage_job* add_producers(job& one, const stage_job* at);
	void return_stage_terminal(stage_job& job) noexcept;
	bool stage_input_ended() override;
	bool take_stage_terminal() override;
	void give_stage_terminal_back() override;
	enum class line_place : uint8_t { nowhere, at_top, inside };
	[[nodiscard]] line_place place_in_line(const syntax::tree& t, syntax::node_index n,
	                                       uint32_t& offset) const;
	void become_rest() noexcept;
	// zsh's `time` (#511) reports the processes of the pipeline it stands before,
	// each with the time it took itself. While one is timed the pipeline's code
	// says here which stage is over, the first to end first.
	struct timed_job;
	[[nodiscard]] bool is_timed(const syntax::tree& t, syntax::node_index n) const noexcept {
		return _timed != nullptr && _timed_node == n && _timed_tree == &t;
	}
	void timed_process(const syntax::tree& t, syntax::node_index n) noexcept;
	void timed_stage_over(size_t stage);
	void await_timed(std::span<const pid_t> pids, std::span<int> ended);
	void report_timed_stages(const syntax::tree& t, syntax::node_index n, bool last_in_shell);
	int run_timed_zsh(const syntax::tree& t, syntax::node_index n);
	// Reaping a foreground process: a stop ends the wait only under job control.
	[[nodiscard]] int foreground_flags() const noexcept {
		return _state.forms_process_groups() ? WUNTRACED : 0;
	}
	int run_negation(const syntax::tree& t, syntax::node_index n);
	// $pipestatus (#421). A command records its status as a pipeline of one
	// when the preset says it does - a bit the tree set as it was built
	// (syntax::node_flags) - and a pipeline records its stages, `!` what was
	// under it. Where the command was a stage, or under `!` or `time`, what
	// records after it wins.
	int noted(const syntax::tree& t, syntax::node_index n, int status) {
		if ((t[n].flags & _state.records_mask()) != 0)
			_state.record_status(status);
		return status;
	}
	int run_brace_group(const syntax::tree& t, syntax::node_index n);
	void note_negation(syntax::node_kind kind, int inner, int status);
	int run_trap_action(int signo, bool function, const tl::string& command);
	// A pipeline's statuses, one per stage. zsh leaves out a last stage the
	// shell ran that was assignments alone.
	void record_pipeline(int* statuses, uint32_t count, bool last_in_shell);
	// zsh's and bash's `time` and `coproc` (job_keywords.cpp).
	// Out of line under LTO too: run_node's frame is every command's.
	[[gnu::noinline]] int run_timed(const syntax::tree& t, syntax::node_index n);
	void report_shell_times();
	[[gnu::noinline]] int run_coproc(const syntax::tree& t, syntax::node_index n);
	[[gnu::noinline]] int run_disown(char* const* argv);
	void reap_disowned() noexcept;
	// The `2>&1` a `|&` gives the command before it.
	bool join_stderr_to_pipe(tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	bool coprocess_target(bool output, std::string_view& target);
	// zsh's and bash's `{name}>file` (named descriptors). variable_fd checks
	// `name` may take a new descriptor and picks one, 10 or above (-1 having
	// reported why not); variable_fd_opened stores it; close_variable_fd is
	// `{name}>&-`. The descriptor outlives the command, as in both shells.
	[[gnu::noinline]] int variable_fd(const syntax::tree& t, const syntax::node& r);
	// `restore`: the command's saves, null for `exec`'s.
	bool variable_fd_opened(const syntax::tree& t, const syntax::node& r, int fd,
	                        tl::arena_array<saved_fd>* restore);
	[[gnu::noinline]] bool close_variable_fd(const syntax::tree& t, const syntax::node& r,
	                                          tl::arena_array<saved_fd>* restore, redirect_walk& walk);

	// Builds an expander wired to this executor AND to this shell's options.
	//
	// One place, so an option cannot be honoured by three of the four expansion
	// sites and forgotten by the fourth. `set -u` was recorded and inert for
	// exactly that kind of reason: nothing ever read the flag.
	// GLOBBING IS A PARAMETER, `set -u` IS NOT. The two are independent properties,
	// and conflating them is what #39 cost: a case pattern must not be pathname-
	// expanded, so run_case built its own expander to turn globbing off - and in
	// doing so silently dropped error_on_unset, which is the only argument it was
	// not passing. `sh -u -c 'case $nope in *) echo x;; esac'` could not even
	// REPORT the unset parameter, let alone stop for it. A caller may choose
	// whether a pattern globs; no caller chooses whether `set -u` applies.
	[[nodiscard]] expander make_expander(bool glob_enabled) noexcept {
		return expander{_pool, _state, &_runner, glob_enabled, &_state,
		                &_state, _state.opts().error_on_unset,
		                zsh_opt::option_flags{_state.opts().flags}};
	}
	[[nodiscard]] expander make_expander() noexcept {
		return make_expander(!_state.opts().no_glob);
	}
	// True when `ex` reported an expansion error POSIX makes fatal, having arranged
	// for a non-interactive shell to stop. `${x?}` and `set -u` on an unset
	// parameter are the two cases; an interactive shell reports and carries on.
	// Forced inline: it is asked after every expansion, and one call more
	// left the inliner putting it out of line, which cost every assignment
	// (#365).
	// What a construct ended with, a failed expansion in it 1 where zsh's error
	// abort is on.
	[[nodiscard]] int construct_status(int status) const noexcept {
		return status == 2 && _expansion_error &&
		               _state.opts().on(zsh_opt::opt::errorabort)
		           ? 1
		           : status;
	}
	[[gnu::always_inline]] bool expansion_failed(const expander& ex) noexcept {
		if (!ex.fatal_error())
			return false;
		_expansion_error = true;
		if (stack_room::take_ended()) [[unlikely]] {
			_no_match = true;
			(void)unwind_for_stack();
			return true;
		}
		if (ex.zsh_error()) [[unlikely]] {
			zsh_expansion_failed(ex.zsh_exit());
			_arithmetic_abort = ex.arithmetic_error();
			return true;
		}
		// `sh -i -c`'s string ends here as well: it is no prompt to go back to.
		if (!_state.interactive() || _state.is_command_string())
			_exit_requested = true;
		return true;
	}

	// Expands an assignment's value and returns `NAME=value` with the value
	// expanded, WITHOUT applying it. Split out from apply_assignment because
	// `set -x` has to print the value the assignment takes, and expanding a second
	// time to print it would run a command substitution in the value twice.
	// The joined copy goes into `blocks` - the CALLER's owner, because only the
	// caller knows how long the returned view is read (#226).
	std::string_view expand_assignment(std::string_view text, tl::arena_blocks& blocks);
	// `NAME=value` read as its two halves, the value expanded (#326). `valid` is
	// false for text with no `=`. Both views live as long as `blocks` and the
	// text do: a plain value - `x=1` - IS the text, and expands without an
	// expander at all.
	struct assignment_parts {
		std::string_view name;
		std::string_view value;
		bool valid = false;
	};
	[[nodiscard]] assignment_parts expand_assignment_parts(std::string_view text,
	                                                       tl::arena_blocks& blocks);
	// expand_assignment_parts for an assignment of a tree with a process
	// substitution in it (#400): zsh's `x=<(ls)` starts it. Out of line, so
	// the assignment of every other tree runs the code it ran before.
	[[gnu::noinline]] assignment_parts expand_assignment_parts_of(const syntax::tree& t,
	                                                             syntax::node_index word,
	                                                             tl::arena_blocks& blocks);
	// `NAME=value` from the two halves, in `blocks`.
	[[nodiscard]] static std::string_view join_assignment(const assignment_parts& parts,
	                                                      tl::arena_blocks& blocks);
	// False when the name is READONLY, having reported it. See the definition.
	[[nodiscard]] bool apply_assignment_parts(const assignment_parts& parts);
	// POSIX 2.8.1's variable assignment error: arranges for a non-interactive
	// shell to exit and returns the status to report.
	int assignment_error();
	// ZSH'S ERROR ABORT (#285, owner 2026-12-19), its `errflag`: under `set -o
	// zsh` a refused readonly write abandons everything up to the nearest
	// `eval` (which returns 1), dot script (126) or subshell (exits 1), and at
	// the top a script exits 1 and a prompt abandons the line. It rides
	// `_exit_requested`, the unwind every construct already stops for, and
	// `_aborting` says that this one is to be contained. Returns 1.
	int abort_to_eval();
	[[nodiscard, gnu::cold]] int left_loop(int status) const noexcept;
	// bash's too many operands (failure_kind::discards), and arithmetic an
	// integer is given and cannot be read.
	int discard_to_top(int status);
	void memory_limit_passed(const char* what = "");
	// zsh's nomatch (#338), already reported: zsh's error abort under
	// errorabort, as for a refused readonly write, and otherwise the fatal
	// expansion error POSIX makes of any other. `_no_match` makes the command's
	// status 1, zsh's, rather than 2.
	// zsh's error abort for an expansion, or for `${x?}` (`exit_script`) the
	// exit zsh makes of it in a script, status 1, which no `eval` contains.
	[[gnu::cold]] void zsh_expansion_failed(bool exit_script) noexcept {
		if (shell_state::take_integer_report()) {  // `${i:=1+}`
			_no_match = true;  // the status is 1
			(void)discard_to_top(1);
			return;
		}
		if (exit_script && !_state.interactive()) {
			_no_match = true;
			_exit_requested = true;
			// zsh ends a subshell for it there and then, its EXIT trap not run.
			_skips_exit_trap = _state.like_zsh() && (_state.in_subshell() || in_layer());
			// bash's status for it in `bash -c` is 127, and 1 in a script.
			if (_state.current_emulation().shell == emulation::bash && !_state.in_subshell() &&
			    _state.is_command_string() && !_state.opts().exit_on_error)
				_exit_from_math = 127;
			_state.set_last_status(1);
			return;
		}
		no_match_failed();
	}
	[[gnu::cold]] void no_match_failed() noexcept {
		_no_match = true;
		if (_state.opts().on(zsh_opt::opt::errorabort))
			(void)abort_to_eval();
		else if (!_state.interactive())
			_exit_requested = true;
	}
	// Whether a redirection operand or a `$( )` body word may glob under
	// nomatch (#338), or be an `=cmd` under equals (#342), and so fail: such a
	// one keeps its fork, where the failure belongs to the child, and a file
	// operator's target goes through expand_globbed_target. See may_glob.
	[[nodiscard]] bool may_fail_to_match(std::string_view text) const noexcept {
		if (text.size() > 1 && text[0] == '=' && _state.opts().on(zsh_opt::opt::equals))
			[[unlikely]]
			return true;
		return _state.opts().on(zsh_opt::opt::nomatch) && may_glob(text);
	}
	// Whether a file redirection's target is globbed: where may_fail_to_match
	// says so, and in bash wherever a pattern is written in it (#469).
	// `any` takes every expansion for one that may give several words, `exact`
	// asks whether the variable is an array.
	enum class word_splits : uint8_t { none, any, exact };
	[[nodiscard]] bool may_glob_target(std::string_view text,
	                                   word_splits splits = word_splits::exact) const noexcept {
		if (text.size() > 1 && text[0] == '=' && _state.opts().on(zsh_opt::opt::equals))
			[[unlikely]]
			return true;
		// An unquoted `$(cmd)` splits into as many files as it names, and so does
		// an array. zsh does neither, nor globs, without multios.
		return (_state.opts().on(zsh_opt::opt::multios) && may_glob(text, splits)) ||
		       (_state.opts().on(zsh_opt::opt::basharrays) && bash_target_may_split(text));
	}
	[[nodiscard]] bool bash_target_may_split(std::string_view text) const;
	[[nodiscard]] bool may_glob(std::string_view text,
	                            word_splits splits = word_splits::none) const noexcept;
	[[nodiscard]] bool gives_fields(std::string_view text, size_t at) const noexcept;
	// A target that is one word and needs no expander: that word.
	[[nodiscard]] bool read_simple_target(std::string_view text, tl::arena_array<char>& joined,
	                                      std::string_view& value) const;
	// zsh's cshnullglob (#338): a command, `for` list or array whose patterns
	// all matched nothing fails as nomatch does, worded `no match`.
	void check_csh_null_glob(expander& ex) noexcept {
		if (ex.every_pattern_failed() && _state.opts().on(zsh_opt::opt::cshnullglob) &&
		    !_state.opts().on(zsh_opt::opt::nullglob) && !ex.fatal_error()) [[unlikely]]
			ex.report_csh_no_match();
	}
	// Whether a special builtin's redirection error ends a script: POSIX's
	// rule, which zsh keeps behind posixbuiltins (on in sh and ksh); bash
	// outside posix mode carries on too.
	[[nodiscard]] bool special_builtins_fatal() const noexcept {
		return _state.opts().on(zsh_opt::opt::posixbuiltins);
	}
	// A redirection's failure status: 2 in sh, as dash has it; 1 in zsh, bash
	// and ksh, and after a nomatch failure.
	[[nodiscard]] int redirection_error_status() noexcept {
		if (_open_ended_by != 0) [[unlikely]]
			return 128 + std::exchange(_open_ended_by, 0);
		return _no_match || _state.current_emulation().shell != emulation::sh ? 1 : 2;
	}
	// bash's reading of the same abort (#469): it takes the rest of the LINE,
	// and the script, the `eval` or the `.` it is on goes on with its next one.
	// In a subshell the shell ends, and under `set -e` too unless the failure
	// was arithmetic's.
	// bash runs a `$( )` without the shell's `set -e` unless shopt's
	// inherit_errexit is on (#469).
	void clear_inherited_errexit() noexcept {
		if (_state.current_emulation().shell == emulation::bash &&
		    (_state.opts().shopts & shopt::kInheritErrexit) == 0)
			_state.mutable_opts().exit_on_error = false;
	}
	[[nodiscard]] bool abandons_line() const noexcept {
		return _state.current_emulation().shell == emulation::bash && !_state.in_subshell() &&
		       (!_state.opts().exit_on_error || _arithmetic_abort) && !bash_posix();
	}
	// zsh's continueonerror: a script goes on after the line, `-c` does not.
	[[nodiscard]] bool continues_on_error() const noexcept {
		return _state.zsh_option_on(static_cast<size_t>(zsh_opt::row("continueonerror"))) &&
		       !_state.is_command_string() && !_state.in_subshell();
	}
	// bash's `set -o posix`, in which POSIX's list of errors ends a script.
	[[nodiscard]] bool bash_posix() const noexcept {
		return (_state.opts().shopts & shopt::kPosix) != 0;
	}
	[[nodiscard]] int posix_error(int status) noexcept {
		if (bash_posix() && !_state.interactive())
			_exit_requested = true;
		return status;
	}
	// Where an `eval`, a dot script or a prompt line contains that abort:
	// true when one reached it, having cleared it.
	[[nodiscard]] bool contain_abort() noexcept {
		if (!_aborting)
			return false;
		_aborting = false;
		_no_match = false;
		_exit_requested = false;
		return true;
	}
	// One `set -x` trace line: the expanded PS4, then the command as it will run.
	void trace_command(const tl::arena_array<std::string_view>& prefix,
	                   char* const* argv, const syntax::tree* t = nullptr,
	                   syntax::node_index n = 0);
	// `y='a b'` or `q=( 1 'b c' )`, an operand of a declaration spelled as zsh's
	// reserved word; false for any other word.
	[[nodiscard]] bool trace_assignment(tl::string& line, const char* word, size_t index,
	                                    const syntax::tree& t, syntax::node_index n);
	// The expanded PS4 a trace line starts with, appended to `line`.
	void trace_prefix(tl::string& line);
	[[nodiscard]] bool traces_syntax() const noexcept;
	void trace_line(std::string_view text);
	void trace_for(const syntax::tree& t, syntax::node_index n, std::string_view name,
	               std::string_view value);
	[[nodiscard]] std::string_view trace_arithmetic(std::string_view text, expander& ex,
	                                                bool clause);
	int run_case_traced(const syntax::tree& t, syntax::node_index n, expander& ex,
	                    std::string_view text, bool last);
	// A whole trace line, onto `_xtrace_fd`.
	void write_trace(std::string_view line);

	// True when a failing command must exit the shell rather than merely end a list.
	[[nodiscard]] bool errexit_fires(int status) const noexcept {
		return status != 0 && _state.opts().exit_on_error &&
		       _errexit_suppressed == 0 && !_status_tested;
	}
	// zsh's errreturn: the same test, against the call's own conditions only.
	[[nodiscard]] bool errreturn_fires(int status) const noexcept {
		return status != 0 && _state.opts().on(zsh_opt::opt::errreturn) &&
		       _errexit_suppressed == _errreturn_floor && !_status_tested;
	}

	// Suppresses `set -e` for the duration of a scope. RAII rather than
	// increment/decrement by hand, so an early return cannot leave the count
	// raised - which would silently disable errexit for the rest of the run.
	class errexit_suppression : private unwind_canary::guard {
	public:
		explicit errexit_suppression(tree_walking_executor& owner) noexcept
			: _owner(owner) { ++_owner._errexit_suppressed; }
		~errexit_suppression() { --_owner._errexit_suppressed; }
		errexit_suppression(const errexit_suppression&) = delete;
		errexit_suppression& operator=(const errexit_suppression&) = delete;
	private:
		tree_walking_executor& _owner;
	};
	// Raises the loop depth for as long as one loop is running, condition
	// included: `while break; do ...; done` leaves the loop in dash, so the
	// condition counts as inside it. RAII for the same reason errexit_suppression
	// is - run_loop returns from six places, and a depth left raised would make
	// every later `break` at the top level unwind instead of doing nothing.
	class loop_scope : private unwind_canary::guard {
	public:
		explicit loop_scope(tree_walking_executor& owner) noexcept
			: _owner(owner), _process_subs_mark(owner._process_subs.size()), _room(owner._pool) {
			++_owner._loop_depth;
		}
		~loop_scope() { --_owner._loop_depth; }
		loop_scope(const loop_scope&) = delete;
		loop_scope& operator=(const loop_scope&) = delete;
		// After each run of the body: the process substitutions its commands
		// started end with it (#400). A body that is one command - `repeat 200
		// cat <(x)`, `for i (a b) cat <(x)` - is no list, so no list element
		// finishes them, and without this every iteration left a child unreaped.
		//
		// For the same reason the signals are looked at here: a list does it after
		// each command, and Ctrl-C in `repeat 1000000000 :` or `for ((;;)) { }`
		// would wait for the last round (#504). `status` is the round's.
		void end_iteration(const syntax::tree& t, int& status) const {
			if (t.has_process_subs() && _owner.process_subs_since(_process_subs_mark)) [[unlikely]]
				_owner.finish_process_subs(_process_subs_mark);
			if (_owner._state.signals().any_pending()) [[unlikely]]
				_owner.run_round_traps(status);
		}
	private:
		tree_walking_executor& _owner;
		size_t _process_subs_mark;
		const tl::fresh_room _room;  // for the body, after the word list
	};
	void run_pending_traps();
	void run_round_traps(int& status);
	[[nodiscard]] bool run_traps_in_list(int& status);
	[[nodiscard]] int run_traps_of_the_line();
	void abandon_line(int status);
	// Runs the EXIT trap. True when the BODY itself called `exit`, in which case
	// `status` is the status the shell must exit with - `trap 'exit 7' EXIT` wins
	// over the `exit 1` that reached the trap, and a body that merely ran commands
	// does not change the status at all.
	bool run_exit_trap(int& status);
	bool run_exit_action(int& status);
	void end_by_signal(int signo);
	void note_status_at_end() noexcept;
	bool leave_by_signal(int& status);
	std::optional<int> _status_at_end;
	// What became of the programs the shell waited for while a SIGINT was pending
	// that would end it (#536): bash goes on after one that took the key for itself.
	enum class interrupt_seen : uint8_t { no, survived, died };
	interrupt_seen _interrupt_seen = interrupt_seen::no;
	[[gnu::cold, gnu::noinline]] void note_interrupt_in_wait(int status) noexcept {
		if (!_state.signals().interrupt_ends_shell())
			return;
		note_status_at_end();
		if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT)
			_interrupt_seen = interrupt_seen::died;
		else if (_interrupt_seen == interrupt_seen::no)
			_interrupt_seen = interrupt_seen::survived;
	}
	// Finds and runs a dot script, `.`'s whole job. False when the script could not
	// be found or read, having reported it: the caller decides what that costs, the
	// answer being different for an interactive shell and for `command .`.
	bool run_dot_script(std::string_view operand, int& status, char* const* args = nullptr,
	                    bool here_first = false);
	// The pathname $PATH gives for a dot script. Separate from search_path_for
	// because a dot script need only be READABLE - see the definition.
	[[nodiscard]] bool search_path_for_dot(std::string_view name,
	                                       tl::string& out) const;
	// Records what fd `n` holds before a redirection displaces it. Returns false
	// only when the copy could not be made for a reason other than "it was not
	// open", which is recorded rather than treated as an error.
	bool save_fd(int fd, tl::arena_array<saved_fd>* restore);
	bool apply_redirection(const syntax::tree& t, syntax::node_index n,
	                       tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	bool open_onto(syntax::token_kind op, int fd, std::string_view target);
	[[nodiscard]] int open_target(char* path, int flags);
	[[nodiscard]] int open_unless_signalled(char* path, int flags);
	[[nodiscard]] int open_ends_for();
	// A token's text with its line continuations removed, the rewritten copy - when
	// one is needed at all - taken from `blocks`. See the definition.
	[[nodiscard]] std::string_view joined_text(std::string_view text,
	                                           tl::arena_blocks& blocks);
	bool apply_here_doc(const syntax::tree& t, syntax::node_index n,
	                    tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	bool apply_here_string(const syntax::tree& t, syntax::node_index n,
	                       tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	// The text a here-document or a here-string feeds, onto `fd`. See the
	// definitions.
	bool feed_input(int fd, std::string_view text, tl::arena_array<saved_fd>* restore,
	                redirect_walk& walk);
	[[nodiscard]] int input_holding(std::string_view text);
	bool apply_redirections(const syntax::tree& t, syntax::node_index command,
	                        tl::arena_array<saved_fd>* restore);
	// The multios machinery (#353); see apply_redirections.
	[[nodiscard]] static target_kind kind_of(syntax::token_kind op,
	                                         std::string_view target) noexcept;
	bool save_once(int fd, tl::arena_array<saved_fd>* restore, redirect_walk& walk);
	[[nodiscard]] static multio* find_multio(redirect_walk& walk, int fd) noexcept;
	bool before_target(redirect_walk& walk, int fd, target_kind kind, bool& joining);
	bool after_target(redirect_walk& walk, int fd, target_kind kind, bool joining);
	bool add_member(redirect_walk& walk, int fd, int source);
	bool begin_multio(redirect_walk& walk, int fd, bool input);
	static void drop_multio(redirect_walk& walk, multio& m) noexcept;
	static void discard_multios(redirect_walk& walk) noexcept;
	bool start_writers(redirect_walk& walk, tl::arena_array<saved_fd>* restore);
	[[nodiscard]] pid_t fork_feeder() noexcept;
	[[noreturn]] void run_writer(redirect_walk& walk, const multio& own, bool follows);
	void finish_orphan_writers() noexcept;
	void fork_command_from_writers();
	void restore_fds(tl::arena_array<saved_fd>& saved);
	// What an `exec` inside the command whose saves `saved` holds recorded
	// for the layer's boundary on the same fds, dropped (see restore_fds).
	void drop_layer_fds_under(const tl::arena_array<saved_fd>& saved) noexcept;
	// restore_fds's body, for any list: in reverse, multio writers reaped last.
	void restore_fd_entries(std::span<const saved_fd> saved);
	// What the executor keeps per open layer (#331 phase 2); see run_in_layer.
	struct layer_entry {
		size_t fds = 0;          // _layer_fds's size at entry
		job_table* jobs = nullptr;        // the shell's, out of the body's reach
		job_table* outer_jobs = nullptr;  // _outer_jobs at entry
		uint64_t variable_fds = 0;
		int errexit_depth = -1;
		bool exit_trap_ran = false;
		bool input_ended = false;
		// What the body's commands set in the executor while the command the
		// `$( )` is a word of is still being expanded: a child took it with it,
		// and that command must not see it (#331 phase 3).
		bool expansion_error = false;
		bool saw_extended_assignment = false;
		// THE LAZY FORK'S (#331 phase 4). Whether the body may fork out of
		// this layer partway (a `$( )`'s and a `( )` inside one; not
		// run_in_layer's), the string its standard output goes to - the
		// capture's, or the one a `( )` inherited, null for a real fd - and
		// the stood-aside sinks already there when it opened.
		bool lazy = false;
		tl::string* sink = nullptr;
		size_t suspended = 0;
		// $pipestatus as the layer found it: the body's pipelines are the
		// child's, and the parent sees only the subshell's own status (#421).
		shell_state::status_snapshot statuses;
	};
	[[nodiscard]] bool enter_layer(layer_entry& entry);
	// The boundary: contains the unwinds, runs the layer's EXIT trap, puts the
	// descriptors back, leaves the state's layer. The layer's status.
	int leave_layer(const layer_entry& entry, int status);
	// `fd` saved for the open layer's lifetime, as save_fd saves it for a
	// command's: a copy at 10 or above, or "it was closed".
	bool save_fd_for_layer(int fd);
	[[nodiscard]] bool in_layer() const noexcept { return _state.layer_depth() != 0; }
	// The innermost layer is one the body may fork out of (#331 phase 4).
	[[nodiscard]] bool lazy_layer() const noexcept {
		// Not a layer an extension builtin's call is running inside (#433):
		// its frames are on this stack, and a fork's parent would go on
		// running them.
		return !_layer_stack.empty() && _layer_stack.back()->lazy && _lazy_off == 0 &&
		       _state.layer_above_lazy_floor();
	}
	// What a lazily forked child's background writers still send down its
	// pipe once the child is gone, appended where its output went when the
	// `$( )` that owns `sink` ends - as a forked `$( )` reads to EOF.
	void drain_pending_captures(const tl::string* sink) noexcept;
	// THE LAZY FORK (#331 phase 4): see the definition. True in the parent,
	// which abandons the body; false in the child, which goes on, and when
	// no lazy layer is open.
	bool fork_out_of_layer(shell_state::unscoped why) override;
	shell_state::trap_in_wait run_traps_in_wait() override;
	shell_state::trap_in_wait run_traps_and_wait_on();
	void sigchld_trap_set() override;
	[[nodiscard]] bool at_the_top() const noexcept {
		return _function_depth == 0 && _source_depth == 0;
	}
	void end_wait() override;
	// fork_out_of_layer's child half.
	void become_layer_child(layer_entry& entry, int write_end) noexcept;
	// A child forked inside a layer for a reason of its own (a `$( )` that
	// does not fit one): every layer dropped, none put back.
	void forget_layers_in_child() noexcept;
	// Whether a builtin the body reaches can run in the layer: its effects
	// are ones the layer saves and its output goes through the sink. Asked
	// with the words expanded, so the answer is exact.
	[[nodiscard]] bool builtin_fits_layer(const builtin_lookup& builtin, char* const* argv) const;
	// A path that may be fd 1 itself: /dev/stdout, /dev/fd/N, /proc/...
	[[nodiscard]] static bool names_standard_output(std::string_view path) noexcept {
		return path == "/dev/stdout" || path.starts_with("/dev/fd/") || path.starts_with("/proc/");
	}
	// Whether a command's own redirections read or name fd 1, which in a
	// forked body was the capture pipe.
	[[nodiscard]] bool redirections_reach_stdout(const syntax::tree& t, syntax::node_index command) const;
	// Whether an EXPANDED redirection target opens fd 1 by another name:
	// `> "$f"`, `> dev/stdout` from /, `>/dev/./fd/1` (#440).
	[[nodiscard]] bool target_reaches_stdout(std::string_view target) const;
	// True when a builtin's output could not be written, having reported it and
	// thrown away whatever stdio still holds.
	[[nodiscard]] bool wants_null_command(const syntax::tree& t, syntax::node_index n) const noexcept;
	bool push_null_command(const syntax::tree& t, syntax::node_index n,
	                       tl::arena_array<char*>& argv, tl::arena_blocks& blocks);
	// errno of a failed write to standard output, reported; 0 for none.
	int drop_unwritable_output(const char* name, const syntax::tree& t, syntax::node_index n);
	// True when a command carries any redirection at all, so the no-command-name
	// case can skip forking when there is nothing to perform.
	[[nodiscard]] static bool has_redirections(const syntax::tree& t,
	                                           syntax::node_index command) noexcept;
	[[nodiscard]] static bool redirects_input(const syntax::tree& t,
	                                          syntax::node_index command) noexcept;
	// Performs the redirections of a command that has NO command name, in a
	// subshell, and returns the status POSIX gives that command.
	int run_redirections_only(const syntax::tree& t, syntax::node_index n);
	[[gnu::noinline, gnu::cold]] int assign_redirected(const syntax::tree& t, syntax::node_index n,
	                                                   tl::arena_blocks& blocks,
	                                                   uint64_t substitutions_before);

	// Expands a command's words into a NUL-terminated argv whose bytes `blocks`
	// owns - the caller's owner, declared beside the argv it fills, because past
	// the arena's boundary each word's copy is a `malloc` block somebody has to
	// free and the argv's scope is the only one that knows when (#226).
	// Returns false when the command expanded to nothing at all, which is not an
	// error - `$empty` as an entire command is a no-op.
	bool build_argv(const syntax::tree& t, syntax::node_index n,
	                tl::arena_array<char*>& argv, tl::arena_blocks& blocks,
	                tl::arena_array<std::string_view>* assignments = nullptr);
	// zsh expands `x=$(cmd)` of `typeset` and its kin, and the words after it, with the
	// command's redirections in place (#471): kSimpleRedirectsFirst, of the parser.
	struct early_redirections {
		const syntax::tree* tree;
		syntax::node_index command;
		early_redirections* outer;  // of a command whose operand runs this one
		bool applied;
		tl::arena_array<saved_fd> saved;
		int xtrace_fd;
	};
	[[gnu::cold, gnu::noinline]] int run_redirected_declaration(const syntax::tree& t,
	                                                            syntax::node_index n);
	[[gnu::cold, gnu::noinline]] bool redirect_early(const syntax::tree& t, syntax::node_index n);
	// build_argv's words with a NUL in them, and a call's way of taking them.
	[[gnu::cold, gnu::noinline]] void publish_operands(
		tl::vector<shell_state::declaration_operand>& operands, const tl::arena_array<char*>& argv,
		std::span<const std::string_view> fields);
	[[gnu::cold, gnu::noinline]] void take_call_notes(const tl::arena_array<char*>& argv);
	[[nodiscard]] bool apply_assignment(std::string_view text);

	// Applies an assignment PREFIX, remembering what to put back.
	//
	// POSIX 2.9.1: a prefix on a SPECIAL builtin persists after the command - which
	// is why `x=1 . /dev/null; echo $x` prints 1 in dash - and a prefix on anything
	// else lasts only for its duration. `command` DEMOTES a special builtin to a
	// regular one, and then the prefix is restored too: `a=b command :; echo $a`
	// prints `a`.
	//
	// `restore` is left EMPTY when the prefix persists, so one call site can serve
	// both rules. Returns false when a name was refused as readonly, having
	// reported it - and the caller must still run the restores, or a redirection it
	// applied would leak into the shell's own fds.
	//
	// One function because four call sites apply a prefix - a function call, a
	// builtin in the table, one of the executor's own, and `exec` - and two of them
	// simply forgot to. `x=1 eval 'echo $x'` printed a blank line for that reason.
	//
	// What a prefix displaced goes on `_prefix_saves`, above the mark the caller
	// took as `_prefix_saves.size()` before the call, and restore_prefix(mark)
	// puts it back and pops it. A command run while the prefix stands pushes and
	// pops above it, so the stack is the commands in progress (#350 stage 6): a
	// warm `IFS= read -r line` saves and restores without the heap.
	// `exports` for a function call, whose commands see the prefix in their
	// environment, in every shell.
	[[nodiscard]] bool apply_prefix(const tl::arena_array<std::string_view>& assignments,
	                                bool persist, bool exports = false) {
		return assignments.empty() || apply_assignments(assignments, persist, exports);
	}
	[[nodiscard]] bool apply_assignments(const tl::arena_array<std::string_view>& assignments,
	                                     bool persist, bool exports);
	// bash's, before a function, `eval`, `.` and `unset` (#469): each assignment
	// makes a binding (shell_state::make_temporary), which end_prefix drops.
	// The caller has called begin_prefix.
	[[nodiscard]] bool bind_prefix(const tl::arena_array<std::string_view>& assignments);
	// What the call about to start has to see to first: bash's prefix variables,
	// and arguments that hold a NUL (#471), which stay noted while any wait.
	enum call_note : uint8_t { call_prefix = 1, call_nuls = 2 };
	uint8_t _call_notes = 0;
	// Whether a special builtin's prefix outlives it: POSIX's rule, which zsh has
	// behind posixbuiltins and bash behind its posix mode.
	[[nodiscard]] bool prefix_persists(bool special, const command_prefix& cmd) const noexcept;
	// Puts back what apply_prefix displaced since `mark`, and pops it.
	void restore_prefix(size_t mark) {
		if (_prefix_saves.size() != mark) [[unlikely]]
			restore_saved_prefix(mark);
	}
	void restore_saved_prefix(size_t mark);
	// One extended assignment (#283) - `f=(...)`, `f+=(...)`, `f+=x` - expanded
	// and applied, its trace text pushed to `traced`. False when it was refused,
	// having reported why; an expansion error sets _expansion_error instead.
	[[nodiscard]] bool refuse_element_list(std::string_view name, bool list);
	[[nodiscard]] int glob_assignment(std::string_view text, tl::arena_blocks& blocks,
	                                  tl::arena_array<std::string_view>& traced);
	[[nodiscard]] bool apply_indexed_list(const syntax::tree& t, const syntax::node& list,
	                                      std::string_view name, bool append, expander& ex,
	                                      lesh::tl::arena_blocks& blocks,
	                                      lesh::tl::arena_array<std::string_view>& elements);
	[[nodiscard]] bool insert_elements(std::string_view name, int64_t at,
	                                   std::span<const std::string_view> with);
	[[nodiscard]] bool apply_whole_assignment(const syntax::tree& t, syntax::node_index n,
	                                          std::string_view head, std::string_view name,
	                                          size_t eq, expander& ex, tl::arena_blocks& blocks,
	                                          tl::arena_array<std::string_view>& traced);
	// zsh's `2=x` and `3+=y`: a positional parameter by its number (#395). Only
	// zsh's grammar reads such a word as an assignment.
	[[nodiscard]] static bool is_positional_name(std::string_view name) noexcept {
		return !name.empty() && static_cast<unsigned char>(name[0] - '0') < 10;
	}
	[[nodiscard]] std::string_view traced_list(std::string_view head,
	                                           std::span<const std::string_view> values,
	                                           tl::arena_blocks& blocks, bool list = true);
	[[nodiscard]] bool apply_extended_assignment(const syntax::tree& t, syntax::node_index n,
	                                             tl::arena_blocks& blocks,
	                                             tl::arena_array<std::string_view>& traced);
	// An array operand of a declaration builtin (#285), expanded into a
	// shell_state::declaration_operand and its name pushed to `fields`.
	[[nodiscard]] bool expand_declaration_operand(
		const syntax::tree& t, syntax::node_index n, expander& ex,
		tl::arena_array<std::string_view>& fields,
		tl::vector<shell_state::declaration_operand>& operands);
	// A command with no command name: its assignments, scalar and extended, in
	// the order they were written. 0, or the status the command ends with.
	[[nodiscard]] int apply_assignments_in_order(const syntax::tree& t, syntax::node_index n,
	                                             tl::arena_blocks& blocks,
	                                             tl::arena_array<std::string_view>& traced);
	// D6 of #283: an extended assignment may not prefix a command. Reports the
	// first and returns the status, or returns 0 when there is none.
	[[nodiscard]] bool apply_element_assignment(const syntax::tree& t, syntax::node_index n,
	                                            std::string_view head, std::string_view name,
	                                            std::string_view subscript, size_t eq,
	                                            expander& ex, tl::arena_blocks& blocks,
	                                            tl::arena_array<std::string_view>& traced);
	[[nodiscard]] int refuse_extended_prefix(const syntax::tree& t, syntax::node_index n);
	[[nodiscard]] std::string_view bash_prefix(const syntax::tree& t, syntax::node_index n,
	                                           tl::arena_blocks& blocks);
	[[nodiscard]] std::string_view appended_prefix(const syntax::tree& t, syntax::node_index n,
	                                               tl::arena_blocks& blocks);
	// `h[key]=v` and `h[key]+=v` on a hash (#365); apply_element_assignment's
	// arguments. Out of line so the indexed path is the size it was.
	[[gnu::noinline]] bool apply_key_assignment(const syntax::tree& t, syntax::node_index n,
	                                            expander& ex, tl::arena_blocks& blocks,
	                                            tl::arena_array<std::string_view>& traced);
	// A hash's list, `h=(...)` or `h+=(...)` (#365): the keyed form's pairs,
	// or else its words as an Array's are. False when reported.
	[[gnu::noinline]] bool expand_hash_list(const syntax::tree& t, const syntax::node& list,
	                                        expander& ex, tl::arena_array<std::string_view>& pairs);
	// A hash's list (#365): `([k]=v ...)`, each element `[key]=value` as
	// written. `pairs` gets key, value, key, value...: 1 when every element
	// had that shape, 0 when none did and nothing was expanded, -1 (reported)
	// when some did and some did not.
	[[nodiscard]] int expand_keyed_list(const syntax::tree& t, const syntax::node& list,
	                                    expander& ex, tl::arena_array<std::string_view>& pairs);
	// `name=(... [k]=v [k]+=v ...)`, a list with an element of that shape in
	// it, on an Array or a hash; `elements` gets what an Array landed as, for
	// the trace. False when refused, reported.
	[[gnu::noinline, gnu::cold]] bool apply_keyed_list(const syntax::tree& t,
	                                                   const syntax::node& list,
	                                                   std::string_view name, bool append,
	                                                   expander& ex, tl::arena_blocks& blocks,
	                                                   tl::arena_array<std::string_view>& elements);
	// Expands the values of an assignment prefix, leaving the names alone, so the
	// child of a fork is handed text it only has to split and set.
	//
	// The expansion belongs to the shell that READ the command, and doing it in the
	// child was a bug rather than an optimisation: the child built its expander with
	// no command runner, so a substitution in a prefix value had nothing to run it
	// and `x=$(echo z) sh -c 'echo $x'` exported x empty (#31).
	[[nodiscard]] bool expand_prefix(const tl::arena_array<std::string_view>& assignments,
	                                 tl::arena_array<std::string_view>& expanded,
	                                 tl::arena_blocks& blocks);

	// What `spawn` started. `pid` is the child to reap; -1 when no process
	// could be made, already reported; and 0 when the command FAILED BEFORE IT
	// RAN, in the spawn lane, where `status` is what the fork lane's child would
	// have exited with - 127, 126, or a redirection's 2 - and the diagnostic is
	// already written.
	struct spawned {
		pid_t pid = -1;
		int status = 0;
	};

	// Starts an external command and returns its pid. Never returns in a forked
	// child.
	//
	// TWO LANES (#290). The FORK lane forks, applies the redirections in the
	// child and execs. The SPAWN lane is `posix_spawn` with the redirections
	// applied in the shell around it, as a builtin's are - taken only where the
	// two are provably the same process at exec; see `spawn_lane_fits`.
	[[nodiscard]] spawned spawn(tl::arena_array<char*>& argv, const spawn_context& ctx,
	                            const tl::arena_array<std::string_view>* assignments = nullptr,
	                            const syntax::tree* t = nullptr,
	                            syntax::node_index command = 0,
	                            bool standard_path = false);
	[[nodiscard]] spawned spawn_command(tl::arena_array<char*>& argv, const spawn_context& ctx,
	                                    const tl::arena_array<std::string_view>* assignments,
	                                    const syntax::tree* t, syntax::node_index command,
	                                    bool standard_path);
	// spawn for a command with a process substitution pending or named by a
	// redirection (#400): starts the operands', hands the command what is not
	// yet handed - close-on-exec cleared, so it holds them across exec or
	// `posix_spawn` alike - and closes the shell's copies once it has them.
	[[gnu::noinline]] spawned spawn_with_process_subs(
		tl::arena_array<char*>& argv, const spawn_context& ctx,
		const tl::arena_array<std::string_view>* assignments, const syntax::tree* t,
		syntax::node_index command, bool standard_path);

	// `found` says the search has the command's file, or it is a pathname.
	//
	// Whether a command may take the spawn lane: `posix_spawn` with the
	// redirections applied in this process gives the process the fork lane's
	// child would have given at exec, bit for bit. See the definition for the
	// cases that answer no, each of them a thing a forked child does that the
	// spawn attributes cannot, or a thing this process must not do itself.
	[[nodiscard]] bool spawn_lane_fits(bool found, const spawn_context& ctx, const syntax::tree& t,
	                                   syntax::node_index command) const;
	// The two halves about a terminal to hand over (#417).
	[[nodiscard]] bool spawns_with_terminal() const noexcept;
	[[nodiscard]] static bool opens_nothing_but_null(const syntax::tree& t, syntax::node_index command);
	// The half of `spawn_lane_fits` about the command's own redirections: each
	// one is a thing this process may do around a spawn and put back after.
	[[nodiscard]] bool redirections_fit_spawn(const syntax::tree& t,
	                                          syntax::node_index command) const;

	// THE CHILD'S OWN HANDOFF, and the one place in the runtime that is allowed to
	// touch the terminal from a process that is not the shell (#158 decisions 1
	// and 4, #159). Runs IN THE CHILD, after its `setpgid` and before its exec.
	//
	// CHILD-SIDE, not loop-side, and that is fish's pattern and zsh's: the child
	// races nothing, because it touches the tty only after owning it. `Src/exec.c`
	// (`entersubsh`) says why the shell cannot do it any earlier - *"This only
	// works if we are still ignoring SIGTTOU at this point; in this case ignoring
	// the signal has the special effect that the operation is allowed to work"*.
	//
	// SO THE ORDER IS THE WHOLE CONTRACT. `tcsetpgrp` from a background process
	// group is legal only while the SIGTTOU-ignore inherited from
	// `ignore_background_write_signals` still stands; reset the signals first and
	// the child stops itself trying to take the terminal it was given. Handoff,
	// then reset.
	//
	// THE RESET IS UNCONDITIONAL AND IS NOT `drop_interactive_defaults`. That
	// function's #37 rule - an inherited SIG_IGN stands - is exactly wrong for
	// these three: SIGTTOU, SIGTTIN and SIGTSTP are ignored because THIS shell's
	// loop ignored them for its own editing, not because the invoker handed them
	// over, and SIG_IGN is the one disposition that survives execve. Left alone,
	// every command lesh runs is a command that cannot be suspended and whose
	// background tty access silently succeeds - which is the #158 defect: nvim's
	// background `tcsetattr` worked, its read returned EIO instead of stopping,
	// and the terminal's unread query replies came back as a command line.
	//
	// `tty_fd < 0` DOES BOTH NOTHINGS. No terminal to hand over means no
	// self-inflicted ignores to undo either - a non-interactive shell's
	// dispositions are its invoker's, and #37 says they stand.
	//
	// Static because it runs after a fork and must reach nothing but its argument:
	// only `tcsetpgrp`, `getpgrp`, `getppid` and `_exit`, all async-signal-safe.
	//
	// THE HANDOFF ONLY, since #160. It used to also reset SIGTTOU/SIGTTIN/SIGTSTP,
	// and the two halves have different arities: the handoff is ONE PER PROCESS
	// GROUP - a pipeline's leader makes it on behalf of every stage - while the
	// reset is ONE PER PROCESS THAT EXECS. Fused, the leader-only call left stages
	// 2..N exec'ing with all three signals still ignored, so `less` at the end of a
	// pipeline could not be suspended. `reset_job_control_signals` is the other
	// half and `become_command` is where it runs.
	//
	// Splitting them is also what lets a foreground `( )` call this: a subshell
	// wants the terminal but must NOT drop its own SIGTTOU ignore, because it will
	// hand the terminal to commands of its own and take it back afterwards.
	//
	// `shell` is the process that forked this one. When it is no longer the
	// parent it is dead, and the command with it (#454): exits instead. Public
	// for that test.
public:
	static void take_terminal_in_child(int tty_fd, pid_t shell) noexcept;

private:

	// The other half of the old fused call (#158 decision 4): the dispositions this
	// shell's editing loop imposed on itself, dropped before execve carries them
	// into the command. SIG_IGN is the one disposition that survives exec.
	//
	// PER PROCESS THAT EXECS, which is why it lives on the exec path in
	// `become_command` and not beside the handoff at a fork. Every process that
	// becomes a command needs it - a simple command's child and each pipeline stage
	// that execs in place - and every process that goes on running SHELL code must
	// not have it, because it will hand the terminal over and take it back and needs
	// the SIGTTOU ignore to do so. A compound stage and a foreground `( )` are both
	// the second kind, and both are excluded by construction rather than by a test.
	//
	// Same `tty_fd < 0` gate as the handoff, and for the reason #37 gives: with no
	// terminal there were no self-inflicted ignores to undo, and a non-interactive
	// shell's children keep the dispositions their invoker chose.
	static void reset_job_control_signals(int tty_fd) noexcept;

	// THE ONE WAIT (#208, phase 2a of #145). Every `waitpid` this file used to
	// make - seven of them, the two `WUNTRACED` foreground ones included - is this
	// call, and this call is `cooperation::wait_child`.
	//
	// IT IS NOT AN ABSTRACTION OVER THE SYSCALL. The no-op cooperation IS
	// `::waitpid(pid, status, flags)`, so a script, `lesh -c`, a unit test and
	// every forked child reach the identical syscall with the identical arguments
	// through one indirect call; what the seam buys is that an INTERACTIVE host
	// can answer the same question by parking a fiber and letting its event loop
	// keep running, without one line of this file knowing that fibers exist.
	//
	// WHY A FUNCTION AND NOT SEVEN CALLS TO `_state.cooperation().wait_child`: so
	// that "how many places in the runtime can block on a child" has one answer,
	// and `Cooperation*`'s counting double can assert it. The flags stay the call
	// site's - `WUNTRACED` is a property of a wait that Ctrl-Z can reach, and only
	// two of the seven are.
	pid_t reap(pid_t pid, int flags, int* status) noexcept {
		if (_stage_job != nullptr && pid > 0 && (flags & WNOHANG) == 0) [[unlikely]]
			return reap_in_stage({&pid, 1}, flags, status);
		return reap_now(pid, flags, status);
	}
	pid_t reap_now(pid_t pid, int flags, int* status) noexcept {
		for (;;) {
			// A hang-up that came before the wait interrupts nothing.
			const bool leaving = hung_up() && (flags & WNOHANG) == 0;
			const pid_t got =
				_state.cooperation().wait_child(pid, leaving ? flags | WNOHANG : flags, status);
			if (got > 0 || (got == 0 && !leaving)) [[likely]] {
				_children_seen += got > 0 ? 1 : 0;
				if (got > 0 && _state.traps_sigchld()) [[unlikely]]
					note_child_for_trap(*status, flags);
				if (got > 0 && g_pending[SIGINT] != 0 && (flags & WNOHANG) == 0) [[unlikely]]
					note_interrupt_in_wait(*status);
				return got;
			}
			if (hung_up()) {
				note_status_at_end();
				errno = got == 0 ? EINTR : errno;
				return abandon_child(-1, pid, status);
			}
			if (errno != EINTR || !signal_window_open())
				return got;
		}
	}
	std::uint32_t _children_seen = 0;
	// The wait a hang-up ended (#460): the child is told, and is not waited for.
	pid_t abandon_child(pid_t got, pid_t pid, int* status) noexcept;
	// After a capture's reap, under a CHLD trap: the child's SIGCHLD, before the
	// next command boundary looks for it (#445). See await_sigchld.
	void await_reaped_sigchld() const noexcept {
		// Not for one a hang-up left running (abandon_child).
		// zsh's and bash's trap counts what was reaped, not the signals.
		if (_state.traps_sigchld() && !hung_up() &&
		    _state.current_emulation().shell == emulation::sh) [[unlikely]]
			await_sigchld();
	}
	// WHAT A CHLD TRAP HEARS OF (#531). zsh: one job that ended or stopped, and is
	// not the one in the foreground. bash: one child that ended. The signal only says
	// that there may be news. In sh it is the signal, as in dash, and the count is of
	// processes and ends `wait`. Counted since the trap was set.
	[[gnu::cold]] void note_child_for_trap(int status, int flags) noexcept;
	[[gnu::cold]] void note_job_for_trap(const job& one, job_phase was) noexcept;
	std::uint32_t _trap_news = 0;
	bool _trap_waited = false;  // for a program, in the CHLD trap that runs
	bool drop_news_in_trap() noexcept;
	std::uint32_t _wait_began = 0;  // _trap_news then
	bool _held_sigchld = false;     // taken by a `wait` that it does not end
	[[nodiscard]] bool hears_children() const noexcept {
		return _state.traps_sigchld() && _state.layer_depth() == 0 &&
		       !_trap_running[static_cast<size_t>(SIGCHLD)];
	}
	// A CHLD trap in `wait`: whether `wait` goes on.
	enum class wait_news : uint8_t { goes_on, over, ends };
	[[gnu::cold]] wait_news chld_trap_in_wait(pid_t pid, bool blocked);
	// After what `wait` reaped, with its status not yet `$?`.
	[[nodiscard]] bool chld_trap_after_reap();
	[[nodiscard]] bool run_chld_trap_in_wait();
	bool _trap_ended_wait = false;  // whose status is then the wait's
	// EVERY FORK OF THE SHELL is one of these two: see process_room.h for what
	// they do when there is no process to be had, and signals.h for the second.
	[[nodiscard]] pid_t fork_child() noexcept {
		std::ignore = join_stage();
		pid_t pid = fork_shell();
		if (pid == -1) [[unlikely]]
			pid = fork_once_there_is_room(fork_shell);
		if (pid == 0 && _stage_job != nullptr) [[unlikely]]
			leave_stages_in_child();
		return pid;
	}
	[[nodiscard]] pid_t fork_child_for_keys() noexcept {
		std::ignore = join_stage();
		pid_t pid = fork_for_keys();
		if (pid == -1) [[unlikely]]
			pid = fork_once_there_is_room(fork_for_keys);
		if (pid == 0 && _stage_job != nullptr) [[unlikely]]
			leave_stages_in_child();
		return pid;
	}
	[[gnu::noinline]] pid_t fork_once_there_is_room(pid_t (*fork)() noexcept) noexcept;
	[[nodiscard, gnu::noinline]] bool await_process(process_room& room, int& error) noexcept;
	void report_no_process(int error);
	// `wait`'s reap, which a trapped signal interrupts. See the definition.
	pid_t reap_for_wait(pid_t pid, int* status, int& signo);
	[[nodiscard]] int await_exit(pid_t pid);

	// True when this shell has RECEIVED a keyboard interrupt it has not yet acted
	// on, and acting on it means abandoning the command (#52's interactive
	// default, no INT trap). A command substitution asks it before it forks and
	// after it reaps (#237): its child shares the terminal's group with the shell,
	// so a Ctrl-C meant for the child reaches the shell's handler as well.
	[[nodiscard]] bool interrupted_at_the_keyboard() const {
		return _state.signals().pending(SIGINT) && _state.signals().interrupts_command(SIGINT);
	}
	// It ends a script too, whatever the program in the substitution did with it.
	[[gnu::cold, gnu::noinline]] substitution_result interrupted_substitution() noexcept {
		if (_state.signals().interrupt_ends_shell()) {
			note_status_at_end();
			_interrupt_seen = interrupt_seen::died;
		}
		return substitution_result::interrupted;
	}

	// EVERY `setpgid` a fork site makes, child side and parent side alike (#237).
	// A no-op without job control - every script - and inside a command
	// substitution, whose children stay in the group they inherited (#304) - see
	// shell_state::set_forms_process_groups. One function so that a fork site
	// added later cannot form a group by omission.
	void place_in_group(pid_t pid, pid_t group) noexcept {
		if (_state.forms_process_groups())
			(void)setpgid(pid, group);
	}

	// The other half, on the shell thread: takes the terminal back the instant a
	// foreground job's wait returns (#158 decision 2).
	//
	// PER JOB, not per line, and that is the point. The loop reclaims in
	// `resume_after_execution` when the whole line is done, which is the backstop;
	// without this one `nvim .; read x` breaks, because between nvim exiting and
	// the end of the line the shell is not the foreground group and the `read`
	// builtin's stdin read gets EIO rather than the user's typing.
	//
	// Unconditional when there is a terminal, fish #9181's reasoning: a command
	// may have taken the tty whether or not we gave it, so do not ask.
	void reclaim_terminal() noexcept;

	// The third thing a foreground wait owes, and it exists only because of the
	// first two: the SIGINT the shell was excluded from by its own handoff.
	//
	// WHY THERE IS ANYTHING TO DO. Before the handoff the shell WAS the terminal's
	// foreground group, so a keyboard interrupt was delivered to it as well and
	// the ordinary handler-plus-`run_pending_traps` path did whatever the
	// disposition said. Handing the terminal to the child excludes the shell from
	// that group, so the signal now reaches the child alone - #98 decision 2's
	// *"the shell never sees it"* arriving literally - and BOTH of that path's
	// answers silently stop happening.
	//
	// BOTH, and the second one is the one that is easy to miss. A user's INT trap
	// stops firing: dash fires it, zsh fires it, bash does not, and ADR-0001 plus
	// #98 decision 3 - the owner's override adopting zsh's INT-trap visibility and
	// declining bash's silence by name - compose to "fires". And with NO trap set,
	// the rest of the line stops being abandoned: `sleep 5; echo after` prints
	// `after`, which dash, zsh AND bash all refuse to do, and which lesh itself
	// refused to do before the handoff existed. Unanimous, including bash this
	// time, and matching lesh's own prior behaviour - so a synthesis that covered
	// only the trap was under-correcting rather than being careful.
	//
	// SO IT DECIDES ALMOST NOTHING. It records a pending SIGINT and lets the
	// between-commands machinery answer exactly as it answers a real arrival: the
	// trap body, or #52's `interrupts_command` unwind. That is #33's discipline,
	// and a second route would be a second timing to get wrong.
	//
	// THE ONE THING IT DECIDES is what to do in a shell where that machinery will
	// answer NOTHING, which #160 made reachable by giving a foreground `( )` the
	// terminal. A subshell has no interactive default and, absent a trap, no
	// disposition that acts on the flag - so it takes SIGINT's real default action
	// and dies of it, which is both what the kernel would have done and the only
	// thing the waiting parent can tell apart from `exit 130`. A shell that reads
	// commands never reaches that branch: it always has a trap or #52's default.
	//
	// GATED ON THE HANDOFF HAVING HAPPENED - the same `tty_fd` test
	// reclaim_terminal makes, at the same point, and that gate is load bearing
	// rather than tidy. Where the terminal never moved the kernel still delivers
	// to the shell and the normal machinery already answered, so synthesizing
	// there would double-fire interactively and fire at all non-interactively,
	// where dash does not (`trap 'echo x' INT; sh -c 'kill -INT $$'` prints
	// nothing and reports 130 - lesh matches it byte for byte). That is the whole
	// reason the conformance corpus cannot see any of this.
	void note_interrupt_after_handoff(int wait_status);
	[[gnu::cold]] void quit_after_handoff();
	void begin_without_job_control() noexcept;
	// Whether a foreground job of this shell gets the terminal, in a group of
	// its own: the jobs a keyboard_relay is for.
	[[nodiscard]] bool hands_over_terminal() const noexcept {
		return _state.tty_fd() >= 0 && _state.forms_process_groups();
	}

	// EVERYTHING AN EXEC READS FROM THE SHELL, decided before the fork (#288):
	// the envp with the assignment prefix laid over it, the search path, and the
	// command hash table's pathname. Nothing here is built in the child, which
	// is also the shape a spawn with no fork at all needs (#290).
	struct exec_plan {
		char** envp = nullptr;
		std::string_view path;
		const char* remembered = nullptr;
		char* argv0 = nullptr;  // zsh's `ARGV0=name cmd`, else null
		// The state's variable generation the plan was read at, so a child whose
		// redirection operand assigned (`cmd >${x=f}`) knows to read it again.
		uint64_t written = 0;
	};
	// `assignments` are expanded `name=value` entries, as expand_prefix leaves
	// them; they are laid over the environment, not written to the table.
	// `standard_path` is what `command -p` asks for: the search uses the path
	// POSIX guarantees finds the standard utilities rather than $PATH, so
	// `PATH= command -p cat` still runs cat.
	[[nodiscard]] exec_plan plan_exec(const char* name,
	                                  const tl::arena_array<std::string_view>* assignments,
	                                  bool standard_path);
	[[nodiscard]] char* take_argv0(std::span<const std::string_view> prefix,
	                               tl::vector<std::string_view>& kept);
	// Fills `not_lesh_scripts` for the file a plan is about to run (#330).
	void learn_script_verdict(const char* file, char** envp);

	// The spawn lane: `posix_spawn` of the planned command, with the shell's
	// redirections around it and the exec failures reported here, as the
	// child's would have been.
	[[nodiscard]] spawned spawn_without_fork(tl::arena_array<char*>& argv, const spawn_context& ctx,
	                                         const exec_plan& plan, const syntax::tree& t,
	                                         syntax::node_index command);

	// Applies a command's redirections and BECOMES it, with the environment and
	// search `plan` already decided.
	//
	// Split out of `spawn`, which is now this with a fork in front of it, so a
	// pipeline stage - already running in the process forked for it - can exec
	// without forking a second time.
	//
	// `assignments` are ALREADY EXPANDED - see expand_prefix - and are read only
	// to make the plan again when a redirection operand wrote a variable. There is
	// no expander here on purpose: the one that used to be built here had no
	// command runner, so a command substitution in a prefix value expanded to
	// nothing.
	[[noreturn]] void become_command(tl::arena_array<char*>& argv, exec_plan plan,
	                                 const tl::arena_array<std::string_view>* assignments,
	                                 const syntax::tree* t, syntax::node_index command,
	                                 bool standard_path_wanted = false);

	// Runs one SIMPLE-COMMAND pipeline stage, in the process forked for it and
	// after its pipe is on its fds. Returns the status to _exit with, or never
	// returns because the stage became an external command.
	int run_pipeline_stage(const syntax::tree& t, syntax::node_index stage, bool background);

	// Parses and runs `code` with stdout captured. Used by command substitution.
	//
	// Three answers rather than two: see substitution_result, and #57 for what the
	// bool could not say.
	[[nodiscard]] substitution_result capture(std::string_view code,
	                                          tl::arena_array<char>& out);

	// PROCESS SUBSTITUTION (#400): `<(cmd)`, `>(cmd)` and zsh's `=(cmd)`, `whole`
	// as written. Forks the child, keeps the shell's end of its pipe - above 9 and
	// close-on-exec, as zsh keeps it - or the temporary file `=()` filled, and
	// writes the pathname into `path`. See process_sub for what is kept and
	// process_sub_scope for when it goes.
	[[nodiscard]] substitution_result start_process_sub(std::string_view whole, tl::string& path);
	// What a process substitution leaves until its command is over.
	struct process_sub {
		int fd = -1;          // the shell's end, `/dev/fd/N`; -1 once closed
		pid_t pid = 0;        // the child; 0 once reaped
		bool waited = false;  // zsh's `>(...)`: waited for after the command
		bool inherited = false;  // close-on-exec cleared: the command holds it
		tl::string file;      // `=(...)`'s temporary file, removed after
	};
	// Clears close-on-exec on what the command's expansion started from `mark`
	// on, so the command and what it runs hold the fds (#400): an external
	// command, a function body's commands, the commands of a `for` body. Before
	// that, a fork for anything else - a sibling substitution, a `$( )` - does
	// not keep a pipe open its reader is waiting to see closed.
	[[gnu::cold, gnu::noinline]] void inherit_process_subs(size_t mark) noexcept;
	// A function body's commands hold the fds of the call's words: those not
	// yet handed to a command (#400). Reached only from a tree that has one.
	[[gnu::cold, gnu::noinline]] void hand_process_subs_to_body() noexcept;
	// Closes the shell's ends from `mark` on, once the command has them: an
	// external command right after it starts.
	void close_process_sub_fds(size_t mark) noexcept;
	// The command is over: closes, waits for zsh's `>(...)`, removes the
	// `=(...)` files, and reaps the children no one waits for that have ended.
	void finish_process_subs(size_t mark) noexcept;
	// In a child forked while a command's substitutions are being started:
	// closes the ones not yet handed to the command, whose readers or writers
	// must not wait on this process, and forgets them.
	void drop_unhanded_process_subs() noexcept;
	// An external command's redirection to a process substitution - `cmd >
	// >(x)`, `cmd < <(y)` - is started before the fork, so the shell removes
	// an `=(...)` file after the command and reaps the children; the forked
	// child applies the operand as expanded (_started_operands). False when
	// an expansion failed, which has been reported.
	[[nodiscard]] bool start_operand_process_subs(const syntax::tree& t, syntax::node_index command);
	// The same expansions, into _started_operands, for the command that
	// applies its redirections in this process.
	[[gnu::cold, gnu::noinline]] bool expand_operand_process_subs(const syntax::tree& t,
	                                                             syntax::node_index command);
	struct started_operand {
		const syntax::node* redirect = nullptr;
		tl::string text;
	};
	// Where the substitutions not yet handed to a command begin: the current
	// command's, past those an outer command - a function call - holds.
	[[nodiscard]] size_t first_unhanded_process_sub() const noexcept {
		size_t i = _process_subs.size();
		while (i > 0 && !_process_subs[i - 1].inherited)
			--i;
		return i;
	}
	[[nodiscard]] bool process_subs_since(size_t mark) const noexcept {
		return _process_subs.size() != mark;
	}
	// Finishes on the way out whatever the command started past where it began.
	class process_sub_scope {
	public:
		explicit process_sub_scope(tree_walking_executor& owner) noexcept
			: _owner(owner), _mark(owner._process_subs.size()) {}
		~process_sub_scope() {
			if (_owner._process_subs.size() != _mark) [[unlikely]]
				_owner.finish_process_subs(_mark);
		}
		process_sub_scope(const process_sub_scope&) = delete;
		process_sub_scope& operator=(const process_sub_scope&) = delete;
		[[nodiscard]] size_t mark() const noexcept { return _mark; }
		[[nodiscard]] bool any() const noexcept { return _owner._process_subs.size() != _mark; }
	private:
		tree_walking_executor& _owner;
		size_t _mark;
	};
	[[gnu::cold, gnu::noinline]] void undo_stage_redirections(
		tl::arena_array<saved_fd>& displaced);
	// Puts back what a pipeline stage's redirections displaced (#466).
	class stage_redirections {
	public:
		stage_redirections(tree_walking_executor& owner, tl::arena_array<saved_fd>& displaced) noexcept
			: _owner(owner), _displaced(displaced) {}
		~stage_redirections() {
			if (_displaced.size() != 0) [[unlikely]]
				_owner.undo_stage_redirections(_displaced);
		}
		stage_redirections(const stage_redirections&) = delete;
		stage_redirections& operator=(const stage_redirections&) = delete;
	private:
		tree_walking_executor& _owner;
		tl::arena_array<saved_fd>& _displaced;
	};

	// A `$( )` body run WITHOUT the subshell's fork (#291), when the subshell
	// could not have been told apart: one simple command whose expansions leave
	// nothing behind. True when it ran here, `$?` and the substitution count
	// set; false, having done nothing observable, when the body forks.
	[[nodiscard]] bool capture_without_fork(const syntax::tree& inner, tl::arena_array<char>& out);
	// The external command's half: spawned with the capture pipe as its fd 1.
	[[nodiscard]] bool capture_by_spawn(tl::arena_array<char*>& argv,
	                                    const tl::arena_array<std::string_view>& assignments,
	                                    tl::arena_blocks& blocks, const syntax::tree& inner,
	                                    syntax::node_index command, tl::arena_array<char>& out);
	// Reads a capture pipe to its end, into `out`.
	void drain_capture(int fd, tl::arena_array<char>& out);
	// The builtins a `$( )` may run in this process, and the run itself.
	[[nodiscard]] bool builtin_fits_capture(char* const* argv) const;
	void capture_in_process(char** argv, tl::arena_array<char>& out);
	// `$(<file)` (#296): the file named by the lone `<` redirection at
	// `redirect`, read into `out`, or onto fd 1 when `out` is null - the forked
	// child's half. Returns the substitution's status, having reported any error.
	int read_capture_file(const syntax::tree& inner, syntax::node_index redirect,
	                      tl::arena_array<char>* out);
	// A `$( )` body run IN A LAYER of this process (#331 phase 3), its output
	// through output_sink. True when it ran, `$?` and the count set; false,
	// having done nothing, when body_fits_layer refused it and it forks.
	[[nodiscard]] bool capture_in_layer(const syntax::tree& inner, std::string_view code,
	                                    tl::arena_array<char>& out);
	// The static scan that decides it, before anything runs: see the definition.
	[[nodiscard]] bool body_fits_layer(const syntax::tree& t, std::string_view code) const;
	// AN EXTERNAL COMMAND IN A LAYERED BODY, spawned with the capture on its fd
	// 1 (#331 phase 5): its status, or kLaneRefused, having done nothing, when
	// it must fork out of the layer instead.
	int spawn_in_layer(tl::arena_array<char*>& argv,
	                   const tl::arena_array<std::string_view>& assignments,
	                   tl::arena_blocks& blocks, const command_prefix& cmd,
	                   const syntax::tree& t, syntax::node_index n);
	// autocd or a command_not_found_handler in force (#437); `stages` asks for
	// a pipeline stage, which autocd never reaches.
	[[nodiscard]] bool search_runs_shell_code(bool stages) const;
	// Whether a spawn of `name` under `prefix` starts a found command (#437),
	// with the file in `found` when the search path gave one.
	[[nodiscard]] bool search_finds(const char* name,
	                                const tl::arena_array<std::string_view>& prefix,
	                                const char*& found);
	// A name no search found, with zsh's handler defined, in a layered body:
	// the handler's status, or kLaneRefused when it must fork (#437).
	int command_not_found_in_layer(const shell_state::function_definition& handler,
	                               tl::arena_array<char*>& argv,
	                               const tl::arena_array<std::string_view>& assignments,
	                               const command_prefix& cmd, const syntax::tree& t,
	                               syntax::node_index n);
	// A pipeline in a layered body, on the pipeline lane into the sink.
	int pipeline_in_layer(const syntax::tree& t, syntax::node_index n);
	// Ends the layered body as a subshell killed by `signo` ended (#434).
	int end_layer_by_signal(int signo);
	// A `( )` inside a layered `$( )` or `( )`: one layer more, never a fork.
	int run_subshell_in_layer(const syntax::tree& t, syntax::node_index n);
	// A `( )` with no layer open (#331 phase 6): whether it may run in one,
	// and running it there - kLayerRefused, having run nothing, at the cap.
	[[nodiscard]] bool subshell_fits_layer() const noexcept;
	int run_subshell_as_layer(const syntax::tree& t, syntax::node_index n);
	// The next line under set_typed_on_pipe; `typed` holds it when it changed.
	[[gnu::cold]] syntax::tree next_typed(std::string_view source, size_t& at, tl::string& typed,
	                                      script_feed* feed);
	[[nodiscard]] int refuse_line(const syntax::tree& t);
	// Both's body, its last command claimed for a lazy fork's child (#306).
	int run_layered_subshell_body(const syntax::tree& t, syntax::node_index n);
	int run_layered_body(const syntax::tree& t, syntax::node_index body);

	// Adapts this executor to the expander's port. A member rather than a global,
	// so nesting works: `$(a $(b) c)` needs the inner capture to reach the same
	// executor as the outer one.
	class runner_adapter final : public command_runner {
	public:
		explicit runner_adapter(tree_walking_executor& owner) noexcept : _owner(owner) {}
		substitution_result run_and_capture(std::string_view code,
		                                    tl::arena_array<char>& out) override {
			const substitution_result did = _owner.capture(code, out);
			return tl::memory_limit::passed() ? substitution_result::too_large : did;
		}
		bool command_path(std::string_view name, tl::string& out) override {
			return _owner.command_path(name, out);
		}
		substitution_result process_substitution(std::string_view whole,
		                                         tl::string& path) override {
			return _owner.start_process_sub(whole, path);
		}
		glob_reply run_glob_code(std::string_view code, std::string_view name,
		                         std::string_view context,
		                         tl::vector<tl::small_string>& replies) override {
			return _owner.run_glob_code(code, name, context, replies);
		}
	private:
		tree_walking_executor& _owner;
	};

	tl::buffer_pool& _pool;
	shell_state& _state;
	runner_adapter _runner;
	shell_state::hook_runner* _displaced_hook_runner;
	// How many command substitutions this executor has completed. Only the DELTA
	// is ever read: it tells a command with no command name whether it performed a
	// substitution whose status it must adopt (POSIX 2.9.1).
	uint64_t _substitutions = 0;
	// How many commands this executor started on the spawn lane (#290). For the
	// tests that pin which lane a shape takes.
	uint64_t _spawned_without_fork = 0;
	// See captured_in_process.
	uint64_t _captured_in_process = 0;
	// See pipelines_without_fork.
	uint64_t _pipelines_without_fork = 0;
	// Multio writers started by redirections applied with nowhere to restore to
	// - in a forked child, on its way to an exec or an _exit - with the highest
	// fd those redirections named (#353). See finish_orphan_writers.
	static constexpr uint8_t kMaxOrphanWriters = 16;
	struct orphan_writer {
		pid_t pid;
		bool input;  // a feeder, see saved_fd::feeder
	};
	orphan_writer _orphan_writers[kMaxOrphanWriters]{};
	uint8_t _orphan_count = 0;
	int _orphan_highest = 2;
	// In a pipeline stage's child, the stage and which of its fds are the
	// pipeline's pipes - bit 0 for fd 0, bit 1 for fd 1 - since under multios
	// they are targets of the stage's own redirections (#353).
	const syntax::tree* _stage_tree = nullptr;
	syntax::node_index _stage_command = syntax::no_node;
	uint32_t _stage_pipes = 0;
	// What the last stage was when it was no process and no builtin (#511).
	stage_left _stage_left = stage_left::status;
	// The last simple command that came to nothing to run.
	struct {
		const syntax::tree* tree = nullptr;
		syntax::node_index node = syntax::no_node;
	} _ran_nothing;
	// Whether the words build_argv found no command in were `noglob`s: with a
	// redirection they are zsh's error, and not its $NULLCMD.
	bool _noglob_alone = false;
	syntax::node_index _timed_node = syntax::no_node;
	const syntax::tree* _timed_tree = nullptr;
	timed_job* _timed = nullptr;
	// The output of a builtin run by capture_in_process, kept for its capacity.
	tl::string _capture_text;
	// See captured_in_layer.
	uint64_t _captured_in_layer = 0;
	// See forked_out_of_layer.
	uint64_t _forked_out_of_layer = 0;
	// See spawned_in_layer.
	uint64_t _spawned_in_layer = 0;
	// See subshells_layered.
	uint64_t _subshells_layered = 0;
	uint64_t _stages_layered = 0;
	// The layered body's last command was spawned where the forked body would
	// have exec'd it (#438): a SIGINT the shell then has is its own, not one
	// that killed a subshell. Cleared at every layer boundary.
	bool _last_command_spawned = false;
	// A SIGINT pending since a lazily forked child outlived it: sent to this
	// shell, not the group's keyboard interrupt (fork_out_of_layer). Cleared
	// when the shell takes it outside every layer.
	bool _sigint_sent_to_shell = false;
	// How many layered `$( )` bodies are running, innermost last. While one
	// is, nothing in the body may fork: body_fits_layer made sure of it.
	uint32_t _capture_layers = 0;
	// The outermost layered `$( )`'s output, kept for its capacity; a nested
	// one writes into a string of its own.
	tl::string _layer_text;
	// The sinks an fd 1 redirection stood aside, innermost last, each with the
	// copy of fd 1 its restore puts back. See saved_fd::sink.
	struct suspended_sink {
		tl::string* sink;
		int copy;
	};
	tl::vector<suspended_sink> _suspended_sinks;
	// The open layers' entries, innermost last (#331 phase 4).
	tl::vector<layer_entry*> _layer_stack;
	// In the PARENT of a lazy fork, from the fork until the layer's boundary:
	// the body is being abandoned, and the boundary takes this status.
	bool _layer_forked = false;
	int _layer_fork_status = 0;
	// In the CHILD of a lazy fork: the layer whose boundary is its `_exit`.
	const layer_entry* _layer_child = nullptr;
	// And the write end of its parent's lifeline, written once at that `_exit`.
	int _layer_lifeline = -1;
	// Non-zero while a `$( )` runs on the #291 lanes inside a layer: fd 1 is
	// that capture's for the moment, not the layer's, so nothing forks out.
	uint32_t _lazy_off = 0;
	struct pending_capture {
		int fd;
		tl::string* sink;
	};
	tl::vector<pending_capture> _pending_captures;
	// Set by `exit`, so the program loop stops rather than running the next command.
	bool _exit_requested = false;
	// The last abort came from arithmetic (abandons_line).
	bool _arithmetic_abort = false;
	// Set with `_exit_requested` by abort_to_eval: the unwind is zsh's error
	// abort, which an `eval` or a dot script stops, not an `exit`.
	bool _aborting = false;
	// The last dot script ended in such an abort.
	bool _dot_script_aborted = false;
	// Set with `_exit_requested` by the `exit` builtin itself, so an always
	// block can tell an exit from an error (run_try_always).
	bool _exit_called = false;
	bool _in_prompt_command = false;
	bool _skips_exit_trap = false;  // see zsh_expansion_failed
	// The depth of the call a `return` ended last, for run_exit_trap.
	int _returned_depth = -1;
	bool _ran_command = false;
	bool _listed_jobs = false;
	// The status an `exit` or errexit inside a math function (#444) leaves
	// with, or -1. The command whose word made the call fails after it, and
	// that failure must not replace the status nor become an abort an `eval`
	// contains. Read only where `_exit_requested` is already set.
	int _exit_from_math = -1;
	// The argv[0] the external command this simple command runs is exec'd
	// under, or null for its own: zsh's `-` precommand modifier. Set by
	// take_command_prefix, which every simple command passes through.
	char* _argv0_override = nullptr;
	tl::string _argv0_text;
	// See defer_exit_trap. False everywhere but an interactive session.
	bool _defer_exit_trap = false;
	// Set by a `return` that reached the top level - outside any function and any
	// dot script. POSIX leaves that unspecified; dash and zsh both END THE INPUT,
	// so `return; echo x` prints nothing. Only run_input reads it, and it is
	// deliberately NOT `_exit_requested`: that one is `exit`, and folding the two
	// together would make every construct that stops early for an exit stop for a
	// `return` as well.
	bool _input_ended = false;
	// POSIX suppresses `set -e` wherever a status is being TESTED rather than acted
	// on: the condition of if/while/until, every operand of an and-or list but the
	// last, and a pipeline negated with `!`. A depth counter, not a flag, because
	// the suppression covers the whole subtree - a command nested three deep inside
	// an `if` condition must not exit the shell either.
	uint32_t _errexit_suppressed = 0;
	// zsh's errreturn is suppressed only by conditions inside the function
	// running: the count a call was entered with is its floor.
	uint32_t _errreturn_floor = 0;
	// True when the status just returned came from a construct whose LAST command
	// never ran: a short-circuited and-or list, or a `!` pipeline. POSIX exempts
	// those from `set -e`, and the exemption travels outward through brace groups,
	// `if` bodies and loop bodies - `set -e; { false && echo a; }` does not exit -
	// but NOT across a subshell or a function call, which are commands of their own
	// and do exit. Verified against both dash and bash.
	//
	// A BYTE OF TWO BITS: kTested is that exemption; kZerrDone says the ZERR
	// trap already ran for this status (zsh's donetrap), so the brace group, the
	// `if`, the loop or the function call it travels out of does not fail again.
	// That one bit, alone, does cross a function call.
	uint8_t _status_tested = 0;
	// `set -x`'s line for the `[[ ]]` being evaluated: what each operand and
	// operator evaluated said, as zsh traces it (#395). Null when not tracing.
	tl::string* _cond_trace = nullptr;
	// Where `set -x` writes: stderr, or the stderr an `eval` or `.` was handed
	// before its own redirections moved fd 2 (#395).
	int _xtrace_fd = STDERR_FILENO;
	early_redirections* _early = nullptr;
	// The trace on is `functions -T`'s, which a named function's call turns off.
	bool _local_trace = false;
	static constexpr uint8_t kTested = 1;
	static constexpr uint8_t kZerrDone = 2;
	// Set when the expansion of the command being run failed fatally. Cleared at
	// the start of every simple command, so it answers about THIS command and not
	// about one three constructs ago.
	bool _expansion_error = false;
	// The expansion error was nomatch's, whose status is 1 (#338).
	bool _no_match = false;
	// Set by build_argv when the command holds an extended assignment (#283), so
	// the common command pays nothing to ask whether it does.
	bool _saw_extended_assignment = false;
	bool _exit_trap_ran = false;
	// THE LAST COMMAND OF A FORKED CHILD (#306): the node that `( )`, `&`, a
	// forked `$( )` (#289) or a compound pipeline stage will run last, with
	// nothing after it, in the tree it belongs to. Set in the child, read where a
	// simple command would fork or a `( )` would, and zero in the shell that
	// reads commands. See claim_last_command.
	//
	// The tree is held by its SERIAL and not its address (#332): a tree on the
	// stack dies, and the next one built in the same frame - an `eval`'s or a dot
	// script's next command, a function call's - has the same address, so an
	// address could match a command the claim was never made for.
	uint64_t _last_tree = 0;
	syntax::node_index _last_node = syntax::no_node;
	// The claim was made in the shell itself, on the last command of `-c`
	// (#420), and not in a forked child: see shell_has_more_to_do.
	bool _claim_is_shells = false;
	// Set by main for `-c`: see set_last_in_place.
	bool _input_is_the_shell = false;
	bool _prompts_on_pipe = false;
	bool _typed_on_pipe = false;
	void prompt_on_pipe();
	// Set by break, continue and return; consumed by the enclosing loop or
	// function. _flow_level implements `break 2`.
	control_flow _flow = control_flow::normal;
	int _flow_level = 0;
	// How many loops THIS PROCESS is currently inside. `break` and `continue` are
	// defined only inside a loop, and POSIX leaves them unspecified outside one;
	// dash makes them a silent no-op and carries on, which is what lesh follows
	// (ADR-0001: dash is authoritative for the POSIX floor).
	//
	// A counter and not a bool, because it also answers "is this the OUTERMOST
	// loop", which is where `break 2` with one loop around it has to stop rather
	// than leaving an unwind nothing will ever consume.
	//
	// Per PROCESS: a subshell inherits the count, so a `break` inside `(...)` in a
	// loop unwinds out of the subshell rather than doing nothing, and the loop the
	// parent is running is untouched because the parent never sees the flow.
	//
	// A FUNCTION CALL resets it - see try_run_function - and `.` and `eval` do
	// not, which is dash's answer for all three. zsh's (nolocalloops) does not
	// reset it, outside the sh and bash presets: a `break` in a function
	// breaks the caller's loop.
	int _loop_depth = 0;
	// `$_`, the last word of the command before: kept only from the first text
	// that spells it on, so a script that never asks pays one test a command.
	void keep_last_argument(std::string_view source);
	void note_last_argument(const tl::arena_array<char*>& argv);
	bool _keeps_last_argument = false;
	// A function has a special builtin's name, which zsh lets it have.
	bool _special_shadowed = false;
	// Under zsh's localloops, the loops the callers are running, which a
	// `break` in the function sees, and which stop it at the function's end
	// with zsh's warning.
	int _hidden_loops = 0;

	// Guards runaway recursion: shell functions running in this process, compared
	// against FUNCNEST (shell_state::function_nest_limit). A function that calls
	// itself unconditionally would otherwise exhaust the stack rather than
	// reporting anything.
	int _function_depth = 0;
	// How many run_source calls are open: `eval`, `.`, trap bodies and command
	// substitutions. A command substitution is a fork that inherits the count,
	// so recursion through `$(eval ...)` stops too rather than forking on.
	int _source_depth = 0;
	// What the next run_source parses with instead of the shell's aliases.
	const syntax::alias_source* _next_aliases = nullptr;
	// The status an ABANDONED line leaves, while that unwind is in flight. See
	// abandon_line.
	std::optional<int> _abandoned_with;
	// Signals whose trap body is running: a trap does not interrupt itself. See
	// run_pending_traps.
	std::bitset<kMaxSignal> _trap_running;

	// zsh stops near 1,000. Measured per level (2026-12, #485), release / debug:
	// `eval` 1,450 / 12,700 bytes and a dot script that sources itself 1,700 /
	// 13,800, so 500 of either fits an 8 MB stack in both builds. What does not
	// fit, a mix with functions or groups above all, stops at the end of the
	// stack: see out_of_stack. This number is what a script can count on, not
	// what keeps the stack.
	static constexpr int kMaxSourceDepth = 500;
	// See apply_prefix.
	tl::vector<saved_variable> _prefix_saves;

	// `=~`'s compiled patterns, kept for the life of the shell (#320).
	regex_cache _regex_cache;
	// The subject of `=~`, NUL-terminated, where regexec has no REG_STARTEND.
	tl::string _regex_subject;

	// zsh's disowned jobs (`&|`, `&!`): no `wait` reaps them, so each new
	// background job reaps the ones that have finished. Last, so no member
	// a command reads moves.
	tl::vector<pid_t> _disowned;
	// The digits coprocess_target puts in place of `p`.
	char _coprocess_digits[12] = {};
	// Descriptors 10-73 a `{name}>` opened and nothing has closed since:
	// noclobber refuses to overwrite a name holding one.
	uint64_t _variable_fds = 0;
	// Last, so no member a command reads moves: read only once a command has
	// failed or a call has returned with an EXIT trap of its own.
	// The function depth errexit fired at: of the EXIT traps calls set, only
	// that call's runs on the way out, as in zsh.
	int _errexit_depth = -1;
	// The ZERR trap's body is running, and does not run again for its own
	// failures (_trap_running's, for the one condition that is not a signal).
	bool _zerr_running = false;
	// Not from its own body; zsh's from no trap's.
	[[nodiscard]] bool zerr_trap_blocked() const noexcept {
		return _zerr_running || (_state.like_zsh() && _state.trap_entry_status().has_value());
	}
	// The DEBUG trap's body is running (#428): it never runs for its own
	// commands. And bash's pipeline or `&` that ran it in the parent for the
	// commands it starts, which do not run it again.
	bool _debug_running = false;
	uint32_t _debug_quiet = 0;
	// bash's DEBUG traps the calls running now took aside, innermost last.
	tl::vector<signal_state::hidden_trap> _hidden_traps;
	bool _return_running = false;
	// bash's $BASH_COMMAND in the EXIT trap: the shell's last command.
	tl::string _exit_command;
	// The process substitutions the commands being run have started (#400),
	// innermost last. Last, so no member a command reads moves.
	tl::vector<process_sub> _process_subs;
	// bash's `$!` after a process substitution: the last one's pid, left
	// unreaped so `wait $!` can still have its status.
	pid_t _process_sub_bang = 0;
	// The operands start_operand_process_subs expanded, for the child's
	// apply_redirection; emptied once the command has started.
	tl::vector<started_operand> _started_operands;
	// The descriptors `exec` displaced inside the open layers, innermost last
	// (#331 phase 2): put back at each layer's boundary, not at the command's.
	// Last, so no member a command reads moves.
	tl::vector<saved_fd> _layer_fds;
	// Who open_target opens for: the shell itself, or a command that in other
	// shells opens in a process of its own - in a subshell's, for a `$( )` or a
	// pipeline. And the signal that ended an open for a command.
	enum class opener : uint8_t { shell, command, subshell };
	opener _opens_for = opener::shell;
	int _open_ended_by = 0;
	// bash's `break` or `continue` in a trap that ran during a `read` or a
	// `select`: carried out when that is over.
	control_flow _held_flow = control_flow::normal;
	int _held_level = 0;
	int _trap_returned = 0;  // the status of the last trap that ended with `return`
	// The N of the last TRAPxxx when it said `return N`: not 0 is an interrupt. A
	// body whose last command fails is none.
	int _trap_interrupts = 0;
	// The status of the `read` a trap runs in, when one that interrupts ends it; -1
	// for none.
	int _status_of_read = -1;
	int _interrupter = 0;  // see interrupter()
	// What the last `$( )` parsed its body into, kept for the next one: 32 KB
	// taken and given back each time was 6% of `$(:)`, and more whenever malloc
	// had no other block of that size.
	tl::unique<tl::buffer_pool> _body_pool;
	// Descriptors 10-73 that are the shell's own copies of redirected ones.
	uint64_t _saved_copies = 0;
	void note_copy(int copy) noexcept {
		if (copy < 74) [[likely]]
			_saved_copies |= uint64_t{1} << (copy - 10);
	}
	void close_copy(int copy) noexcept {
		if (copy < 74) [[likely]]
			_saved_copies &= ~(uint64_t{1} << (copy - 10));
		::close(copy);
	}
	// The jobs (#275): null until the first `&` or the first stop. And the
	// shell's above, which a subshell's `jobs` may list.
	tl::unique<job_table> _jobs;
	job_table* _outer_jobs = nullptr;
	// The command of the shell's input being run, for a stop inside it.
	const syntax::tree* _line_tree = nullptr;
	stage_job* _stage_job = nullptr;
	bool _stage_terminal_taken = false;  // by the shell, for a read of its own
	bool _stage_stop_owed = false;       // a Ctrl-Z that came where nothing can stop
	bool _stage_look_owed = false;       // news a wait has seen, for the next boundary
	int _stage_key = 0;                  // what ended or stopped one before the child joined
	// The reader a Ctrl-Z may make a job, and the job once it has (#484).
	struct {
		stoppable_reader offer;
		const syntax::tree* tree = nullptr;
		syntax::node_index node{};
		const char* name = nullptr;
		pid_t pid = -1;
		int wait_status = 0;
	} _reader;
	// How many hooks and calls from Lua are on the stack: what they run is no
	// job of the line's, and its frames must not go on in a second process.
	uint32_t _callback_depth = 0;
	class callback_scope {
	public:
		explicit callback_scope(tree_walking_executor& ex) noexcept : _ex(ex) { ++_ex._callback_depth; }
		~callback_scope() { --_ex._callback_depth; }
		callback_scope(const callback_scope&) = delete;
		callback_scope& operator=(const callback_scope&) = delete;

	private:
		tree_walking_executor& _ex;
	};
	bool _disowns_job = false;  // `a | b &|`, while it starts
	bool _holds_rest = false;  // this process is a job's rest: see hold_rest
	// The source depth whose text does not stop an abort: a completion function's
	// error ends the line `compgen` is on, where an `eval`'s ends the `eval`.
	int _abort_passes = -1;
	tl::vector<uint32_t> _outer_quiet;  // hide_call_traps's, of _debug_quiet
	tl::string* _case_trace = nullptr;  // `case a`, while its patterns are traced
};

} // namespace lesh::runtime
