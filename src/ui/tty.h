#pragma once

// The terminal, and the only file that touches it (#98, #129).
//
// THE HOST'S, AND IN `src/ui/` SINCE #168. A device is not something the editor
// has an opinion about: leshper consumes events and emits a render buffer, and
// the syscalls that turn one into the other live here, beside the loop that
// makes them.
//
// #98's principle in one sentence: ALL tty interaction goes through the event
// loop - `tcsetpgrp`, mode changes, winsize queries, the redraw itself - and a
// tty syscall anywhere else is a defect. This file is where the loop keeps
// those syscalls, so that "anywhere else" is checkable by grep: `tcsetattr`,
// `tcsetpgrp`, `tcgetpgrp` and `TIOCGWINSZ` appear in tty.cpp and nowhere else
// in the tree above the runtime.
//
// `read -s` is the one exception (#467): it turns ECHO off for the line it reads
// and puts it back before it returns, while a command holds the terminal.
//
// THE RULE'S SCOPE, clarified by #158 decision 1 and landed by #159: *outside
// the loop, IN THE SHELL PROCESS*, is a defect. There is one sanctioned seam
// outside it, and it is a seam rather than a second owner because both halves
// of it are pinned to a single moment.
//
//   THE FORKED CHILD, between fork and exec, hands ITSELF the terminal -
//   `tcsetpgrp(saved_tty, getpgrp())` after its own `setpgid`, then SIGTTOU,
//   SIGTTIN and SIGTSTP back to SIG_DFL. That process is no longer the shell,
//   it is microseconds from being a different program, and the handoff is only
//   legal there: it works because the SIGTTOU-ignore it inherited still stands,
//   and it races nothing because it touches the tty only after owning it. This
//   is zsh's `entersubsh` and fish's pattern, not lesh's invention. It lives in
//   `tree_walking_executor::take_terminal_in_child`.
//
//   THE RUNTIME'S POST-WAIT RECLAIM is part of the same seam. The terminal has
//   to come back the instant a foreground job's wait returns, not at the end of
//   the line, or `nvim .; read x` reads a terminal it is background on. The
//   loop's unconditional reclaim in `resume_after_execution` stays as the
//   backstop; it is not the only one. `tree_walking_executor::reclaim_terminal`.
//
// What the rule still forbids, and what the grep is still for: a mode change, a
// winsize query or a `tcsetpgrp` in the SHELL process anywhere but here and
// those two named functions. leshper itself is unchanged by all of this - it
// consumes events and emits a render buffer, and never an ioctl.
//
// SEPARATE FROM loop.cpp on purpose. The loop is a poll and a dispatch; this is
// a set of rules about a device, and eleven of the fifteen fish pitfalls
// researched for #128 live in it. Keeping them together means the rules can be
// read - and tested - without a poll loop or a pty around them, and it means
// the loop's file stays about topics.
//
// EVERY FUNCTION HERE TAKES AN FD. Nothing opens `/dev/tty`, nothing assumes
// STDIN_FILENO, nothing consults `isatty` to decide whether it is allowed to
// run. That is the test contract #129 asks for: the unit tests drive all of
// this over `openpty` pairs and pipes, never over the process's own terminal,
// so a test that gets the modes wrong cannot leave the developer's shell in
// raw mode.
//
// THE FIVE RULES, each with its citation:
//
//   RAW MODE ON READ ENTRY, and the modes a child left are kept. fish's
//   `term_steal` copies the current modes first - so a child's `stty` persists
//   into the next child - and only then forces `~ICANON ~ECHO` for the shell
//   itself. `enter_raw` does the same. ISIG stays ON: Ctrl-C must reach the
//   process as SIGINT so that #98's rebindable `cancel-line` runs off a signal
//   event rather than off a byte the driver would have eaten anyway. VSUSP and
//   VQUIT are off (#483): the driver flushes unread input with them. IEXTEN
//   goes OFF with ICANON and ECHO (#140 decision 1): the BSD driver's extended
//   `c_cc` entries - VDSUSP, VDISCARD, VLNEXT, VWERASE, VREPRINT - would
//   otherwise swallow Ctrl-Y, Ctrl-O, Ctrl-V, Ctrl-W and Ctrl-R before the
//   decoder saw them, so which keys are bindable would be a fact about the
//   platform rather than about the keymap. It rides the ordinary restore.
//
//   NEVER RE-ENABLE ECHO AROUND AN ACTION'S SHELL CODE (fish #7770). There is
//   no "donate" call in this header at all, which is the enforcement: an
//   action's shell code runs with the shell's own modes, and the only thing
//   that restores cooked modes is `leave_raw`, which the loop calls when it is
//   handing the terminal to a foreground command and not otherwise.
//
//   RECLAIM THE FOREGROUND GROUP ON EVERY READ ENTRY (fish #9181). "A command
//   we ran when job control was disabled nevertheless stole the tty from us ...
//   So just unconditionally reclaim the tty." `reclaim` is that call, and the
//   loop makes it every time it starts reading.
//
//   `tcgetpgrp` BEFORE EVERY `tcsetpgrp`, with a per-errno policy. See
//   `set_foreground_pgrp` below; the four errnos and what each means are fish's
//   `tty_transfer_t::try_transfer`, verified against 3.7.1.
//
//   SIGTTOU IGNORED FIRST, AND RESTORE AT EXIT ONLY IF THE TTY IS STILL OURS.
//   Both halves are required and neither is sufficient: without the ignore, the
//   restoring `tcsetattr` from a background process group stops us and we hang
//   on exit instead of exiting; without the ownership check we steal the
//   terminal from whoever legitimately has it (fish #7060).
//
// ALLOCATION: none. Every function here works out of its arguments and a
// file-scope POD; there is no container in this file, which is what lets the
// exit path be a `write(2)` and two ioctls from a signal handler.

