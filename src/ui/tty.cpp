#include "ui/tty.h"

#include "runtime/signals.h"
#include "substrate/lazy_symbol.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <cstdlib>
#include <csignal>
#include <algorithm>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace lesh::ui {
namespace {

// The armed exit restore (#98 decision 5).
//
// File-scope and POD, because a signal handler may reach it: no constructor, no
// destructor, no allocation, and every field written before `armed` is set so a
// handler that observes `armed` observes the rest of it too.
struct exit_restore_state {
	int fd = -1;
	// The process that armed it. A forked child - a `$( )`, a reactor's spawn
	// fallback - inherits the POD, and its exit must not pop the shell's kitty
	// flags or turn its paste mode off under the prompt (#410).
	pid_t owner = 0;
	struct termios modes{};
	volatile sig_atomic_t armed = 0;
	// The mode stack's restore (#410): the kitty pop (#278), so a shell that
	// dies at the prompt does not leave the parent's terminal sending
	// `CSI 99;5u` for Ctrl-C; synchronized output's end (#411), so a frame a
	// crash cut short is not left frozen; bracketed paste off. Rewritten after
	// every mode change with `size` zeroed first, so a handler that lands
	// mid-copy writes nothing rather than half a sequence.
	volatile sig_atomic_t size = 0;
	char bytes[sizeof(mode_bytes::data)];
};

exit_restore_state g_exit_restore;

// EPERM from `tcsetpgrp` is a caching race - fish saw it under WSL and retries
// while the target group is alive. We hand only to our OWN group (ADR-0009: the
// child claims the terminal itself between fork and exec), so the liveness test
// is a signal-zero rather than fish's `waitpid`, and the bound is what stops a
// group that died mid-retry from spinning the loop.
constexpr int kTransferRetries = 32;

// Restores, then gets out of the way. Async-signal-safe throughout: the
// restore is two ioctls and a `write`, and the re-raise is `raise`.
void fatal_restore_handler(int signo) noexcept;

bool set_modes(int fd, const struct termios& modes) noexcept {
	// ONE RETRY ON EIO, as fish gives it (#268). EIO is what a terminal gives
	// after SIGHUP, and a terminal that is really gone answers it again; one
	// that answered it in passing gets its modes back instead of being left
	// raw. The bound is what keeps a dead terminal from spinning here.
	bool retried_eio = false;
	for (;;) {
		if (tcsetattr(fd, TCSANOW, &modes) == 0)
			return true;
		// EINTR is ordinary. A second EIO, or anything else, is answered as
		// false, which the caller reads as "the terminal is gone".
		if (errno == EINTR)
			continue;
		if (errno == EIO && !retried_eio) {
			retried_eio = true;
			continue;
		}
		return false;
	}
}

void fatal_restore_handler(int signo) noexcept {
	restore_terminal_for_exit();
	// Back to the default and re-raise, so the crash still produces the core
	// dump and the sanitizer report the developer needs. A handler that
	// swallowed the signal would turn a crash into a silent hang.
	struct sigaction dfl{};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	sigaction(signo, &dfl, nullptr);
	raise(signo);
}

} // namespace

// ---------------------------------------------------------------------------
// Size
// ---------------------------------------------------------------------------

terminal_size query_terminal_size(int fd) noexcept {
	if (fd < 0)
		return kFallbackTerminalSize;

	struct winsize ws{};
	if (ioctl(fd, TIOCGWINSZ, &ws) != 0)
		return kFallbackTerminalSize;

	// #128's trap 12: a zero in either axis is "no answer", not a zero-sized
	// screen. Terminals report it during startup and inside `screen` sessions
	// that have not attached yet, and a layout at zero columns is not a picture.
	if (ws.ws_col == 0 || ws.ws_row == 0)
		return kFallbackTerminalSize;

	return terminal_size{static_cast<std::uint16_t>(ws.ws_col),
	                     static_cast<std::uint16_t>(ws.ws_row)};
}

// ---------------------------------------------------------------------------
// Process group
// ---------------------------------------------------------------------------

bool ignore_background_write_signals() noexcept {
	struct sigaction ignore{};
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	const bool ttou = sigaction(SIGTTOU, &ignore, nullptr) == 0;
	const bool ttin = sigaction(SIGTTIN, &ignore, nullptr) == 0;
	return ttou && ttin;
}

tty_transfer set_foreground_pgrp(int fd, pid_t pgid) noexcept {
	if (fd < 0)
		return tty_transfer::no_tty;

	// ASK FIRST, ALWAYS. The answer decides which of the four cases we are in,
	// and three of them are not a transfer at all.
	const pid_t owner = tcgetpgrp(fd);
	if (owner < 0) {
		switch (errno) {
			case EBADF:
				// glibc #3644: stdin is closed. The caller redirects rather than
				// treating this as a terminal that misbehaved.
				return tty_transfer::stdin_closed;
			case ENOTTY:
			case ENXIO:
				return tty_transfer::no_tty;
			default:
				return tty_transfer::failed;
		}
	}

	// The child won the race between its own `tcsetpgrp` and ours - which is the
	// outcome the both-sides-set-it design wants, and the reason this is checked
	// before ownership rather than after.
	if (owner == pgid)
		return tty_transfer::ok;

	// `tcgetpgrp` legitimately answers 0 on FreeBSD and inside pid namespaces
	// (fish `acquire_tty_or_exit`, and `initial_fg_process_group == 0` in
	// `restore_term_foreground_process_group_for_exit`). Nobody owns it, so
	// taking it is not theft.
	const pid_t self = getpgrp();
	if (owner != self && owner != 0)
		return tty_transfer::not_ours;

	for (int attempt = 0; attempt < kTransferRetries; ++attempt) {
		if (tcsetpgrp(fd, pgid) == 0)
			return tty_transfer::ok;

		switch (errno) {
			case EINTR:
				continue;
			case EPERM:
				// The WSL caching race. Retry while the group is still there; a
				// group that has gone is `group_gone` and not an error.
				if (kill(-pgid, 0) != 0 && errno == ESRCH)
					return tty_transfer::group_gone;
				continue;
			case EINVAL:
				// macOS's spelling of "that group no longer exists".
				return tty_transfer::group_gone;
			case ENOTTY:
				return tty_transfer::no_tty;
			case EBADF:
				return tty_transfer::stdin_closed;
			default:
				return tty_transfer::failed;
		}
	}
	return tty_transfer::group_gone;
}

bool wait_for_foreground(int fd) noexcept {
	if (fd < 0)
		return true;
	// zsh's bound (`acquire_pgrp`): an orphaned group is never stopped, so the
	// SIGTTIN below returns at once and a loop without one would spin for ever.
	constexpr int kTries = 100;
	for (int tries = 0; tries < kTries; ++tries) {
		const pid_t owner = tcgetpgrp(fd);
		const pid_t self = getpgrp();
		// No terminal, nobody owns it (FreeBSD, pid namespaces), or ours.
		if (owner < 0 || owner == 0 || owner == self)
			return true;
		// bash's loop: SIGTTIN at its DEFAULT for the call, whatever it was, so
		// the kill stops this group until a `fg` continues it.
		struct sigaction dfl{};
		struct sigaction previous{};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		(void)sigaction(SIGTTIN, &dfl, &previous);
		(void)kill(-self, SIGTTIN);
		(void)sigaction(SIGTTIN, &previous, nullptr);
	}
	return false;
}

pid_t take_own_process_group(int fd) noexcept {
	if (fd < 0)
		return 0;
	const pid_t self = getpid();
	const pid_t group = getpgrp();
	if (group == self)
		return 0;
	const pid_t original = tcgetpgrp(fd);
	if (original < 0)
		return 0;  // no terminal: nothing to lead and nothing to give back
	if (setpgid(0, 0) != 0)
		return 0;
	// NOT `set_foreground_pgrp`, whose ownership test reads `getpgrp()` - which
	// is the new group now, and the terminal is still the old one's.
	while (tcsetpgrp(fd, self) != 0 && errno == EINTR) {
	}
	return original;
}