#include "leshper/synchronized_output.h"
#include "ui/terminal_modes.h"

#include <cstdint>
#include <string_view>
#include <termios.h>
#include <sys/types.h>

namespace lesh::ui {

// Whether `fd` is `/dev/tty` itself and not the device behind it.
[[nodiscard]] bool is_dev_tty(int fd) noexcept;

// Puts the process's terminal, opened by its own name, in the place of `fd`, which is
// `/dev/tty`. Nothing for any other `fd`, or without a terminal; macOS only.
void reopen_as_real_terminal(int fd) noexcept;

// What a `tcsetpgrp` attempt meant. fish's four cases, plus the two errnos that
// are about the descriptor rather than about the group.
//
// A value rather than a bool because every one of these has a different correct
// response and three of them are not errors: `no_tty` is an editor on a pipe,
// `not_ours` is a shell that has been backgrounded and must NOT grab the
// terminal back, and `group_gone` is the ordinary race where the process we
// were handing to has already exited.
enum class tty_transfer : std::uint8_t {
	// The terminal's foreground group is now the one asked for.
	ok,
	// There is no controlling terminal on this descriptor (ENOTTY). Job control
	// without a tty - fish #6573 - and not a failure: the editor runs, it just
	// has nobody to hand to.
	no_tty,
	// Somebody else owns the terminal and it is not our place to take it. fish
	// backgrounded; taking it would be the theft #7060 describes.
	not_ours,
	// The process group has gone (EINVAL on macOS, or EPERM that outlived the
	// group). The child exited before we could hand over, which is a race we
	// lose harmlessly.
	group_gone,
	// EBADF from `tcgetpgrp`: the descriptor is closed. glibc #3644's shape.
	stdin_closed,
	// Anything else. Reported rather than retried.
	failed,
};

// The terminal's size, as the loop reports it in a `resize_event`.
struct terminal_size {
	std::uint16_t columns = 0;
	std::uint16_t rows = 0;