void give_back_process_group(int fd, pid_t original) noexcept {
	if (fd < 0 || original <= 0)
		return;
	// Only a terminal that is still ours: a session that lost it has nothing to
	// give, and taking it from whoever holds it now would be theft.
	if (tcgetpgrp(fd) == getpgrp())
		(void)tcsetpgrp(fd, original);
	(void)setpgid(0, original);
}

bool owns_terminal(int fd) noexcept {
	if (fd < 0)
		return false;
	const pid_t owner = tcgetpgrp(fd);
	return owner >= 0 && owner == getpgrp();
}

bool write_all(int fd, std::string_view bytes) noexcept {
	if (fd < 0)
		return false;
	std::size_t written = 0;
	while (written < bytes.size()) {
		const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
		if (n > 0) {
			written += static_cast<std::size_t>(n);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		// EAGAIN on a non-blocking terminal: the kernel buffer is full and the
		// only honest thing is to wait for it. One byte at a time would be the
		// alternative, and it is the same wait with more syscalls.
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd wait{};
			wait.fd = fd;
			wait.events = POLLOUT;
			if (::poll(&wait, 1, -1) < 0 && errno != EINTR)
				return false;
			continue;
		}
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// terminal
// ---------------------------------------------------------------------------

terminal::~terminal() {
	if (_raw)
		leave_raw();
}

int terminal::queued_input() const noexcept {
	int queued = 0;
	return ::ioctl(_fd, FIONREAD, &queued) == 0 ? queued : -1;
}

#if defined(__APPLE__)
namespace {

// Of the ring's 1,024 bytes (TTYHOG); the rest is room for what still comes.
constexpr std::size_t kMostRetyped = 256;
constexpr int kQuietMs = 10;
constexpr int kMostWaits = 5;

struct timespec access_time(int fd) noexcept {
	struct stat now{};
	return ::fstat(fd, &now) == 0 ? now.st_atimespec : timespec{};
}

} // namespace
#endif

void terminal::note_read([[maybe_unused]] std::size_t bytes) noexcept {
#if defined(__APPLE__)
	_read_since_empty = std::min(_read_since_empty + bytes, kUncounted);
#endif
}

void terminal::count_queue([[maybe_unused]] bool was_raw) noexcept {
	_queue_was_empty = queued_input() <= 0;
#if defined(__APPLE__)
	if (_queue_was_empty) {
		_read_since_empty = 0;
		return;
	}
	if (was_raw)
		return;
	const struct timespec now = access_time(_fd);
	if (now.tv_sec != _access_at_leave.tv_sec || now.tv_nsec != _access_at_leave.tv_nsec)
		_read_since_empty = kUncounted;
#endif
}

bool terminal::queue_may_wrap() noexcept {
#if defined(__APPLE__)
	_access_at_leave = access_time(_fd);
	int queued = queued_input();
	for (int waits = 0;; ++waits) {
		if (queued == 0) {
			_read_since_empty = 0;
			return false;
		}
		if (queued < 0 || waits == kMostWaits
		    || _read_since_empty + static_cast<std::size_t>(queued) > kMostRetyped)
			return true;
		// Nothing between the last look and the caller's switch: what is written
		// there is what this cannot see.
		(void)::poll(nullptr, 0, kQuietMs);
		if (const int before = std::exchange(queued, queued_input()); queued == before)
			return false;
	}
#else
	return false;
#endif
}

int terminal::suspend_key() const noexcept {
	const cc_t key = _original.c_cc[VSUSP];
	return _saved && (_original.c_lflag & ISIG) != 0 && key != _POSIX_VDISABLE ? key : -1;
}

int terminal::quit_key() const noexcept {
	const cc_t key = _original.c_cc[VQUIT];
	return _saved && (_original.c_lflag & ISIG) != 0 && key != _POSIX_VDISABLE ? key : -1;
}

bool is_dev_tty(int fd) noexcept {
	struct stat own{};
	struct stat alias{};
	return ::fstat(fd, &own) == 0 && ::stat("/dev/tty", &alias) == 0 && S_ISCHR(own.st_mode)
	       && own.st_rdev == alias.st_rdev;
}

void reopen_as_real_terminal([[maybe_unused]] int fd) noexcept {
#ifdef __APPLE__
	if (!is_dev_tty(fd))
		return;
	// Looked up here: an import would cost every start (tools/dynamic_surface.py).
	using sysctl_fn = int (*)(int*, unsigned int, void*, std::size_t*, void*, std::size_t);
	using devname_fn = char* (*)(dev_t, mode_t);
	const auto ask = reinterpret_cast<sysctl_fn>(lesh_lazy_symbol("sysctl"));
	const auto name_of = reinterpret_cast<devname_fn>(lesh_lazy_symbol("devname"));
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(::getpid())};
	struct kinfo_proc self{};
	std::size_t size = sizeof self;
	if (ask == nullptr || name_of == nullptr || ask(mib, 4, &self, &size, nullptr, 0) != 0 || size == 0
	    || self.kp_eproc.e_tdev == NODEV)
		return;
	const char* const name = name_of(self.kp_eproc.e_tdev, S_IFCHR);
	if (name == nullptr)
		return;
	const tl::small_string path = tl::small_string{"/dev/"} + name;
	const int real = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (real < 0)
		return;
	const int flags = ::fcntl(fd, F_GETFD);
	if (::isatty(real) == 1 && ::dup2(real, fd) == fd && flags > 0)
		(void)::fcntl(fd, F_SETFD, flags);
	(void)::close(real);
#endif
}

bool terminal::is_terminal() const noexcept { return _fd >= 0 && isatty(_fd) == 1; }

bool terminal::apply(const struct termios& modes) noexcept { return set_modes(_fd, modes); }

bool terminal::enter_raw() noexcept {
	struct termios current{};
	if (_fd < 0 || tcgetattr(_fd, &current) != 0) {
		// A pipe or a pty-less test harness: `isatty` is this same call. There
		// are no modes to set, and answering true keeps every caller free of an
		// `if (is_tty)` that would be a second place for the rule to be got wrong.
		_raw = true;
		return true;
	}

	// THE FIRST ENTRY RECORDS THE ORIGINALS. Later entries do not, so that a
	// child's `stty` change survives into the next child (fish's
	// `term_copy_modes`) without ratcheting what we hand back at exit.
	if (!_saved) {
		_original = current;
		_saved = true;
	}

	struct termios shell = current;
	// The bits the editor needs, and no more. ISIG STAYS ON: Ctrl-C must
	// arrive as SIGINT so #98's `cancel-line` runs off a signal event, and so
	// that it ends a callback that is not reading keys.
	//
	// BUT CTRL-Z AND CTRL-\ ARE KEYS HERE (#483). The shell ignores their
	// signals, and the driver throws the unread input away with each: `sleep
	// 1000`, Enter and Ctrl-Z typed before the shell had read them left an empty
	// prompt. As keys they lose nothing, can be bound, and the loop delivers a
	// Ctrl-Z typed behind an Enter to the command that Enter started.
	//
	// NO NOFLSH FOR CTRL-C. It would keep the unread keys, and with them the
	// question on which side of the Ctrl-C they were typed: `foo^Cbar` Enter
	// and `foobar` Enter Ctrl-C are the same bytes and the same signal. The
	// flush answers it - what is still there came after - so what it throws away
	// is what the Ctrl-C cancelled, an Enter nobody had read included, and the
	// line typed behind it is whole. See `drain_tty`.
	//
	// IEXTEN GOES OFF (#140 decision 1, fish's and zle's answer). It is what
	// makes the BSD driver's extended `c_cc` entries live, and on macOS those
	// are Ctrl-Y (VDSUSP), Ctrl-O (VDISCARD), Ctrl-V (VLNEXT), Ctrl-W (VWERASE)
	// and Ctrl-R (VREPRINT) - five bytes the driver eats before any of them
	// reaches the decoder, several of them the natural accept and word keys.
	// Whether a key is bindable must be a fact about the keymap, not about
	// which platform's tty driver claimed the byte first. Ctrl-W stops working
	// only by accident of WERASE, and `delete_backward_word` is bound to it.
	//
	// NOTHING RESTORES THIS SEPARATELY. `_original` is the whole termios as it
	// was before the first entry, and `leave_raw` and the exit path write it
	// back wholesale, so the bit rides the save/restore every other bit rides;
	// a parallel path for one flag would be a second place to get it wrong.
	shell.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | IEXTEN));
	// NO READ OF THE EDITOR'S EVER BLOCKS: VMIN 0. A Ctrl-C makes the driver
	// throw the queued input away, and one typed right behind an Enter did so
	// between the loop's poll, which had said "readable", and its read. That read
	// then waited for a key with the SIGINT undelivered: no `^C`, no prompt, and
	// a second Ctrl-C only restarted it (#443). The loop polls before it reads.
	shell.c_cc[VMIN] = 0;
	shell.c_cc[VTIME] = 0;
	shell.c_cc[VSUSP] = _POSIX_VDISABLE;
	shell.c_cc[VQUIT] = _POSIX_VDISABLE;

	if (!apply(shell))
		return false;

	count_queue(std::exchange(_raw, true));
	_keyboard_paused = false;
	arm_exit_restore();
	// THE KITTY QUERY AND PUSH (#278) once the modes are raw - an answer echoed
	// by a cooked line discipline would land on the screen - and before the
	// paste toggle, which stays the last thing written ahead of the prompt.
	// ONE WRITE (#410): the probe when it is owed - the colours, the palette
	// when it is wanted, the rest of the probe and its DA1 - and then the modes.
	char batch[kColorQuery.size() + kPaletteQuery.size() + kStartupProbe.size()
	           + sizeof(mode_bytes::data)];
	std::size_t used = 0;
	const auto put = [&](std::string_view part) {
		std::memcpy(batch + used, part.data(), part.size());
		used += part.size();
	};
	// ONLY WITH NOTHING QUEUED (#500): the answers come behind what is typed
	// ahead, and a command would read them in its input. Then the next prompt
	// that finds the queue empty asks.
	if (_queue_was_empty && _keyboard_query_wanted && !_keyboard_queried) {
		_keyboard_queried = true;
		put(kColorQuery);
		if (_palette_wanted) {
			put(kPaletteQuery);
			_palette_queried = true;
		}
		put(_capability_probe ? kStartupProbe : kKeyboardProbe);
		++_query_writes;
	} else if (_queue_was_empty && _palette_wanted && !_palette_queried) {
		_palette_queried = true;
		put(kPaletteQuery);
		put(kPrimaryAttributesQuery);
		++_query_writes;
	}
	// #97's floor includes bracketed paste, and #111's decoder is written
	// against the markers, so turning it on is part of entering the editor's
	// modes rather than a separate feature. The stack writes it last.
	put(_modes.enter().view());
	publish_restore();
	write_all(_fd, std::string_view{batch, used});
	return true;
}

bool terminal::leave_raw(bool for_command) noexcept {
	const bool was_raw = std::exchange(_raw, false);
	_keyboard_paused = false;
	if (!_saved)
		return true;

	// THE MODES GO OFF BEFORE THE TERMIOS GOES BACK, in one write (#410): a
	// foreground command that reads the terminal must not be handed paste
	// markers, and the order matters because the write is what the child would
	// otherwise race. The stack's order puts the keyboard pop first (#278) - a
	// child reading keys gets the legacy bytes it was written for - and
	// synchronized output's end (#411) before paste off, so whatever runs next
	// never inherits a frame left open.
	write_modes(_modes.leave());
	publish_restore();

	struct termios cooked = _original;
	// What a foreground command expects to find, forced on rather than merely
	// restored - fish's `term_donate` does the same, because a shell started
	// with ECHO already off would otherwise hand a child a terminal that eats
	// its prompts.
	cooked.c_lflag |= static_cast<tcflag_t>(ICANON | ECHO);
	cooked.c_oflag |= static_cast<tcflag_t>(OPOST | ONLCR);
	// Twice in a row says the same: the queue is only counted while raw.
	if (for_command && (was_raw ? queue_may_wrap() : line_editing_withheld())) {
		cooked.c_lflag &= ~static_cast<tcflag_t>(ICANON);
		cooked.c_cc[VMIN] = 1;
		cooked.c_cc[VTIME] = 0;
	}
	_for_commands = cooked;
	return apply(cooked);
}