	friend constexpr bool operator==(terminal_size, terminal_size) noexcept = default;
};

// What a terminal that will not say its size is assumed to be.
//
// 80x24 is the VT100's, which is what every other shell falls back to and what
// every terminal at least is. #128's trap 12: `termsize.cpp` treats a zero in
// either axis as "no answer" rather than as a zero-width screen, because a
// zero-width layout is not a picture, it is a division by zero.
inline constexpr terminal_size kFallbackTerminalSize{80, 24};

// TIOCGWINSZ, with the zero rule applied.
//
// THE COUNTER IS READ BEFORE THIS CALL, not inside it. fish's `termsize.cpp`:
// "Critical read of signal-owned variable. This must happen before the
// TIOCGWINSZ ioctl" - a resize arriving between the read and the ioctl then
// leaves the counter ahead, so the next turn re-queries, where the other order
// would swallow it. This function cannot enforce that; the loop does, and the
// test that proves it is `LeshperLoopResizeIsNotLostBetweenCounterAndIoctl`.
[[nodiscard]] terminal_size query_terminal_size(int fd) noexcept;

// SIG_IGN for SIGTTOU and SIGTTIN, which must be in force BEFORE anything here
// changes modes or the foreground group.
//
// fish's own note on the consequence, quoted because it is a real cost and not
// a free win: "fish ignores SIGTTOU which means that it has the power to
// reassign the tty even if it doesn't own it. This means that other processes
// may get SIGTTOU and become zombies." We take the same trade for the same
// reason - a shell that stops itself while restoring the terminal hangs, and a
// hang is worse than a lost race.
//
// Idempotent. Answers false only if `sigaction` itself failed.
bool ignore_background_write_signals() noexcept;

// `tcsetpgrp(fd, pgid)`, with `tcgetpgrp` asked first and the per-errno policy
// applied (fish `proc.cpp: tty_transfer_t::try_transfer`, 3.7.1).
//
// The four cases, in the order they are checked:
//
//   NO TTY. `tcgetpgrp` says ENOTTY - there is nothing to transfer.
//   ALREADY THEIRS. The owner is already `pgid`: the child won the race
//     between its own `tcsetpgrp` and ours, which is the outcome the
//     both-sides-set-it design wants and not a failure.
//   NOT OURS. Somebody who is neither us nor `pgid` owns it, and we are not
//     `pgid` ourselves: we have been backgrounded. Refuse.
//   OURS. Transfer.
//
// And the errnos, each with its published cause:
//
//   EPERM   a caching race (fish saw it under WSL). Retried while the target
//           group is still alive, bounded - fish retries "while
//           `waitpid(-pgid, WNOHANG) != -1`"; we never hand to a child (the
//           child claims the terminal itself, ADR-0009), so the liveness test
//           is `kill(-pgid, 0)` and the bound keeps a dead group from spinning.
//   EINVAL  macOS's way of saying the group is gone.
//   ENOTTY  job control without a controlling terminal (fish #6573).
//   EBADF   the descriptor is closed (glibc #3644); the caller redirects.
//   EINTR   retried, always.
tty_transfer set_foreground_pgrp(int fd, pid_t pgid) noexcept;

// --- Interactive startup (#243): bash's `initialize_job_control`, zsh's
// `acquire_pgrp`. Once per session, before the rc file and before anything
// else that touches the terminal.

// Waits until this process's group is the terminal's foreground group.
//
// A shell started as a background job of another shell (`lesh &`) must not
// read, write or take the terminal from the job that has it. bash and zsh both
// stop themselves until somebody runs `fg`: `kill(0, SIGTTIN)` with SIGTTIN at
// its default for the call, repeated until `tcgetpgrp` names their group. zsh
// stops on SIGTTOU from its own `tcsetpgrp` and prints "can't set tty pgrp:
// interrupt" on the way out; bash's quiet SIGTTIN is the shape taken here.
//
// BOUNDED. An ORPHANED process group never stops - the kernel discards SIGTTIN
// for it - so the loop gives up after zsh's hundred tries and answers false, and
// the caller goes on without the terminal, as zsh does with MONITOR off. True
// when the group is in the foreground, or when there is no terminal to ask.
bool wait_for_foreground(int fd) noexcept;

// Puts this process in a process group of its own and gives it the terminal,
// when it is not already a group leader: `setpgid(0, 0)` and `tcsetpgrp`, as
// zsh and bash do at interactive startup. Answers the group to give the
// terminal back to at exit - the one that was in the foreground before - or 0
// when there is nothing to give back (already a leader, or no terminal).
//
// SIGTTOU must already be ignored: the `tcsetpgrp` is made from a group that
// is, for that one call, in the background.
[[nodiscard]] pid_t take_own_process_group(int fd) noexcept;

// The other half, at exit: the terminal and the process to `original`, as
// bash's `end_job_control` and zsh's `release_pgrp` do. A no-op for 0.
void give_back_process_group(int fd, pid_t original) noexcept;

// True when this process's group is the terminal's foreground group.
//
// The predicate behind "restore at exit only if we still own the tty" and
// behind the loop's refusal to write to a terminal it has been backgrounded
// off. False when there is no tty at all, which is the right answer for both
// callers.
[[nodiscard]] bool owns_terminal(int fd) noexcept;

// `write(2)` until it is all out, EINTR and short writes handled.
//
// Here rather than in loop.cpp because it is the last hop of every byte the
// blitter produced and #98 says that hop belongs to the terminal layer.
// Answers false when the descriptor gave a real error - EPIPE on a terminal
// that has gone away, which the loop treats the way it treats EOF on input.
bool write_all(int fd, std::string_view bytes) noexcept;

// ---------------------------------------------------------------------------
// The modes.
// ---------------------------------------------------------------------------

// One terminal's modes, owned for the life of an editing session.
//
// NOT AN OWNER OF THE DESCRIPTOR. It is handed one and never closes it: the fd
// belongs to whoever opened it (the process, for STDIN_FILENO; the test, for an
// `openpty` pair), and an RAII type that closed the process's stdin on the way
// out would be a surprise nobody asked for.
//
// The destructor DOES restore the modes, because the alternative - a thrown
// exception or an early return leaving the developer's terminal in raw mode -
// is the failure everyone who has written this code has shipped once.
class terminal {
public:
	explicit terminal(int fd) noexcept : _fd(fd) {}
	~terminal();