bool terminal::write_modes(const mode_bytes& bytes) noexcept {
	return bytes.empty() || write_all(_fd, bytes.view());
}

void terminal::publish_restore() const noexcept {
	if (g_exit_restore.fd != _fd)
		return;
	const mode_bytes restore = _modes.restore();
	g_exit_restore.size = 0;
	std::memcpy(g_exit_restore.bytes, restore.data, restore.size);
	g_exit_restore.size = static_cast<sig_atomic_t>(restore.size);
}

bool terminal::set_mode(terminal_mode mode, bool on) noexcept {
	if (!is_terminal())
		return true;
	const bool written = write_modes(_modes.set(mode, on));
	publish_restore();
	return written;
}

void terminal::cursor_shape_written(std::uint8_t shape) noexcept {
	_modes.cursor_shape_written(shape);
	publish_restore();
}

void terminal::pause_keyboard() noexcept {
	if (!keyboard_pushed())
		return;
	_keyboard_paused = true;
	(void)write_modes(_modes.pause(terminal_mode::kitty_keyboard));
	publish_restore();
}

void terminal::resume_keyboard() noexcept {
	if (std::exchange(_keyboard_paused, false))
		(void)set_mode(terminal_mode::kitty_keyboard, true);
}

bool terminal::request_keyboard_query() noexcept {
	if (_keyboard_query_wanted || !is_terminal())
		return false;
	_keyboard_query_wanted = true;
	return true;
}