	terminal(const terminal&) = delete;
	terminal& operator=(const terminal&) = delete;

	[[nodiscard]] int fd() const noexcept { return _fd; }
	[[nodiscard]] bool raw() const noexcept { return _raw; }

	// True when the descriptor is a terminal at all. An editor driven over a
	// pipe - which is what most of the loop's tests do - answers false here and
	// every mode call below becomes a no-op that answers true, so the loop needs
	// no `if (is_tty)` of its own.
	[[nodiscard]] bool is_terminal() const noexcept;

	// Saves the modes as they are and installs the shell's: `~ICANON ~ECHO
	// ~IEXTEN`, VMIN 0, VTIME 0, ISIG kept, VSUSP and VQUIT off.
	//
	// THE MODES A CHILD LEFT ARE KEPT (fish's `term_copy_modes`). What is read
	// here is whatever the last foreground command left behind, so a `stty -a`
	// change a user made in one command is still there for the next one; only
	// the bits the editor needs are forced. The very first call also
	// records the ORIGINAL modes, which are what `leave_raw` and the exit path
	// put back, so a session's worth of children cannot ratchet the terminal
	// somewhere the shell never restores from.
	//
	// Idempotent: entering raw twice re-asserts the modes, which is exactly what
	// the read-entry rule wants after a command has run.
	bool enter_raw() noexcept;

	// Puts the original modes back, plus `ICANON|ECHO|OPOST|ONLCR` forced on -
	// what a foreground command expects to find. fish's `term_donate`, and the
	// only cooked-mode call in leshper.
	//
	// `tcsetattr` retried on EINTR. Any other failure - EIO is what a terminal
	// gives after SIGHUP - answers false; fish redirects at that point and so does
	// the caller here, by treating false as "the terminal is gone".
	//
	// For a command, ICANON may stay off (`line_editing_withheld`); never at the
	// shell's end, where nobody would put it back.
	bool leave_raw(bool for_command = false) noexcept;
	// The modes `leave_raw` gives a command: what a job that stopped is replaced
	// with (#275). `c_cflag` is 0 until the first one.
	[[nodiscard]] struct termios& command_modes() noexcept { return _for_commands; }

	// How many bytes a read would get now (`FIONREAD`), or -1 when the kernel
	// will not say. Asked of a raw terminal only: see `line_editing_withheld`.
	[[nodiscard]] int queued_input() const noexcept;

	// macOS SPOILS TYPED-AHEAD INPUT WHEN ICANON GOES ON (#500). The queue is a
	// ring of 1,024 bytes. After the switch the kernel types it in again, at the
	// next input or at a FIONREAD, writing from the ring's start into the ring it
	// still reads from: once it has wrapped, unread bytes are overwritten, and a
	// later line runs with pieces of others in it. zsh and bash have that too.
	//
	// WHAT ARRIVES AFTER THE LAST LOOK COUNTS TOO: one write can fill the ring
	// between a FIONREAD and the switch. So ICANON goes on over an empty queue,
	// whose ring starts afresh, or over one of at most 256 bytes since it was
	// last empty to which 10 ms have added nothing: what a person types ahead.
	// Anything else keeps ICANON off for the command, and it comes back with the
	// first line that finds the queue empty. What is left is a writer that pauses
	// for more than those 10 ms and then sends 768 bytes within the few
	// microseconds between look and switch.
	//
	// THE PRICE, without ICANON only: a command that reads the terminal gets no
	// line editing from it, and Ctrl-D is not the end of input - `cat` does not
	// end on it, Ctrl-C ends it. Everything else is as always.
	//
	// The shell counts what it read (`note_read`). What a command read it cannot
	// count, only see that it did: a terminal's access time moves with a read and
	// with nothing else. From then on, until the queue is empty, it counts as
	// wrapped. Linux keeps the bytes in place and marks them as a line.
	void note_read(std::size_t bytes) noexcept;
	// Whether the terminal the command has is without ICANON for that.
	[[nodiscard]] bool line_editing_withheld() const noexcept {
		return _for_commands.c_cflag != 0 && (_for_commands.c_lflag & ICANON) == 0;
	}

	// The byte that suspends a command on this terminal - the user's own
	// `stty susp` - or -1 when none does.
	[[nodiscard]] int suspend_key() const noexcept;
	// The same for `stty quit`.
	[[nodiscard]] int quit_key() const noexcept;

	// `tcsetpgrp(fd, getpgrp())` through `set_foreground_pgrp`, and `take_back`
	// when another group has it. The read-entry reclaim of fish #9181.
	tty_transfer reclaim() noexcept;

	// THE TERMINAL TAKEN FROM A SHELL THAT HAD IT (#454). A process of this
	// session can make itself the foreground group at any time - a command whose
	// subshell a Ctrl-C has already killed, a background job - and the shell's
	// next read is then EIO, since it ignores SIGTTIN. Takes it back as zsh's
	// `getbyte` does. `ok` when the terminal is this group's afterwards.
	//
	// NOT FROM ITS OWNER: `not_ours` for a shell that never had the terminal
	// (`lesh &` in an orphaned group), and one that a shell above put in the
	// background (`kill -STOP`, then `bg`) stops until `fg`, as at startup.
	// `failed` when there is no terminal any more: the caller's hangup.
	tty_transfer take_back() noexcept;

	[[nodiscard]] terminal_size size() const noexcept { return query_terminal_size(_fd); }

	// Arms the process-wide exit restore with this terminal's original modes.
	//
	// Called once the originals are known - that is, after the first
	// `enter_raw` - because an exit path that restored modes nobody saved would
	// write whatever was in the uninitialised struct to the user's terminal.
	void arm_exit_restore() const noexcept;

	// THE MODES (#410). Every mode the editor turns on is one of `mode_stack`'s
	// (terminal_modes.h): `enter_raw` writes the wanted ones, `leave_raw` and
	// the exit restore write their resets, and nothing else in the tree writes
	// a set sequence. Bracketed paste is wanted from the start (#97's floor);
	// the kitty flags once the terminal says it speaks them.
	//
	// `set_mode` is how a later feature (focus, mouse, 2027) turns its mode on
	// or off: written at once while the editor owns the terminal, otherwise at
	// the next `enter_raw`. Answers false only when the write failed.
	bool set_mode(terminal_mode mode, bool on) noexcept;
	[[nodiscard]] const mode_stack& modes() const noexcept { return _modes; }
	// The loop wrote a DECSCUSR into a frame (#405): its reset rides the
	// stack's restore. 0 is the loop having written the reset itself.
	void cursor_shape_written(std::uint8_t shape) noexcept;