bool terminal::request_palette_query() noexcept {
	if (_palette_wanted || !is_terminal())
		return false;
	_palette_wanted = true;
	return true;
}

bool terminal::requery_colors() noexcept {
	if (!is_terminal() || !_raw || !_keyboard_queried)
		return false;
	char batch[kColorQuery.size() + kPaletteQuery.size() + kPrimaryAttributesQuery.size()];
	std::size_t used = 0;
	const auto put = [&](std::string_view part) {
		std::memcpy(batch + used, part.data(), part.size());
		used += part.size();
	};
	put(kColorQuery);
	if (_palette_queried)
		put(kPaletteQuery);
	put(kPrimaryAttributesQuery);
	++_query_writes;
	return write_all(_fd, std::string_view{batch, used});
}

void terminal::keyboard_flags_reported() noexcept {
	_keyboard = keyboard_protocol::kitty;
	// The answer usually lands while the first prompt is up: the stack pushes
	// now rather than at the next read entry, or the first line would be typed
	// in legacy keys.
	(void)set_mode(terminal_mode::kitty_keyboard, true);
}

void terminal::synchronized_output_reported(bool supported) noexcept {
	// Asked only of a terminal, so an answer before the asking is not one.
	if (!_keyboard_queried)
		return;
	_modes.set_synchronized(supported);
	publish_restore();
}

void terminal::primary_attributes_reported() noexcept {
	// Answers arrive in the order asked, so DA1 with nothing before it is a no.
	// A flags answer arriving after one is still believed.
	if (_keyboard == keyboard_protocol::unknown)
		_keyboard = keyboard_protocol::legacy;
	_keyboard_settled = true;
}

tty_transfer terminal::reclaim() noexcept {
	// fish #9181, and it is unconditional on purpose: "a command we ran when job
	// control was disabled nevertheless stole the tty from us ... So just
	// unconditionally reclaim the tty."
	const tty_transfer took = set_foreground_pgrp(_fd, getpgrp());
	if (took == tty_transfer::ok)
		_held = true;
	return took == tty_transfer::not_ours ? take_back() : took;
}