	// THE KITTY KEYBOARD PROTOCOL (#278), a terminal mode like bracketed paste:
	// on while the editor owns the terminal, off whenever anything else may read
	// it - and only ever on a terminal that SAID it speaks it.
	//
	// THE PROBE (#410) asks, once, never waited for here. The next `enter_raw`
	// after `request_keyboard_query` writes `kStartupProbe` - AFTER the raw
	// modes are in, so the answers cannot be echoed by a cooked line
	// discipline, and BEFORE the modes go on, so the prompt still follows the
	// paste toggle directly on the wire. The answers arrive as input, the
	// decoder notes them (`terminal_report`), and the loop hands them here and
	// to `terminal_caps`. A `CSI ? flags u` is support, and pushes at once if
	// the editor is reading; a DA1 answer with none before it is a terminal that
	// does not - terminals answer in the order asked. A terminal that answers
	// neither stays `unknown`, which behaves exactly as `legacy` does.
	enum class keyboard_protocol : std::uint8_t { unknown, legacy, kitty };

	// Asks for the probe at the next `enter_raw`. True the first time, on a
	// terminal - which is to say, when that `enter_raw` will write it.
	bool request_keyboard_query() noexcept;
	// Whether that write asks the protocol layer's questions (#410): XTVERSION,
	// DA2 and the DECRQMs. Off, `kKeyboardProbe` alone. Read when it is written.
	void set_capability_probe(bool on) noexcept { _capability_probe = on; }
	// The decoder saw the `CSI ? flags u` answer.
	void keyboard_flags_reported() noexcept;
	// The decoder saw the DA1 answer: the query is settled either way.
	void primary_attributes_reported() noexcept;

	// THE PALETTE QUERY (#381 follow-up): OSC 4 for the sixteen slots, once a
	// session, when the theme derives from one. Before the first `enter_raw`
	// it rides the startup write; after it, the next `enter_raw` writes it with
	// a DA1 of its own. True when that write is now owed.
	bool request_palette_query() noexcept;
	// THE COLOURS AGAIN (#409), on a light/dark switch: OSC 10 and 11, the
	// palette when it was asked before, and a DA1 to close the window -
	// written now, in one write, while the editor holds the terminal raw.
	// False when nothing was written.
	bool requery_colors() noexcept;
	// The startup batch and every later palette write, counted: the tests'
	// proof that the query is one write a session.
	[[nodiscard]] unsigned query_writes() const noexcept { return _query_writes; }

	// What the terminal reported - #259's bind-time question.
	[[nodiscard]] keyboard_protocol keyboard() const noexcept { return _keyboard; }
	// Asked and not yet settled by the DA1 sentinel.
	[[nodiscard]] bool keyboard_query_outstanding() const noexcept {
		return _keyboard_queried && !_keyboard_settled;
	}
	// AN ENTER WAS READ (#500): the flags go off at once, ahead of the hooks,
	// the parse and the history, so that a Ctrl-C typed behind it is a signal
	// again as soon as the terminal has heard. On again when the line goes on.
	void pause_keyboard() noexcept;
	void resume_keyboard() noexcept;
	// The flags are on the terminal's stack right now.
	[[nodiscard]] bool keyboard_pushed() const noexcept {
		return _modes.on(terminal_mode::kitty_keyboard);
	}

	// SYNCHRONIZED OUTPUT (#411), the one flag every frame is bracketed by. The
	// startup batch asks DECRQM `CSI ? 2026 $ p` ahead of the kitty query, so
	// DA1 still closes the batch; the DECRPM answer lands here through the
	// loop. Believed only once the batch went out - only a terminal is asked -
	// so bytes typed into a pipe cannot turn it on, and it stays off until a
	// terminal says 1 or 2.
	//
	// NEVER LEFT ON. Every frame carries its own end marker, and while the
	// flag is up `leave_raw` and the exit restore send one more in the write
	// they already make, so a frame cut short by a failed write cannot hand a
	// command, an `exec` or a dying shell's parent a frozen screen.
	void synchronized_output_reported(bool supported) noexcept;
	// The answer without the asking: a test's or the bench's terminal that
	// said yes over a pipe. The shell never calls it.
	void assume_synchronized_output(bool supported) noexcept {
		_modes.set_synchronized(supported);
		publish_restore();
	}
	[[nodiscard]] const leshper::synchronized_output& synchronized() const noexcept {
		return _modes.synchronized();
	}

private:
	bool apply(const struct termios& modes) noexcept;
	bool write_modes(const mode_bytes& bytes) noexcept;
	void count_queue(bool was_raw) noexcept;
	[[nodiscard]] bool queue_may_wrap() noexcept;
	// The stack's restore, copied to the exit path's POD after every change.
	void publish_restore() const noexcept;