tty_transfer terminal::take_back() noexcept {
	const pid_t owner = tcgetpgrp(_fd);
	const pid_t self = getpgrp();
	if (owner < 0)
		return tty_transfer::failed;
	if (owner == self)
		return tty_transfer::ok;
	if (!_held)
		return tty_transfer::not_ours;
	// THE SHELL ABOVE HAS IT, or a job of its: this one was put in the
	// background. A thief is below this shell, or an orphan of a subshell.
	const pid_t above = getppid();
	if (above > 1 && owner != 0
	    && (owner == getpgid(above) || runtime::parent_of(owner) == above)) {
		const bool ours = wait_for_foreground(_fd);
		ignore_background_write_signals();
		return ours ? tty_transfer::ok : tty_transfer::not_ours;
	}
	while (tcsetpgrp(_fd, self) != 0)
		if (errno != EINTR)
			return tty_transfer::failed;
	return tty_transfer::ok;
}

void terminal::arm_exit_restore() const noexcept {
	if (!_saved)
		return;
	// SIGTTOU first - see the header. Without it the restoring `tcsetattr` from
	// a background group stops us and the process hangs where it meant to exit.
	ignore_background_write_signals();
	// NORMAL EXIT, registered once. `main()` returning, `exit()`, and a static
	// destructor all reach here; `_exit` deliberately does not, which is why the
	// loop also restores explicitly on its own way out and why fish's `main`
	// ends with `_exit` after an explicit restore rather than trusting this.
	static const bool once = [] { return std::atexit(&restore_terminal_for_exit) == 0; }();
	(void)once;
	g_exit_restore.fd = _fd;
	g_exit_restore.owner = ::getpid();
	g_exit_restore.modes = _original;
	publish_restore();
	g_exit_restore.armed = 1;
}

// ---------------------------------------------------------------------------
// The exit path
// ---------------------------------------------------------------------------

void restore_terminal_for_exit() noexcept {
	if (g_exit_restore.armed == 0)
		return;
	const int fd = g_exit_restore.fd;
	if (fd < 0 || ::getpid() != g_exit_restore.owner)
		return;

	// ONLY IF IT IS STILL OURS (fish `restore_term_mode`). Neither `tcgetpgrp`
	// nor `tcsetattr` is on POSIX's async-signal-safe list; both are thin ioctl
	// wrappers with no allocation and no lock, and fish calls exactly these two
	// from exactly this path. The alternative - not restoring - leaves a
	// terminal the user cannot type into.
	if (tcgetpgrp(fd) != getpgrp())
		return;

	tcsetattr(fd, TCSANOW, &g_exit_restore.modes);

	// A raw `write(2)`, not `write_all`: this path may be a signal handler and
	// a short write of eight bytes to a terminal is not a case worth a loop.
	const sig_atomic_t size = g_exit_restore.size;
	g_exit_restore.size = 0;
	if (size > 0) {
		const ssize_t ignored = ::write(fd, g_exit_restore.bytes, static_cast<std::size_t>(size));
		(void)ignored;
	}
}

int install_fatal_restore_handlers() noexcept {
	// SIGABRT included, and it is the one that fires in practice: `LESH_ASSERT`
	// dies through `std::abort()`, which is #98's "assert-and-die path".
	constexpr int kFatal[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
	int installed = 0;
	for (int signo : kFatal) {
		struct sigaction now{};
		if (sigaction(signo, nullptr, &now) != 0)
			continue;
		// NEVER over a handler somebody else owns. ASan holds SIGSEGV and SIGBUS
		// under the sanitized gate, and its report is worth more than a restored
		// terminal after a segfault.
		if (now.sa_handler != SIG_DFL)
			continue;
		struct sigaction restore{};
		restore.sa_handler = &fatal_restore_handler;
		sigemptyset(&restore.sa_mask);
		// SA_RESETHAND as belt and braces: the handler resets the disposition
		// itself before re-raising, and a handler that somehow re-entered would
		// otherwise loop forever inside a crash.
		restore.sa_flags = SA_RESETHAND;
		if (sigaction(signo, &restore, nullptr) == 0)
			++installed;
	}
	return installed;
}

void disarm_exit_restore() noexcept {
	g_exit_restore.armed = 0;
	g_exit_restore.fd = -1;
	g_exit_restore.size = 0;
}

bool exit_restore_armed() noexcept { return g_exit_restore.armed != 0; }

} // namespace lesh::ui