	int _fd = -1;
	// This group has been the terminal's foreground group (`take_back`).
	bool _held = false;
	bool _raw = false;
	bool _saved = false;
	keyboard_protocol _keyboard = keyboard_protocol::unknown;
	bool _keyboard_query_wanted = false;
	bool _capability_probe = true;
	bool _keyboard_queried = false;
	bool _keyboard_settled = false;
	bool _palette_wanted = false;
	bool _palette_queried = false;
	unsigned _query_writes = 0;
	mode_stack _modes = [] {
		mode_stack floor;
		(void)floor.set(terminal_mode::bracketed_paste, true);
		return floor;
	}();
	// The modes at the first `enter_raw`: what the world gets back.
	struct termios _original{};
	struct termios _for_commands{};
	bool _keyboard_paused = false;
	// Nothing was queued when the terminal was last made raw.
	bool _queue_was_empty = true;
#if defined(__APPLE__)
	// Bytes read since the queue was last empty; `kUncounted` when a command, or
	// whoever had the terminal before the shell, may have read some.
	static constexpr std::size_t kUncounted = std::size_t{1} << 30;
	std::size_t _read_since_empty = kUncounted;
	struct timespec _access_at_leave {};
#endif
};

// ---------------------------------------------------------------------------
// The exit path (#98 decision 5).
// ---------------------------------------------------------------------------

// ONE registered async-signal-safe restore, called from every exit path:
// normal exit, the assert-and-die path, a fatal-signal handler, and before
// every command.
//
// Async-signal-safe means what it says: one `tcgetpgrp`, one `tcsetattr` and
// one `write(2)` of the mode stack's restore (#410) - the bytes `leave_raw`
// would write at that instant, copied into a file-scope POD after every mode
// change - and no allocation, no stdio, no lock. Nothing is written for the
// modes when the editor did not own the terminal: a command was running, and
// it had them all back already.
//
// Restores ONLY IF WE STILL OWN THE TTY (fish's `restore_term_mode`:
// `if (getpgrp() == tcgetpgrp(STDIN_FILENO))`). Two things go wrong without the
// check - we steal the terminal from whoever has it (#7060), and the
// `tcsetattr` from a background group would stop us if SIGTTOU were not already
// ignored, so `ignore_background_write_signals` is a precondition and is called
// by `arm_exit_restore`.
//
// A no-op when nothing has been armed, which is the state of every process that
// never started an interactive read.
void restore_terminal_for_exit() noexcept;

// Forgets the armed terminal, so a later exit does not write escape bytes to a
// descriptor that now means something else. Only the tests call it today: the
// shell keeps the restore armed until the process ends.
void disarm_exit_restore() noexcept;

// The fatal-signal half of #98 decision 5: SIGSEGV, SIGBUS, SIGILL, SIGFPE and
// SIGABRT restore the terminal, then reset to SIG_DFL and re-raise so the crash
// still produces the core dump and the sanitizer report.
//
// SIGABRT is the one that matters most in practice, because `LESH_ASSERT` dies
// through `std::abort()` - which is "the assert-and-die path" #98 names.
//
// OPT-IN, AND NEVER OVER A HANDLER SOMEBODY ELSE OWNS. A signal already handled
// is left alone: ASan installs its own SIGSEGV and SIGBUS handlers, and stealing
// them would cost the sanitized gate its reports, which is a worse trade than a
// raw terminal after a segfault. So this installs only where the disposition is
// still SIG_DFL. Called by the wiring site (#134), not by the loop, because
// process-wide dispositions belong to whoever owns the process.
//
// Answers how many it installed.
int install_fatal_restore_handlers() noexcept;

// Whether anything is armed - for the tests, which have no other way to see a
// file-scope POD.
[[nodiscard]] bool exit_restore_armed() noexcept;

// Bracketed paste's two, the mode stack's (terminal_modes.h).
inline constexpr std::string_view kBracketedPasteOn =
	kTerminalModeBytes[static_cast<std::size_t>(terminal_mode::bracketed_paste)].on;
inline constexpr std::string_view kBracketedPasteOff =
	kTerminalModeBytes[static_cast<std::size_t>(terminal_mode::bracketed_paste)].off;

// The kitty keyboard protocol's (#278). PUSH flag 1, disambiguate - Esc,
// Alt and Ctrl chords as `CSI ... u` - plus flag 4, report alternate keys, and
// 4 is NEEDED rather than nice: under flag 1 alone Alt-Shift-. arrives as `.`
// with two modifiers, losing the `>` that `ESC >` carried and that M-> binds,
// and a Ctrl chord on a non-Latin layout needs the base-layout key to find its
// control code. POP one entry, the one we pushed, so whatever a parent pushed
// beneath it survives. The two are the mode stack's (terminal_modes.h).
inline constexpr std::string_view kKeyboardProtocolPush =
	kTerminalModeBytes[static_cast<std::size_t>(terminal_mode::kitty_keyboard)].on;
inline constexpr std::string_view kKeyboardProtocolPop =
	kTerminalModeBytes[static_cast<std::size_t>(terminal_mode::kitty_keyboard)].off;
// THE PROBE (#410), after the colours below and in the same write: XTVERSION
// `CSI > 0 q` (the terminal's name and version, `DCS > | text ST`), DA2
// `CSI > c`, DECRQM for 2027, 2031, 1004 and 1006, then #411's DECRQM for
// 2026, the kitty keyboard query `CSI ? u` and DA1 `CSI c` - the sentinel the
// kitty spec recommends, and last because terminals answer in the order
// asked. Nothing waits on any of it; `ui::terminal_caps` is what came back.
inline constexpr std::string_view kStartupProbe =
	"\x1b[>0q\x1b[>c\x1b[?2027$p\x1b[?2031$p\x1b[?1004$p\x1b[?1006$p"
	"\x1b[?2026$p\x1b[?u\x1b[c";
// THE PROBE WITH THE PROTOCOL LAYER OFF (`lesh.terminal{ protocols = false }`,
// #410): what the shell asked before the layer existed - the kitty keyboard
// query and its DA1 sentinel, the probe's own tail.
inline constexpr std::string_view kKeyboardProbe = "\x1b[?u\x1b[c";
static_assert(kStartupProbe.ends_with(kKeyboardProbe));
// THE TERMINAL'S COLOURS (#381 follow-up, owner 2026-12-21): its foreground
// (OSC 10) and background (OSC 11), asked ONCE A SESSION, in the same write as
// the keyboard query and ahead of it, so both answers come before its DA1
// sentinel - no extra syscall. Stored when they arrive; derived colours, the
// light/dark question and later `lesh.term.caps` (#410) read them. A terminal
// that answers neither leaves every derived colour at its fallback.
// BEL-terminated, as most tools ask: xterm answers in the terminator it was
// asked with, and every terminal that answers takes BEL.
inline constexpr std::string_view kColorQuery = "\x1b]10;?\a\x1b]11;?\a";
// The sixteen palette slots (OSC 4): many bytes, so asked only when the theme
// derives from a slot - in the startup write when it already does, or later,
// once, with a DA1 of its own to close it.
inline constexpr std::string_view kPaletteQuery =
	"\x1b]4;0;?\a\x1b]4;1;?\a\x1b]4;2;?\a\x1b]4;3;?\a\x1b]4;4;?\a\x1b]4;5;?\a\x1b]4;6;?\a\x1b]4;7;?\a"
	"\x1b]4;8;?\a\x1b]4;9;?\a\x1b]4;10;?\a\x1b]4;11;?\a\x1b]4;12;?\a\x1b]4;13;?\a\x1b]4;14;?\a"
	"\x1b]4;15;?\a";
inline constexpr std::string_view kPrimaryAttributesQuery = "\x1b[c";

} // namespace lesh::ui
