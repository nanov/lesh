#include "ui/loop.h"

#include "substrate/hyperlink.h"
#include "ui/terminal_integration.h"
#include "runtime/abi.h"
#include "leshtl/clock.h"

#include "fiber/slot.h"
#include "fiber/stack.h"
#include "leshper/keymap.h"
#include "leshper/style_grammar.h"
#include "leshper/theme.h"
#include "substrate/assert.h"
#include "substrate/file_palette.h"
#include "substrate/fork_guard.h"
#include "substrate/log.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/decimal.h"
#include "ui/rex/save_under.h"
#include "ui/virtual_clock.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <sys/select.h>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>

namespace lesh::ui {
namespace {

// The pid this process started as, captured before any handler can run.
//
// THE ONE THING THE HANDLER CHECKS FIRST. fish's `reraise_if_forked_child`
// compares `getpid()` to this rather than consulting an atfork flag, "Don't use
// is_forked_child: it relies on atfork handlers which may have not yet run" -
// and a handler that runs in a forked child and pokes the PARENT's self-pipe is
// a wakeup delivered to the wrong process with a signal silently swallowed.
const pid_t g_main_pid = ::getpid();

// The installed hub. A handler takes no context pointer, so exactly one hub at
// a time may own the dispositions; every other hub is a test's and is driven
// through `deliver()`.
//
// A plain pointer and not an atomic: it is written before `sigaction` publishes
// the handler and cleared after `sigaction` unpublishes it, so a handler that
// runs at all runs after the write and before the clear.
signal_hub* g_installed_hub = nullptr;

void interrupt_handler(int signo, siginfo_t* info, void* context);

void fish_style_handler(int signo) {
	const int saved = errno;

	// FIRST, before anything else. A forked child that has not yet exec'd must
	// behave as though it had inherited the default disposition, which means
	// resetting and re-raising rather than running the parent's editor logic.
	if (::getpid() != g_main_pid) {
		struct sigaction dfl{};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		::sigaction(signo, &dfl, nullptr);
		::raise(signo);
		errno = saved;
		return;
	}

	if (g_installed_hub != nullptr)
		g_installed_hub->deliver(signo);

	errno = saved;
}

// SIGINT'S, WITH ITS SENDER (#458): the keyboard's belongs to the job that is
// starting, and is passed on instead of becoming an event here.
void interrupt_handler(int signo, siginfo_t* info, void*) {
	const int saved = errno;
	const bool the_jobs = ::getpid() == g_main_pid && runtime::relay_interrupt(info);
	errno = saved;
	if (!the_jobs)
		fish_style_handler(signo);
}

// --- The theme's variable names (#216) -------------------------------------

// `LESH_COLOR_` + the interned name, INTO a string the caller keeps.
//
// THE RULE IS GENERIC AND THAT IS THE WHOLE POINT: ASCII `a-z` uppercased,
// digits kept, every other byte becoming `_`. `suggestion` is
// `LESH_COLOR_SUGGESTION`, `command.unknown` is `LESH_COLOR_COMMAND_UNKNOWN`,
// and a plugin's `rainbow.sparkle` is `LESH_COLOR_RAINBOW_SPARKLE` without
// anybody adding a row to a list. A curated table of themeable names would be a
// second vocabulary beside #124's, drifting from it, and it would have made a
// plugin's own spans the one thing a user could not recolour.
//
// EVERY OTHER BYTE, and an uppercase letter is one of them. Interned names are
// lowercase-dotted by convention (#124's vocabulary, and every reactor in this
// tree), so this is a rule about bytes rather than a case-folding: `Weird.Name`
// derives `LESH_COLOR__EIRD__AME`, which is ugly, unambiguous and reachable -
// where folding it onto the same name as `weird.name` would silently give two
// distinct ids one variable.
//
// APPENDS INTO `out` AFTER CLEARING IT, so the caller's string keeps its
// capacity. It is called once per interned id, ever.
void derive_color_variable(std::string_view name, tl::small_string& out) {
	constexpr std::string_view kPrefix = "LESH_COLOR_";
	out.clear();
	out.reserve(kPrefix.size() + name.size());
	out.append(kPrefix);
	for (const char c : name) {
		if (c >= 'a' && c <= 'z')
			out.push_back(static_cast<char>(c - 'a' + 'A'));
		else if (c >= '0' && c <= '9')
			out.push_back(c);
		else
			out.push_back('_');
	}
}

// What the kernel currently has, reduced to the four cases the ownership rules
// distinguish (#142; the rules themselves are on `reassert` in the header).
enum class disposition_kind : std::uint8_t { ours, defaulted, ignored, foreign };

// SA_SIGINFO IS ANSWERED FIRST, and not out of tidiness: `sa_handler` and
// `sa_sigaction` are a union on every platform this builds for, so reading
// `sa_handler` out of a three-argument handler is reading the wrong member. Such
// a handler is `foreign` by every rule that matters - it is not ours, it is not a
// disposition, and `deliver` declines to chain to it for want of a `siginfo_t`.
disposition_kind kind_of(const struct sigaction& current) noexcept {
	if ((current.sa_flags & SA_SIGINFO) != 0)
		return current.sa_sigaction == &interrupt_handler ? disposition_kind::ours
		                                                  : disposition_kind::foreign;
	if (current.sa_handler == &fish_style_handler)
		return disposition_kind::ours;
	if (current.sa_handler == SIG_DFL)
		return disposition_kind::defaulted;
	if (current.sa_handler == SIG_IGN)
		return disposition_kind::ignored;
	return disposition_kind::foreign;
}

// The pointer `deliver` may call for this disposition, or null for "there is
// nothing to call".
//
// THE FLAGS ARE CONSUMED HERE rather than carried into the slot. A handler
// installed with SA_SIGINFO is not chainable - `deliver` has only a signal
// number, and inventing a `siginfo_t` to pass would be worse than declining -
// and `sa_handler` is the wrong member of the union to read for one anyway. It
// is still TAKEN like any other foreign handler; it is simply chained to by
// nobody. The runtime's own for SIGINT is the exception: it says which plain
// recorder stands behind it (#458). The sanitizers' handlers are for signals
// this hub never touches.
void (*chain_target_of(const struct sigaction& current) noexcept)(int) {
	if ((current.sa_flags & SA_SIGINFO) != 0)
		return runtime::recorder_behind(current);
	if (current.sa_handler == SIG_DFL || current.sa_handler == SIG_IGN)
		return nullptr;
	return current.sa_handler;
}

bool make_wakeup_pipe(int& read_fd, int& write_fd) noexcept {
	int fds[2] = {-1, -1};
	if (::pipe(fds) != 0)
		return false;
	for (int fd : fds) {
		::fcntl(fd, F_SETFD, FD_CLOEXEC);
		::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	}
	read_fd = fds[0];
	write_fd = fds[1];
	return true;
}

// The position of one alternative in `leshper::effect`, as a constant.
//
// So that `carry_out`'s switch labels are spelled as TYPES while the switch
// itself is on `index()`: a reordered variant moves every label with it, where a
// hand-written `case 4:` would quietly start meaning something else.
template <typename Which, typename... Rest>
constexpr std::size_t position_in(const std::variant<Rest...>*) noexcept {
	constexpr bool matches[] = {std::is_same_v<Which, Rest>...};
	for (std::size_t at = 0; at < sizeof...(Rest); ++at) {
		if (matches[at])
			return at;
	}
	return sizeof...(Rest);
}

template <typename Which>
inline constexpr std::size_t effect_index =
	position_in<Which>(static_cast<const leshper::effect*>(nullptr));

// POLLIN AND POLLHUP TOGETHER, always. fish `fds.cpp`: "If a pipe is widowed
// with no data, Linux sets POLLHUP but not POLLIN, so test for both." POLLERR
// joins them because a topic whose fd has errored still has to be answered -
// with a drain that finds nothing and a queue that stops being armed.
constexpr short kReadable = POLLIN | POLLHUP | POLLERR;

// How long a turn sleeps when even the signal topic will not poll (#211 §4.1).
// Reached only after `poll` has failed twice on a set narrowed to this process's
// own self-pipe, which is a shell with nothing left to wait on; what the sleep
// buys is a `waitpid` sweep that ends the command rather than a spun core.
constexpr int kBlindWaitMs = 20;

// How long after the kitty query a command accepted in the meantime waits for
// its answer (#278, `settle_keyboard_query`). A local terminal answers in well
// under a millisecond; 50 ms covers a loaded machine and a nearby ssh hop, and
// it is paid at most once per session, by a line accepted inside it. Past it the
// answer is still taken whenever it arrives at a prompt.
constexpr std::chrono::milliseconds kKeyboardQueryBound{50};

// The instant `interval_ms` after `from`, SATURATED at the clock's end.
//
// `lesh_timer_start` takes any non-zero `uint64_t`, and handed straight to the
// signed `milliseconds` an interval past 2^63 read as negative - due at once, on
// every turn, with a zero poll timeout - while one past the clock's headroom
// overflowed the nanosecond conversion. An interval the clock cannot reach is
// "never", which is `max()`: `fire_timers` never finds it due.
[[nodiscard]] std::chrono::steady_clock::time_point
due_after(std::chrono::steady_clock::time_point from, std::uint64_t interval_ms) noexcept {
	using clock = tl::steady_clock;
	const auto headroom =
		std::chrono::duration_cast<std::chrono::milliseconds>(clock::time_point::max() - from)
			.count();
	if (headroom <= 0 || interval_ms >= static_cast<std::uint64_t>(headroom))
		return clock::time_point::max();
	return from + std::chrono::milliseconds(static_cast<std::int64_t>(interval_ms));
}

constexpr short revents_of(const struct pollfd& one) noexcept {
	return static_cast<short>(one.revents & kReadable);
}

// A ZERO TIMEOUT IS A QUESTION, NOT A WAIT - AND `poll` ANSWERS IT SLOWLY (#206).
//
// Measured on the dev machine, release, arm64 macOS, one non-readable pipe:
//
//   poll(fds, n, 0)     nothing ready      8.1 - 8.7 us
//   poll(fds, n, 0)     a byte waiting     0.34 us
//   poll(nullptr, 0, 0) nothing to ask     7.5 us
//   select(..., {0,0})  either way         0.18 - 0.28 us
//   read() -> EAGAIN                       0.17 us
//
// XNU's `poll` takes a "nothing is ready, so wait - for zero nanoseconds" path
// through the scheduler that `select` fast-paths and it does not; `poll` with
// NO DESCRIPTORS AT ALL costs the same 7.5 us, which is what makes it the wait
// and not the scan. Thirty times, for identical semantics.
//
// It is the whole price of a cooperative yield. A reactor that yields hands the
// thread back to `turn`, which asks the terminal what arrived before it comes
// back - so 8 us of kernel sat on top of a 12 ns switch and a 21 ns tick, and
// the autosuggester's 5000-entry walk paid it 2500 times. #202's "a yield is one
// extra loop turn whose poll(0) finds nothing - about 1 us" was the right shape
// and the wrong platform constant.
//
// So the zero-timeout case asks `select` and every other case keeps `poll`,
// where a wait's cost is the wait and poll's larger descriptor space is worth
// having. `select` cannot name a descriptor at or above `FD_SETSIZE` - writing
// one into an `fd_set` is a write past the end of the object - so a loop handed
// one falls back rather than corrupting its own stack.
//
// The two readiness bits `select` does not have are not bits this loop reads:
// a hung-up or errored descriptor selects as READABLE, and `revents_of` folds
// POLLHUP and POLLERR into "go and drain it" anyway, which is exactly what the
// drains then do - `drain_tty` calls a zero-length read a hangup.
int ready_now(struct pollfd* fds, int count, int timeout_ms) noexcept {
	if (timeout_ms != 0)
		return ::poll(fds, static_cast<nfds_t>(count), timeout_ms);

	fd_set readable;
	FD_ZERO(&readable);
	int highest = -1;
	for (int i = 0; i < count; ++i) {
		const int fd = fds[static_cast<std::size_t>(i)].fd;
		if (fd < 0 || fd >= FD_SETSIZE)
			return ::poll(fds, static_cast<nfds_t>(count), 0);
		FD_SET(fd, &readable);
		if (fd > highest)
			highest = fd;
	}

	struct timeval right_now{};
	const int ready = ::select(highest + 1, &readable, nullptr, nullptr, &right_now);
	// EBADF IS ONE DESCRIPTOR, NOT THE SET (#268). `select` refuses the whole set
	// when any member is closed, and the turn reads a -1 that is not EINTR as the
	// terminal having gone; `poll` answers POLLNVAL for that descriptor alone and
	// the rest normally, which is what a turn with a timeout has always got. The
	// error is rare, so it pays poll's 8 us and the common answer does not.
	if (ready < 0 && errno == EBADF)
		return ::poll(fds, static_cast<nfds_t>(count), 0);
	for (int i = 0; i < count; ++i) {
		struct pollfd& one = fds[static_cast<std::size_t>(i)];
		one.revents = ready > 0 && FD_ISSET(one.fd, &readable) ? POLLIN : 0;
	}
	return ready;
}

} // namespace

const char* name_of(topic which) noexcept {
	switch (which) {
		case topic::tty: return "tty";
		case topic::signal: return "signal";
		case topic::timer: return "timer";
		case topic::watch: return "watch";
		case topic::count_: break;
	}
	return "?";
}

const char* name_of(phase which) noexcept {
	switch (which) {
		case phase::editing: return "editing";
		case phase::executing: return "executing";
		case phase::boundary: return "boundary";
	}
	return "?";
}

// ---------------------------------------------------------------------------
// A reactor's lane (#202)
// ---------------------------------------------------------------------------

// ONE FIBER, ONE SLOT, AND THE STORAGE ITS COMPUTES SERVE OUT OF.
//
// WHAT THE SLOT CARRIES IS THE EVENT MASK, NOT THE SNAPSHOT, and that is the one
// judgment call in this file. `slot<T>::send` takes `T` by value, so a
// `slot<request_snapshot>` would have the host BUILD a snapshot per keystroke and
// move it in - and a moved-from `std::string` has given its capacity away, so the
// next keystroke allocates. Zero is the number the allocation gate holds this
// path to (`AWarmShellReactorRoundCostsNoHeap`), so the snapshot stays in
// storage the lane owns and the slot carries the notification: "these kinds
// changed". Two snapshots rather than one, swapped at `recv`, because the sender
// must be able to write the NEXT one while a compute is still reading the last -
// which is one `std::swap` per compute and no allocation at all.
//
// The `slot` is still doing the whole of its job: it is the conflating channel
// whose send counter supersedes every outstanding token, it is what parks and
// wakes the fiber, and its two debug counters answer "how many notifications did
// this reactor get, and how many did nobody pick up".
struct reactor_lane {
	reactor_lane(event_loop& loop, fiber::scheduler& on, std::string_view named)
		: owner(&loop), inbox(on), name(named) {}

	event_loop* owner = nullptr;
	// The channel: capacity one, conflating, latest wins. Overwrite IS
	// cancellation (#90's rule as #198 generalized it).
	fiber::slot<std::uint32_t> inbox;
	// OWNED, because the fiber's name must outlive the scheduler and the registry
	// key this was copied from is only guaranteed to outlive the dispatch table.
	tl::small_string name;
	lesh_reactor_fn fn = nullptr;
	void* userdata = nullptr;
	// The reactor's rank (#270, #424: paint priority, then registration order),
	// which orders its layer and ranks its overlay. Refreshed from the registry
	// with `fn` and stamped on every batch.
	std::uint64_t priority = 0;
	// Whether this reactor's tokens carry the shell's host (#151), copied from
	// its dispatch entry so a rerun stamps what a keystroke's send would.
	bool host_stamped = false;
	// A send no compute has finished for: what this reactor has on the screen is
	// not its answer to the line (#462).
	bool owes = false;
	// The text its last applied batch was about.
	leshper::generation applied;
	fiber::fiber* self = nullptr;

	// THE PENDING RERUN (#424): the virtual-clock tick it is due at, 0 for none.
	// Written when a compute that asked completes, cleared by every send - the
	// compute that send starts asks afresh - and by the line's end.
	std::uint64_t wake_at = 0;
	std::size_t reruns = 0;

	// WHAT THE HOST WRITES and WHAT THE FIBER READS. Swapped at every `recv`, so
	// both keep their capacity for the life of the session.
	request_snapshot arriving;
	request_snapshot computing;
	leshper::reactor_batch batch;

	// THE FLAG THE ABI POLLS. Raised by the send site, cleared by the fiber
	// immediately after `recv`, and `reactor_yield` asserts it against the slot's
	// own counter at every poll point. `std::atomic<bool>` because that is the
	// published shape `lesh_request::superseded` points at (abi.h, #90).
	std::atomic<bool> superseded{false};

	std::size_t computes = 0;
	std::size_t abandoned = 0;
	std::size_t yields = 0;
};

// ---------------------------------------------------------------------------
// signal_hub
// ---------------------------------------------------------------------------

signal_hub::signal_hub() {
	const bool made = make_wakeup_pipe(_read_fd, _write_fd);
	LESH_ASSERT(made);
	(void)made;
	// One `pthread_atfork` child hook, for debug assertions only - never for the
	// handler's child check above (see substrate/fork_guard.h).
	install_fork_child_detection();
}

signal_hub::~signal_hub() {
	uninstall();
	if (_read_fd >= 0)
		::close(_read_fd);
	if (_write_fd >= 0)
		::close(_write_fd);
}

void signal_hub::deliver(int signo) noexcept {
	// EVERYTHING HERE IS ASYNC-SIGNAL-SAFE, and nothing else may be added that
	// is not. Two `volatile sig_atomic_t` writes and one `write(2)`.
	if (signo == SIGWINCH) {
		// A COUNTER, NOT A QUEUE. The size is read from the kernel by the loop;
		// queueing resizes would be queueing sizes that were already stale when
		// they were queued (#128's trap 12, fish `termsize.cpp`).
		_resizes = _resizes + 1;
	} else if (signo > 0 && signo < kMaxTrackedSignal) {
		_pending[signo] = 1;
	}
	poke();

	// THE CHAIN, and it is last on purpose (#134). Our own work is done and the
	// wakeup is already in the pipe, so whatever the shell installed before us -
	// `runtime/signals.cpp`'s `record_signal`, which is the only thing that ever
	// sets `g_pending` - runs with nothing of ours left to lose. Calling a
	// function pointer is async-signal-safe; the function on the other end is the
	// shell's business and is written to the same rule.
	//
	// `_chain` AND NOT `_saved` (#142): the target is whatever the kernel had at
	// the LAST take, so a `trap` typed five commands into the session is the
	// thing called. `_saved` is the entry-time disposition and is `uninstall`'s
	// alone.
	//
	// ONE RELAXED LOAD OF A LOCK-FREE POINTER, which is what makes this safe from
	// a handler: no lock, no tear, and no ordering needed because the pointer is
	// the whole of the information. SIG_DFL and SIG_IGN were resolved to null at
	// the store (`chain_target_of`), and they are re-checked here anyway -
	// calling address 1 would be a jump into nothing.
	if (signo <= 0 || signo >= kMaxTrackedSignal)
		return;
	void (*const previous)(int) = _chain[signo].load(std::memory_order_relaxed);
	if (previous == nullptr || previous == SIG_DFL || previous == SIG_IGN)
		return;
	previous(signo);
}

bool signal_hub::catches(int signo) const noexcept {
	// ASKED OF THE KERNEL. See the header: a `trap` inside the command that is
	// running now has already replaced the disposition and the `reassert` on the
	// way out of that command has not happened yet, so a member would be stale
	// exactly when the answer matters.
	struct sigaction now{};
	if (signo < 0 || signo >= kMaxTrackedSignal || ::sigaction(signo, nullptr, &now) != 0)
		return false;
	return kind_of(now) == disposition_kind::ours;
}

void signal_hub::poke() noexcept {
	const char byte = 0;
	ssize_t n;
	do {
		n = ::write(_write_fd, &byte, 1);
	} while (n < 0 && errno == EINTR);
	(void)n;
}

unsigned signal_hub::resize_count() const noexcept {
	return static_cast<unsigned>(_resizes);
}

std::size_t signal_hub::drain(tl::vector<int>& out) noexcept {
	// The byte first, then the flags: the opposite order loses a signal that
	// lands between the two reads, because its byte would be consumed by the
	// read that preceded its flag being set. fish's `iothread_service_main`
	// states the same ordering rule for the same reason ("we must consume events
	// before handling requests, as posting uses the opposite order").
	char scratch[64];
	ssize_t n;
	do {
		n = ::read(_read_fd, scratch, sizeof(scratch));
	} while (n > 0 || (n < 0 && errno == EINTR));

	std::size_t found = 0;
	for (int signo = 1; signo < kMaxTrackedSignal; ++signo) {
		if (_pending[signo] == 0)
			continue;
		_pending[signo] = 0;
		out.push_back(signo);
		++found;
	}
	return found;
}

bool signal_hub::take(int signo) noexcept {
	if (_pending[signo] == 0)
		return false;
	_pending[signo] = 0;
	return true;
}

bool signal_hub::install() noexcept {
	if (_installed)
		return true;
	LESH_ASSERT(g_installed_hub == nullptr);
	g_installed_hub = this;
	_installed = true;
	runtime::g_wakes_prompt_of = ::getpid();
	runtime::g_prompt_wake = _write_fd;
	return take_dispositions();
}

bool signal_hub::reassert() noexcept {
	// Nothing was ever taken, so there is nothing to take back - and a hub a test
	// only ever `deliver`s to must not start writing the binary's dispositions.
	if (!_installed)
		return false;
	return take_dispositions();
}

bool signal_hub::take_dispositions() noexcept {
	bool complete = true;

	// THE ENTRY-TIME DISPOSITION, AT MOST ONCE. `uninstall`'s only source: what
	// the process had before this hub touched the signal at all. The caller
	// already asked the kernel, so this takes the answer rather than asking
	// again - a second query could see a handler installed in between and record
	// the wrong original.
	const auto save_once = [this](int signo, const struct sigaction& current) {
		if (_saved_valid[signo])
			return;
		_saved[signo] = current;
		_saved_valid[signo] = true;
	};

	// THE CHAIN TARGET, AT EVERY TAKE. One relaxed store of a lock-free pointer,
	// and NOT a `sigprocmask` fence: a mask is per-thread and says nothing about
	// delivery to another thread, so it would have fenced nothing. What makes the
	// race benign is that the slot is a single un-tearable pointer - an in-flight
	// signal chains to the old target or the new one, and both are real handlers.
	const auto retarget = [this](int signo, void (*to)(int)) {
		_chain[signo].store(to, std::memory_order_relaxed);
	};

	// The caught set: ours to take unless the kernel says otherwise. Rules 1-4a
	// on `reassert` in the header, in the order they are written there.
	const auto catch_it = [&](int signo, int flags) {
		struct sigaction current{};
		if (::sigaction(signo, nullptr, &current) != 0) {
			complete = false;
			return;
		}
		switch (kind_of(current)) {
			case disposition_kind::ours:
				return;  // rule 1: held already, and self-chaining excluded here
			case disposition_kind::ignored:
				return;  // rule 3: the newest ignore stands, whoever set it
			case disposition_kind::defaulted:
			case disposition_kind::foreign:
				// Rule 2 and rule 4a, and they are one line because
				// `chain_target_of` already answers both: a default resolves to
				// null (nothing to call), a real handler to itself (take it AND
				// call through).
				save_once(signo, current);
				retarget(signo, chain_target_of(current));
				break;
		}
		struct sigaction action{};
		if (signo == SIGINT) {
			action.sa_sigaction = &interrupt_handler;
			flags |= SA_SIGINFO;
		} else {
			action.sa_handler = &fish_style_handler;
		}
		sigemptyset(&action.sa_mask);
		action.sa_flags = flags;
		if (::sigaction(signo, &action, nullptr) != 0)
			complete = false;
	};

	// The ignored set: SIG_DFL is the ONLY thing here that is ours to overwrite.
	// An inherited ignore is rule 3 and a user's `trap` is rule 4b, and both come
	// out the same way - we stand aside. The hub never consumed these signals, so
	// there is nothing to chain and `_chain` stays empty for them.
	const auto ignore_it = [&](int signo) {
		struct sigaction current{};
		if (::sigaction(signo, nullptr, &current) != 0) {
			complete = false;
			return;
		}
		if (kind_of(current) != disposition_kind::defaulted)
			return;
		save_once(signo, current);
		struct sigaction action{};
		action.sa_handler = SIG_IGN;
		sigemptyset(&action.sa_mask);
		if (::sigaction(signo, &action, nullptr) != 0)
			complete = false;
	};

	// SIGINT WITHOUT SA_RESTART. The whole point: a `poll` blocked in the middle
	// of a turn must be interrupted so Ctrl-C becomes an event now rather than
	// whenever the next key happens to arrive.
	catch_it(SIGINT, 0);
	// SIGCHLD WITH SA_RESTART: "we want SIGCHLD to not interrupt restartable
	// syscalls" (fish `signal.cpp`). The reap is the shell's own, on this same
	// thread, and there is nothing here that a child exiting should tear.
	catch_it(SIGCHLD, SA_RESTART);
	catch_it(SIGWINCH, SA_RESTART);
	// SIGHUP only where the shell records it (#460), for the wake: a poll that
	// has nothing else to say must hear that the shell is to leave.
	struct sigaction hangup{};
	if (::sigaction(SIGHUP, nullptr, &hangup) == 0 && runtime::records_hangup(hangup))
		catch_it(SIGHUP, 0);

	// "We are a shell, we know what is best for the user" (fish) - but only over
	// the default. SIGTTOU and SIGTTIN also go through tty.h's
	// `ignore_background_write_signals`, because they must be ignored before a
	// mode change even in a process that never installed a hub.
	ignore_it(SIGPIPE);
	ignore_it(SIGQUIT);
	ignore_it(SIGTSTP);
	ignore_it(SIGTTOU);
	ignore_it(SIGTTIN);

	return complete;
}

void signal_hub::uninstall() noexcept {
	if (!_installed)
		return;
	runtime::g_prompt_wake = -1;
	for (int signo = 1; signo < kMaxTrackedSignal; ++signo) {
		// THE ENTRY-TIME DISPOSITION, not the newest one. A signal never taken -
		// an inherited SIG_IGN, a user's `trap` on the ignored set - has no
		// `_saved_valid` and is correctly left exactly as it is.
		if (_saved_valid[signo]) {
			::sigaction(signo, &_saved[signo], nullptr);
			_saved_valid[signo] = false;
		}
		// The chain goes with it: our handler is unpublished by the line above,
		// so nothing can be reading this any more.
		_chain[signo].store(nullptr, std::memory_order_relaxed);
	}
	if (g_installed_hub == this)
		g_installed_hub = nullptr;
	_installed = false;
}

// ---------------------------------------------------------------------------
// event_loop
// ---------------------------------------------------------------------------

event_loop::event_loop(loop_fds fds, loop_options options)
	: _fds(fds),
	  _options(std::move(options)),
	  _terminal(fds.input),
	  _decoder(_options.escape_timeout),
	  _blitter(_pool, _options.capabilities),
	  // THE SCHEDULER (#202). `watchdog_action::log` for a shell - a frozen prompt
	  // is bad and a dead prompt is worse - and the default stack size, which is
	  // 512 KB and 1 MB under ASan: two fibers is one or two megabytes of reserved
	  // address space, committed on touch.
	  _sched(fiber::scheduler_options{0, std::chrono::milliseconds{50},
	                                  _options.watchdog}) {
	// The signal topic always exists, even in a loop that never installs a
	// handler: `stop()` rings its pipe to wake a poll that has nothing else to
	// say, and a test delivers to it through `deliver()`. Only `install()` is
	// process-global.
	_own_signals.emplace();
	_signals = &*_own_signals;

	// Capacity taken once, so a warm turn allocates nothing. The numbers are the
	// shapes of the thing, not tuning: one read of a terminal, a handful of
	// events per turn, one message per attached topic.
	_read_buffer.reserve(4096);
	_events.reserve(16);
	_carried_events.reserve(16);
	_signal_numbers.reserve(8);
	_out.reserve(4096);
	_accepted.reserve(256);

	install_fork_child_detection();

	// ASKED ONCE (#264), and of the kernel only where it has an opinion: macOS
	// answers without a syscall. A loop that does not own a terminal pushes
	// nothing back and reads as it always has, unless a test asks.
	_per_byte_reads = _options.per_byte_reads
	                  || (_options.manage_terminal && !input_push_back_permitted());

	// THE ENVIRONMENT'S ANSWER (#410) until the probe's: a handful of `getenv`s.
	if (_options.manage_terminal)
		_caps = terminal_caps::from_environment([](const char* name) { return ::getenv(name); });

	// THE POPUP'S SAVE-UNDER (#406), AUTOMATIC AND WITHOUT A SETTING: a Rex
	// terminal under a loop that owns its terminal. The candidate check is two
	// `getenv`s and a `stat`; the block is confirmed to be this terminal at the
	// first read, and any failure turns the path off for the session, quietly.
	// The host is the caps' (#410): no other terminal pays the candidate check.
	if (_options.manage_terminal && _caps.host == terminal_host::rex) {
		rex::rex_environment where;
		const rex::rex_presence found = rex::detect_rex(
			[](const char* name) -> const char* { return ::getenv(name); }, where);
		if (found == rex::rex_presence::usable) {
			// Every wait the client makes parks the save-under fiber.
			const rex::unix_transport::wait_fn wait = [](void* context, int fd, int ms) noexcept {
				event_loop& self = *static_cast<event_loop*>(context);
				if (self._save_under_cancel)
					return false;
				if (fd >= 0) {
					const int one[1] = {fd};
					self.await_deadline(ms, std::span<const int>{one, 1});
				} else {
					self.await_deadline(ms);
				}
				return !self._save_under_cancel;
			};
			install_save_under(tl::make_unique<rex::save_under>(
				tl::make_unique<rex::unix_transport>(wait, this), where,
				static_cast<std::int64_t>(::getpid()), &event_loop::save_under_write, this));
		} else if (found != rex::rex_presence::absent) {
			LESH_LOG(log::level::debug, log::category::render,
			         "rex: not reading the screen back (%d)", static_cast<int>(found));
		}
	}
}

event_loop::~event_loop() {
	give_stdin_back();
	if (_null_input >= 0)
		(void)::close(_null_input);
	if (_said >= 0)
		(void)::close(_said);
	if (_own_input >= 0) {
		// The terminal's own destructor still has modes to put back.
		_terminal.go_through(STDIN_FILENO);
		(void)::close(_own_input);
	}
	// ONE THING TO DO, AND IT IS NOT OPTIONAL. v1 has no cancellation by
	// destruction: `~scheduler` unmaps a parked fiber's stack WITHOUT unwinding
	// it, so anything that stack owned is lost - and the one thing a reactor's
	// stack always owns mid-compute is the snapshot's buffer, which
	// `run_reactor_here` moved into the token and has not yet moved back. A loop
	// destroyed with a fiber suspended inside a `$PATH` walk would therefore leak
	// it, and `FiberLsanPositiveControl` is the proof that LeakSanitizer sees
	// exactly this shape. So every emitter is superseded and run out to its next
	// cancellation poll first, which is where it abandons the walk and parks back
	// on `recv` owning nothing.
	//
	// AND THE EXECUTION FIBER CANNOT BE DRAINED THAT WAY (#211 §4.1), because a
	// command has no cancellation poll to abandon at. What holds for it is the
	// stronger statement: `run_the_line` does not return until the status is back,
	// so by the time anybody can destroy this loop the fiber is parked on its inbox
	// owning nothing. Asserted rather than trusted - the abandoned case leaked the
	// executor's frames, its redirection fds and its child, and left no mark.
	LESH_ASSERT(!has_execution_fiber_mid_command()
	            && "a loop destroyed with a command still on the execution fiber");
	drain_emitters();
	// AND A SCREEN READ IN FLIGHT (#406) owns its connections' buffers on the
	// save-under fiber's stack: every wait is told to give up, the one it is in
	// is ended (a deadline wait is over when a signal is counted), and the
	// fiber runs out to its park owning nothing.
	if (_save_under_fiber != nullptr && !_save_under_parked) {
		_save_under_cancel = true;
		if (_sched.group_parked(group_index(fiber_group::save_under)))
			(void)_sched.resume_group(group_index(fiber_group::save_under));
		for (int i = 0; i < 64 && !_save_under_parked; ++i) {
			++_signals_drained;
			service_awaits();
			(void)_sched.tick(group_mask(fiber_group::save_under));
		}
	}
}

// ---------------------------------------------------------------------------
// The popup's save-under (#406)
// ---------------------------------------------------------------------------

void event_loop::install_save_under(tl::unique<rex::save_under> made) noexcept {
	_save_under = std::move(made);
	// The same bracket as every other frame (#411), by the one flag.
	if (_save_under)
		_save_under->bracket_with(&_terminal.synchronized());
}

void event_loop::save_under_write(void* context, std::string_view bytes) noexcept {
	event_loop& self = *static_cast<event_loop*>(context);
	if (self._fds.output >= 0)
		(void)write_all(self._fds.output, bytes);
}

void event_loop::save_under_body(fiber::scheduler& on, void* userdata) {
	event_loop& self = *static_cast<event_loop*>(userdata);
	for (;;) {
		if (!self._save_under_cancel && self._save_under && self._save_under->owed())
			self._save_under->work(self._pool);
		self._save_under_parked = true;
		on.park();
		self._save_under_parked = false;
	}
}

void event_loop::wake_save_under() {
	if (!_save_under || _phase != phase::editing || _picking)
		return;
	if (_sched.group_parked(group_index(fiber_group::save_under)))
		(void)_sched.resume_group(group_index(fiber_group::save_under));
	if (_save_under_fiber == nullptr) {
		_save_under_fiber = &_sched.spawn(&event_loop::save_under_body, this, "save-under",
		                                  group_index(fiber_group::save_under));
		return;
	}
	if (_save_under_parked && _save_under_fiber->parked())
		_sched.wake(*_save_under_fiber);
}

void event_loop::consider_save_under() {
	if (!_save_under || !_have_previous || _phase != phase::editing || _picking
	    || _registry == nullptr || !_registry->completion.expects_popup())
		return;
	_save_under->note_frame(_frame_top, _previous.screen.cursor().row, _state.columns, _state.rows);
	// The tallest popup with its border: a frame with fewer rows under it than
	// that is one a popup would not fit below.
	const auto popup_rows =
		static_cast<std::uint16_t>(_registry->completion.popup.max_height + 2);
	if (_save_under->wants_snapshot(_previous.screen.rows(), popup_rows))
		_save_under->owe_snapshot(popup_rows);
	// And a read left in flight by the last command runs out now, so the next
	// can start.
	if (_save_under->busy())
		wake_save_under();
}

void event_loop::paint_save_under(const leshper::layout& desired) {
	_save_under->note_frame(_frame_top, desired.screen.cursor().row, _state.columns, _state.rows);
	const leshper::surface* over =
		desired.popup_over ? &desired.panels[desired.popup_slot] : nullptr;
	if (over == nullptr && !_save_under->shown())
		return;
	_out.clear();
	const bool verify = _save_under->paint(over, desired.popup_rect.column, _blitter, _pool, _out);
	if (!_out.empty() && _fds.output >= 0)
		(void)write_all(_fds.output, _out);
	if (verify)
		wake_save_under();
}

void event_loop::settle_save_under() {
	if (!_save_under)
		return;
	if (_save_under->shown()) {
		_out.clear();
		(void)_save_under->paint(nullptr, 0, _blitter, _pool, _out);
	}
	// Only a snapshot in flight, for a prompt that is ending, is dropped. So is
	// a verification asked for from a fiber's stack (a bound function's frame
	// erase on the execution fiber): the scheduler is driven from the host
	// only, so the rows go back without it.
	if (!_save_under->closing() || _sched.current() != nullptr) {
		if (_save_under->busy() || _save_under->closing()) {
			_out.clear();
			_save_under->abandon(_out);
			if (!_out.empty() && _fds.output >= 0)
				(void)write_all(_fds.output, _out);
		}
		return;
	}
	// THE VERIFICATION, DRIVEN HERE: the line's newline must not go out before
	// the rows under the popup are back, and the fiber's waits are answered by
	// this loop's poll, which is not turning. So it is turned by hand, for the
	// fiber's group and its waits alone, for at most the read's budget.
	wake_save_under();
	const clock::time_point give_up = clock::now() + _save_under->verify_budget
	                                  + std::chrono::milliseconds{50};
	while (_save_under->busy() && clock::now() < give_up) {
		(void)_sched.tick(group_mask(fiber_group::save_under));
		if (!_save_under->busy())
			break;
		std::array<struct pollfd, kMaxAwaits * runtime::cooperation::kMaxWakeDescriptors> set{};
		nfds_t count = 0;
		for (std::size_t i = 0; i < _await_count; ++i)
			for (const int fd : _awaits[i]->fds)
				if (fd >= 0 && count < set.size())
					set[count++] = pollfd{fd, POLLIN, 0};
		(void)::poll(set.data(), count, 5);
		service_awaits();
	}
	if (_save_under->busy() || _save_under->closing()) {
		_out.clear();
		_save_under->abandon(_out);
		if (!_out.empty() && _fds.output >= 0)
			(void)write_all(_fds.output, _out);
	}
}

void event_loop::attach_registry(leshper::registry& reg) noexcept {
	_registry = &reg;
	_editor_console.set_stack(reg.pushed);
	note_terminal_colors();
}

void event_loop::attach_shell(shell_side& shell, const leshper::host* host,
                             shell_executing_flag* executing,
                             const shell_knowledge* knowledge) noexcept {
	_shell = &shell;
	_shell_host = host;
	_executing = executing != nullptr ? executing : &_own_executing;
	_shell_knowledge = knowledge;
	_theme_seen_valid = false;
	_chrome_seen_valid = false;
}

void event_loop::attach_signals(signal_hub& hub) noexcept {
	_signals = &hub;
	_resizes_seen = hub.resize_count();
}

bool event_loop::attach_watch(int fd, void (*on_readable)(void* userdata),
                              void* userdata) noexcept {
	// BOTH OR NEITHER. A descriptor with no hook would be polled forever and
	// never consumed, which is the spin this topic's whole contract is about.
	if (fd < 0 || on_readable == nullptr) {
		detach_watch(userdata);
		return false;
	}
	// The consumer's own slot first - a re-target replaces in place - and only
	// then a free one, so a consumer can never hold two.
	watch_registration* free_slot = nullptr;
	for (watch_registration& slot : _watches) {
		if (slot.fd >= 0 && slot.userdata == userdata) {
			slot.fd = fd;
			slot.hook = on_readable;
			return true;
		}
		if (slot.fd < 0 && free_slot == nullptr)
			free_slot = &slot;
	}
	if (free_slot == nullptr)
		return false;
	*free_slot = watch_registration{fd, on_readable, userdata};
	return true;
}

void event_loop::detach_watch(const void* userdata) noexcept {
	for (watch_registration& slot : _watches)
		if (slot.fd >= 0 && slot.userdata == userdata)
			slot = watch_registration{};
}

int event_loop::watch_fd(const void* userdata) const noexcept {
	for (const watch_registration& slot : _watches)
		if (slot.fd >= 0 && slot.userdata == userdata)
			return slot.fd;
	return -1;
}

std::size_t event_loop::watch_count() const noexcept {
	std::size_t count = 0;
	for (const watch_registration& slot : _watches)
		count += slot.fd >= 0 ? 1 : 0;
	return count;
}

// ---------------------------------------------------------------------------
// The read entry
// ---------------------------------------------------------------------------

void event_loop::refresh_size_from_terminal() {
	const terminal_size size = _terminal.size();
	if (size.columns == _state.columns && size.rows == _state.rows)
		return;
	_state.columns = size.columns;
	_state.rows = size.rows;
	// A different size means the previous surface is a different shape, and
	// #112's `update` refuses two surfaces of different sizes anyway.
	_have_previous = false;
	_needs_render = true;
}

void event_loop::take_terminal() {
	if (!_options.manage_terminal)
		return;
	// SIGTTOU first, always, and before anything that could stop us.
	ignore_background_write_signals();
	// EVERY TIME (fish #9181): "a command we ran when job control was disabled
	// nevertheless stole the tty from us ... So just unconditionally reclaim the
	// tty." Except from the shell above this one: see `take_back` (#454).
	const tty_transfer took = _terminal.reclaim();
	if (took == tty_transfer::not_ours || took == tty_transfer::failed)
		LESH_LOG(log::level::warn, log::category::loop,
		         "could not reclaim the terminal (%d)", static_cast<int>(took));
}

void event_loop::start_job_control() {
	if (!_options.manage_terminal)
		return;
	const int fd = _fds.input;
	if (!wait_for_foreground(fd))
		LESH_LOG(log::level::warn, log::category::loop,
		         "the terminal is another group's and this one cannot be stopped");
	ignore_background_write_signals();
	struct sigaction ignore{};
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	(void)::sigaction(SIGTSTP, &ignore, nullptr);
	_original_group = take_own_process_group(fd);
	take_terminal();
}

void event_loop::end_job_control() {
	if (!_options.manage_terminal)
		return;
	give_back_process_group(_fds.input, std::exchange(_original_group, 0));
}

void event_loop::want_event_modes() noexcept {
	// MODE 2031 (#410) only while a `color_scheme` handler listens: one flag
	// test otherwise, and nothing written.
	// And while the theme is made from the terminal's colours, on a terminal
	// that said it reports a switch (#409): the switch asks them again.
	(void)_terminal.set_mode(terminal_mode::color_scheme_reports,
	                         (_shell != nullptr && _shell->terminal_hooked(LESH_HOOK_COLOR_SCHEME))
	                             || theme_follows_scheme());
	// MODE 1004 likewise, for a `focus` handler or for `notify` on a host
	// that does not decide the focus itself (#409), unless the terminal said
	// it has no such mode.
	(void)_terminal.set_mode(terminal_mode::focus_reporting,
	                         ((_shell != nullptr && _shell->terminal_hooked(LESH_HOOK_FOCUS))
	                          || notify_wants_focus())
	                             && _caps.focus_reporting != capability::no
	                             && _options.terminal.protocols);
}

void event_loop::apply_protocols(bool repaint) noexcept {
	// THE OFF SWITCH (#410), `lesh.terminal{ protocols = false }`: read at
	// every read entry and after every batch of replies, so turning it off at
	// the prompt takes 2026 and 2027 back from the next frame on. Off, the
	// probe asks only the kitty question, nothing is synchronized, mode 2027
	// is never set and the widths are the cluster ones lesh used before it
	// asked (`grapheme_mode{}`). 1004 is `want_event_modes`'s, OSC 52
	// `write_clipboard`'s and OSC 8 the layout's (`layout_input::links`).
	const bool on = _options.terminal.protocols;
	_terminal.set_capability_probe(on);
	_terminal.synchronized_output_reported(on && _decoder.synchronized_output());
	const ui::grapheme_mode graphemes =
		on ? ui::grapheme_mode_for(_decoder.replies().mode(leshper::probed_mode::grapheme_clusters))
		   : ui::grapheme_mode{};
	(void)_terminal.set_mode(terminal_mode::grapheme_clusters, graphemes.set);
	if (graphemes.clusters != _terminal_clusters) {
		_terminal_clusters = graphemes.clusters;
		if (repaint)
			repaint_in_place();
	}
}

void event_loop::enter_read() {
	if (_options.manage_terminal) {
		take_terminal();
		// THE KITTY QUERY (#278), at the first prompt and never again - written
		// by this `enter_raw` - and NOT WAITED FOR: the answer comes back as
		// input and `drain_tty` hands it to the terminal, which pushes the flags
		// the moment it hears yes. A terminal that never answers costs this one
		// write and nothing else. The bound is only for a command accepted before
		// the answer is in - see `settle_keyboard_query`.
		//
		// THE TERMINAL'S COLOURS (#381 follow-up) ride the same write: OSC 10
		// and 11 always, the palette's OSC 4 only when the theme derives from
		// a slot - decided here, from the theme as the startup files left it,
		// and asked once a session at most. Never waited for either.
		if (_registry != nullptr) {
			refresh_theme();
			if (_theme.wants_palette())
				(void)_terminal.request_palette_query();
		}
		want_event_modes();
		apply_protocols(false);
		const unsigned queried = _terminal.query_writes();
		const bool asking = _terminal.request_keyboard_query();
		_terminal.enter_raw();
		if (_terminal.query_writes() != queried)
			_decoder.expect_replies();
		if (asking)
			_keyboard_query_deadline = clock::now() + kKeyboardQueryBound;
	}

	// #98 decision 6: the winsize is re-queried at EVERY read start, which is
	// what makes a resize missed during a command impossible rather than
	// handled. The SIGWINCH counter is realigned here for the same reason.
	// THE COUNTER ONLY, AND NO `sigaction` (#142). Re-asserting the dispositions
	// belongs to the shell side of the ui layer (`ui/session.cpp`), so the `trap`
	// builtin and the hub have ONE writer between them; the loop only READS it.
	if (_signals != nullptr)
		_resizes_seen = _signals->resize_count();
	// The first prompt's frame row (#381, B15); `start_line_mode` asks for
	// every prompt after it.
	_frame_top = leshper::no_frame_top;
	_position_asked = false;
	_ask_position = _options.manage_terminal && _registry != nullptr
	                && _registry->completion.expects_popup();
	_position_tried = _ask_position;
	refresh_size_from_terminal();
	// THE TERMINAL INTEGRATION (#405): a terminal this loop manages, and one
	// that is a terminal - never a pipe a test drives.
	_integrate = _options.manage_terminal && _fds.output >= 0 && _terminal.is_terminal();
	// The marks' `aid`: this shell's pid, the process that paints the prompt.
	_aid.clear();
	if (_integrate)
		_aid.append(tl::decimal{static_cast<long long>(::getpid())}.view());
	begin_prompt_integration();
	if (_save_under)
		_save_under->new_prompt();
	_needs_render = true;
}

void event_loop::begin_prompt_integration() {
	_integration_owed.clear();
	if (!_integrate)
		return;
	const lua::terminal_settings& want = _options.terminal;
	// D for the command the last prompt ran - bare when it ran none - and
	// nothing before the first prompt, which follows no command.
	if (want.marks && _prompted)
		terminal_integration::append_command_end(_integration_owed, _command_ran, _command_status,
		                                           std::string_view{_aid.data(), _aid.size()});
	_command_ran = false;
	_prompted = true;
	if (want.cwd)
		append_cwd(_integration_owed);
	// #409's: Rex's status, the progress bar down, the resume record.
	append_prompt_signals(_integration_owed, std::exchange(_line_ran, false), _command_status);
	if (want.title && _shell_knowledge != nullptr) {
		std::string_view pwd;
		std::string_view home;
		if (_shell_knowledge->variable("PWD", pwd) && !pwd.empty()) {
			if (!_shell_knowledge->variable("HOME", home))
				home = {};
			terminal_integration::append_directory_title(_integration_owed, pwd, home);
		}
	}
}

std::string_view event_loop::hostname() {
	if (_hostname.empty()) {
		char name[256] = {};
		if (::gethostname(name, sizeof name - 1) != 0 || name[0] == '\0')
			std::strcpy(name, "localhost");
		_hostname.assign(std::string_view{name});
	}
	return _hostname;
}

void event_loop::append_cwd(tl::small_string& out) {
	std::string_view pwd;
	if (_shell_knowledge == nullptr || !_shell_knowledge->variable("PWD", pwd) || pwd.empty())
		return;
	terminal_integration::append_cwd(out, hostname(), pwd);
}

void event_loop::report_directory(std::string_view pwd) noexcept {
	if (!_integrate || !_options.terminal.cwd || _fds.output < 0 || pwd.empty())
		return;
	tl::small_string bytes;
	terminal_integration::append_cwd(bytes, hostname(), pwd);
	write_all(_fds.output, bytes);
}

void event_loop::leave_read() {
	settle_save_under();
	// #152: THE PARENT'S PROMPT STARTS AT COLUMN 0. fish and zsh both move to a
	// fresh line on their way out; zsh's inverse `%` marker is what a shell that
	// does not looks like from the outside, and it is what the owner saw.
	//
	// A CHECK, NOT A GUESS. The last layout knows which cell the terminal's
	// cursor is parked on - `screen.cursor()` is the placement the blitter
	// honoured - so the newline is written exactly when the cursor is not at the
	// left edge. When there is no live layout there is nothing to move and
	// nothing is written: an accepted `exit` took that path, where
	// `accept_current_line` wrote the newline before the command ran and dropped
	// `_have_previous` on the way, and painted nothing after it.
	//
	// Before `leave_raw`, because until it returns the terminal is still the
	// loop's - the byte goes out the way every other byte the terminal receives
	// does (#98).
	//
	// Below the WHOLE frame (#462): a hint or a panel may be open under the line,
	// and it goes first.
	if (_have_previous)
		settle_line(false);
	if (_have_previous && _previous.screen.cursor().column != 0 && _fds.output >= 0)
		write_all(_fds.output, "\r\n");
	// The terminal's own cursor shape back (#405), for whatever runs next: the
	// mode stack's restore carries it, in `leave_raw`'s one write (#410).
	if (_options.manage_terminal)
		_terminal.leave_raw();
	// The bytes still held belong to whoever has the terminal next (#111's
	// `reset` exists for exactly this).
	_decoder.reset();
}

// ---------------------------------------------------------------------------
// Timeout
// ---------------------------------------------------------------------------

int event_loop::poll_timeout_ms() const noexcept {
	std::optional<clock::time_point> soonest = _decoder.deadline();
	for (const timer_due& armed : _timers) {
		if (!soonest.has_value() || armed.due < *soonest)
			soonest = armed.due;
	}
	// A RUNNABLE REACTOR IS A ZERO TIMEOUT (#202, and the owner's tick: "if no new
	// keys arrived, tick them"). A fiber that has yielded mid-walk is work this
	// loop owes, so the poll must not sleep on top of it - it asks the terminal
	// what is there and comes straight back to the slice. With nothing runnable
	// the loop blocks exactly as it always did.
	if (_sched.runnable(sliced_lanes))
		return 0;
	// WHILE A COMMAND RUNS THERE IS NO CLOCK (#208) - BUT THE COMMAND'S OWN. The
	// timer topic is out of the turn - a timer would dispatch an action into an
	// editor with no terminal - and the decoder's ESC deadline belongs to bytes
	// nothing is reading. What is left to wait for is the signal topic (the
	// SIGCHLD that ends the wait), the watch, and any wait that has a due instant
	// of its own (#179: `tail -f`'s interval), which is the one clock a command
	// may bring with it.
	// A PICK BRINGS THE ESC DEADLINE BACK (#251) and nothing else: its keys are
	// decoded, and a lone Esc that closes it must resolve on time.
	if (_phase == phase::executing)
		soonest = _picking ? _decoder.deadline() : std::nullopt;
	// And a resume owed at the prompt is work for this turn.
	if (_lua_resumes_owed != 0 && _phase == phase::editing && !_picking)
		return 0;
	// So is a terminal event owed (#410).
	if (terminal_events_owed() && _phase == phase::editing && !_picking)
		return 0;
	// A LUA TASK ASLEEP (#261) wakes at the prompt only, like a timer; a job's
	// callback owed is work for this turn there.
	if (_phase == phase::editing && !_picking) {
		if (const lua::key_bindings* const tasks = lua_bindings(); tasks != nullptr)
			if (const auto due = tasks->next_due(); due.has_value() && (!soonest || *due < *soonest))
				soonest = due;
		if (const lua::jobs* const jobs = lua_jobs(); jobs != nullptr && jobs->owed())
			return 0;
	}
	// THE REACTORS' RERUNS (#424), at the prompt only, as a timer: ONE deadline
	// for all of them, and none at all - not a comparison more - when no reactor
	// asked. A `lesh_reactor_wake` not yet taken is work for this turn.
	if (const auto due = leshper::keymap_deadline(_state);
	    due.has_value() && _phase == phase::editing && !_picking && (!soonest || *due < *soonest))
		soonest = due;
	if (_phase == phase::editing && !_picking) {
		// Half a key puts the popup off until the decoder's own deadline, above.
		if (_popup_due.has_value() && !_decoder.deadline().has_value()
		    && (!soonest.has_value() || *_popup_due < *soonest))
			soonest = _popup_due;
		if (_completion_due.has_value() && !_decoder.deadline().has_value()
		    && (!soonest.has_value() || *_completion_due < *soonest))
			soonest = _completion_due;
		if (_registry != nullptr && _registry->reactor_wakes != _reactor_wakes_seen)
			return 0;
		if (_reactor_wake_next != 0) {
			const clock::time_point due = instant_of_tick(_reactor_wake_next);
			if (!soonest.has_value() || due < *soonest)
				soonest = due;
		}
	}
	// A JOB'S DEADLINE (#261), in every phase, as a run's is.
	if (const lua::jobs* const jobs = lua_jobs(); jobs != nullptr && jobs->active() != 0)
		if (const auto due = jobs->deadline(); due.has_value() && (!soonest || *due < *soonest))
			soonest = due;
	if (_aside.active())
		if (const auto due = _aside.deadline(); due.has_value() && (!soonest || *due < *soonest))
			soonest = due;
	for (std::size_t i = 0; i < _await_count; ++i) {
		const clock::time_point due = _awaits[i]->due;
		if (due != clock::time_point::max() && (!soonest.has_value() || due < *soonest))
			soonest = due;
	}
	if (runtime::next_scheduled != 0 && may_run_scheduled()) [[unlikely]] {
		timespec wall{};
		(void)::clock_gettime(CLOCK_REALTIME, &wall);
		constexpr std::time_t kDay = 24 * 3600;
		const std::time_t seconds =
			std::clamp<std::time_t>(runtime::next_scheduled - wall.tv_sec, 0, kDay);
		auto at = clock::now() + std::chrono::seconds{seconds};
		if (seconds != 0)
			at -= std::chrono::duration_cast<clock::duration>(std::chrono::nanoseconds{wall.tv_nsec});
		if (!soonest.has_value() || at < *soonest)
			soonest = at;
	}
	if (!soonest.has_value())
		return -1;  // nothing waits on time; block until a topic speaks

	const clock::time_point now = clock::now();
	if (*soonest <= now)
		return 0;
	const auto left =
		std::chrono::duration_cast<std::chrono::milliseconds>(*soonest - now).count();
	// CLAMPED to what `poll` takes: a far timer wakes the loop early, and the
	// turn it wakes recomputes from the same deadline.
	if (left >= std::numeric_limits<int>::max())
		return std::numeric_limits<int>::max();
	// Rounded UP: a timeout that expires a fraction of a millisecond early makes
	// `expire()` decline (it re-checks `now`) and the loop spin.
	return static_cast<int>(left) + 1;
}

// ---------------------------------------------------------------------------
// The turn
// ---------------------------------------------------------------------------

turn_result event_loop::turn() {
	// THE REGISTRY'S QUEUE BEFORE THE DEADLINE (#168). A timer armed while the
	// loop was not turning - the prompt's tick, rearmed by the shell side on its
	// way out of a command - has to be in the table before the poll timeout is
	// computed from it, or the wake it asked for waits on the next input instead.
	drain_registry_effects();
	return turn(poll_timeout_ms());
}

turn_result event_loop::turn(int timeout_ms) {
	turn_result result;
	_events.clear();
	// THE TYPE-AHEAD FIRST, and without waiting for the poll (#251's review):
	// keys read before a pick or a bound function took the terminal, which this
	// turn's reader owns now. Not during an ordinary command - the terminal is
	// the command's and these wait for the prompt after it.
	if (!_typeahead.empty() && (_phase != phase::executing || _picking)) {
		_events.swap(_typeahead);
		timeout_ms = 0;
	}
	_needs_render = false;
	if (trap_owed()) [[unlikely]]
		timeout_ms = 0;
	// A NEW LINE'S `zle-line-init` (#488): after its first frame, before a key.
	if (_init_hook_owed && (_phase == phase::editing || (_editing_value && _picking))) [[unlikely]] {
		_init_hook_owed = false;
		if (has_line_hook(hook_line_init)) {
			tl::vector<leshper::event> typed;
			typed.swap(_events);
			(void)run_line_hook(hook_line_init, {}, false);
			// A line that starts with text is drawn anew before a key.
			_redraw_hook_owed = has_line_hook(hook_line_pre_redraw) && !_state.buffer.text().empty();
			_events.insert(_events.end(), std::make_move_iterator(typed.begin()),
			               std::make_move_iterator(typed.end()));
			timeout_ms = 0;
		}
	}
	drain_registry_effects();

	// THE SIGNALS A COMMAND'S TURNS HELD BACK (#208), FIRST THING. Replayed here
	// rather than at `resume_after_execution` for a plain reason: a turn clears
	// `_events` before it does anything else, so an event pushed between turns
	// would be wiped. This is the same delivery the self-pipe byte used to make
	// on the first turn after a command - see `_deferred_signals`.
	if (_phase != phase::executing && !_deferred_signals.empty()) {
		for (const int signo : _deferred_signals) {
			LESH_LOG(log::level::debug, log::category::loop,
			         "topic=signal (deferred past a command) signo=%d", signo);
			if (signo == SIGHUP)
				_exiting = _hung_up = true;
			_events.push_back(leshper::signal_event{signo});
			_child_changed = _child_changed || signo == SIGCHLD;
		}
		_deferred_signals.clear();
	}

	// THE LEADING SLICES. Every emitter that was runnable when this turn began gets
	// one, BEFORE the terminal is polled - which is what continues a walk that
	// yielded at its last cancellation poll. `tick` bounds itself to the fibers
	// that were ready when it began, so a fiber woken by another fiber's slice
	// waits for the next turn and this call is bounded work.
	//
	// The events and the render a leading slice produces are this turn's: the walk
	// and the render below are after it, so a batch that lands here is applied and
	// painted without waiting for another poll.
	tick_fibers();

	int at = 0;
	int tty_at = -1, signal_at = -1;
	// Where each watch slot's descriptor landed in the poll set. A hook run
	// earlier in this turn may detach or re-target a later slot, so the drain
	// re-checks the slot against the descriptor that was polled.
	std::array<int, kMaxWatches> watch_at{};
	watch_at.fill(-1);
	const auto poll_on = [&](int fd) {
		_poll[static_cast<std::size_t>(at)].fd = fd;
		_poll[static_cast<std::size_t>(at)].events = POLLIN;
		_poll[static_cast<std::size_t>(at)].revents = 0;
		return at++;
	};
	// THE TTY TOPIC IS OUT WHILE A COMMAND RUNS (#208). The terminal is the
	// child's - the loop gave up the foreground group at `quiesce` - so reading it
	// would earn a SIGTTIN, and the bytes the user types belong to the command
	// and not to a line editor that is not on screen. The signal topic and the
	// watch stay in: the first is how the foreground wait ends, and a history
	// written by another shell is no less true during a command.
	// UNLESS A COMMAND IS PICKING (#251): `zi` took the terminal back for the
	// length of its list, and the keys are the picker's.
	if (_fds.input >= 0 && (_phase != phase::executing || _picking))
		tty_at = poll_on(_fds.input);
	if (_signals != nullptr)
		signal_at = poll_on(_signals->wakeup_fd());
	for (std::size_t i = 0; i < kMaxWatches; ++i)
		if (_watches[i].fd >= 0)
			watch_at[i] = poll_on(_watches[i].fd);
	// AND THEN THE FD INTERESTS (#209), WHICH ARE NOT TOPICS. A topic is a fixed
	// descriptor with a drain behind it; an interest is one fiber's question about
	// one descriptor, for the length of one wait, with nothing behind it at all -
	// the waiter's own `::read` is what consumes the bytes. Nearly always none, so
	// the fast path is the poll set this loop has always built.
	//
	// THIS IS ALSO HOW THE TTY GETS BACK IN WHILE A COMMAND RUNS. The topic above
	// is out during `executing` (#208) and `await_readable(0)` from the `read`
	// builtin puts the same descriptor here instead - polled, never drained.
	for (std::size_t i = 0; i < _await_count; ++i)
		for (const int fd : _awaits[i]->fds)
			if (fd >= 0)
				(void)poll_on(fd);
	// THE JOBS' PIPES (#261) - a `lesh.run`'s among them (#316) - polled and
	// never drained here, in every phase: whatever the poll says, `service`
	// below reads what is there and reaps what has ended, the SIGCHLD byte
	// waking the turn for the second.
	if (const lua::jobs* const jobs = lua_jobs(); jobs != nullptr && jobs->active() != 0)
		for (const lua::job_record& each : jobs->records()) {
			if (!each.in_use || each.over)
				continue;
			if (each.child.out_fd() >= 0)
				(void)poll_on(each.child.out_fd());
			if (each.child.err_fd() >= 0)
				(void)poll_on(each.child.err_fd());
			if (each.child.stdin_pending())
				_poll[static_cast<std::size_t>(poll_on(each.child.in_fd()))].events = POLLOUT;
		}
	if (_aside.active() && _aside.out_fd() >= 0)
		(void)poll_on(_aside.out_fd());
	// `zle -F`'s (#486), at the prompt only, and not in the middle of a key
	// sequence, which the handler's run would drop.
	const int descriptors_at = at;
	if (const auto watched = _editor_console.watches(); !watched.empty()) [[unlikely]]
		if (_phase == phase::editing && !_picking && !_decoder.pasting()
		    && !_decoder.deadline().has_value() && !_state.keymaps.holding() && _events.empty())
			for (std::size_t i = 0; i < std::min(watched.size(), kMaxDescriptorWatches); ++i)
				(void)poll_on(watched[i].fd);
	int descriptors = at - descriptors_at;
	// AND A POLL THAT HAS ALREADY FAILED KEEPS ONLY THE SIGNAL TOPIC (#211 §4.1).
	// One of the descriptors in the set has gone and the kernel does not say which;
	// the self-pipe is this process's own, and the SIGCHLD byte on it is the one
	// thing the foreground wait still needs. Narrowing rather than giving up is
	// what lets the turns go on until the command has finished.
	if (_poll_failed) {
		at = 0;
		descriptors = 0;
		tty_at = -1;
		watch_at.fill(-1);
		signal_at = _signals != nullptr ? poll_on(_signals->wakeup_fd()) : -1;
	}

	// AND THE CALLER'S TIMEOUT IS CLAMPED THE SAME WAY `poll_timeout_ms` IS
	// (#202). `turn()` computes its timeout and finds the zero there; `turn(ms)`
	// is what the tests and the paste path call, and a reactor mid-walk must not
	// be held behind somebody's 50 ms either.
	if (timeout_ms != 0 && _sched.runnable(sliced_lanes))
		timeout_ms = 0;

	const int ready = _fail_polls > 0 ? (--_fail_polls, errno = EBADF, -1)
	                                  : ready_now(_poll.data(), at, timeout_ms);
	if (ready < 0) {
		if (errno != EINTR) {
			// #128's trap 1: a non-EINTR poll error is the terminal having gone,
			// not something to retry. fish treats exactly this as "the tty has
			// been closed".
			LESH_LOG(log::level::error, log::category::loop, "poll failed: %s",
			         std::strerror(errno));
			// BUT IT DOES NOT LEAVE WHILE A COMMAND IS RUNNING (#211 §4.1).
			// Returning here used to hand control back to `accept_current_line`
			// with the execution fiber suspended inside `execute`, and the
			// destructor then unmapped that stack without unwinding it: the
			// executor's frames leaked, its redirection fds stayed open, its child
			// was orphaned and the executing flag was never lowered. The child
			// still exits and SIGCHLD still rings the self-pipe, so the loop keeps
			// turning on the signal topic alone (see the narrowing above) until the
			// status is back, and `run_the_line` leaves then.
			if (has_execution_fiber_mid_command()) {
				// STILL FAILING WITH THE SET ALREADY DOWN TO THE SELF-PIPE. There
				// is nothing left to wait on, so the turn sleeps for a slice
				// instead of spinning a core and the waiter table below does the
				// waiting by asking `waitpid` directly.
				if (_poll_failed)
					(void)::poll(nullptr, 0, kBlindWaitMs);
				_poll_failed = true;
			} else {
				_exiting = true;
				result.exiting = true;
				return result;
			}
		}
		// EINTR means a signal landed. The self-pipe has the byte; fall through
		// and drain the topics with everything marked not-ready, which the
		// signal drain does not need.
		for (int i = 0; i < at; ++i)
			_poll[static_cast<std::size_t>(i)].revents = 0;
	}
	result.timed_out = ready == 0;

	const leshper::input_instant now = clock::now();

	// TTY FIRST. fish's `readb` gives stdin explicit priority over its other two
	// descriptors - "This gives priority to the foreground" - and the ordering
	// is also what keeps a signal from tearing a multibyte sequence: the bytes
	// in hand are fed to the decoder before any injected event is appended, so a
	// half-read codepoint stays inside the decoder rather than having a resize
	// spliced through it.
	if (tty_at >= 0 && revents_of(_poll[static_cast<std::size_t>(tty_at)]) != 0) {
		drain_tty(now, result);
	}
	// The ESC disambiguation, whether or not anything arrived: `expire` re-reads
	// `now` and declines if the deadline has not passed, so an early wake cannot
	// resolve a sequence that is still legitimately in flight (#111). Nothing to
	// disambiguate while a command runs: `quiesce` reset the decoder and no byte
	// has reached it since.
	if (_phase != phase::executing || _picking)
		_decoder.expire(now, _events);

	if (signal_at >= 0
	    && (ready < 0 || revents_of(_poll[static_cast<std::size_t>(signal_at)]) != 0))
		drain_signal_topic(result);
	// EVERY WAIT'S OTHER HALF (#208, #209, one function since #211 §1.1). Whatever
	// made the poll come back - the SIGCHLD byte, a descriptor - this is where the
	// waits that are over are removed and their fibers woken. Guarded on the table
	// rather than on the phase, so a wait taken from anywhere is served the same
	// way, and costing one probe per outstanding wait per wake.
	if (_await_count != 0)
		service_awaits();
	// THE JOBS (#261), a `lesh.run` among them (#316): read and reaped in every phase, their callbacks run at
	// the prompt only - then the tasks whose wait is over, at the prompt only
	// too: a resume is an action, and no timer, sleep or job callback runs while
	// a command does.
	lua::jobs* const jobs = lua_jobs();
	if (jobs != nullptr && jobs->active() != 0)
		jobs->service();
	if (_aside.active() && _aside.service(_aside_outcome)) {
		_aside_done(_aside_userdata, _aside_outcome);
		// What it left to do need not wait for a frame.
		start_idle_work();
	}
	if (_phase == phase::editing && !_picking) {
		if (jobs != nullptr && jobs->owed()) {
			jobs->dispatch();
			if (_lua_requested)
				start_lua_runs();
		}
		if (lua::key_bindings* const tasks = lua_bindings(); tasks != nullptr && tasks->dormant() != 0)
			_lua_resumes_owed += tasks->wake(now);
	}
	owe_lua_resumes();
	// AND NO TIMERS WHILE A COMMAND RUNS. A timer expiring here would dispatch an
	// action into an editor that has no terminal; the arming survives, and the
	// first turn after `resume_after_execution` fires whatever is due.
	if (_phase != phase::executing)
		fire_timers(now, result);
	// AND THE REACTORS' RERUNS (#424), at the prompt only. A send here wakes the
	// fiber, and the trailing slice below runs it: the frame lands in this turn.
	if (_phase == phase::editing && !_picking) {
		// A key sequence nothing more came for (#486), after the keys.
		if (const auto due = leshper::keymap_deadline(_state);
		    due.has_value() && *due <= now && _events.empty() && !keys_waiting())
			_events.push_back(leshper::timer_fired{leshper::k_keys_waited, 0});
		fire_reactor_wakes(now);
		if (_popup_due.has_value())
			fire_popup_pause(now, result);
		if (_completion_due.has_value())
			fire_waiting_completion(now, result);
	}
	// LAST, AND IT PRODUCES NO EVENT. Everything above turns a descriptor into
	// something the editor sees; the watch turns one into a fact about a file the
	// editor has never heard of. Last because it is the least urgent thing in a
	// turn - a history that is one turn out of date is a history that is one turn
	// out of date - and because running it after the drains means the view it
	// swaps in is the one the events below will read.
	//
	// IN SLOT ORDER, one hook per readable consumer, each told nothing about the
	// others (#247).
	for (std::size_t i = 0; i < kMaxWatches; ++i) {
		const int polled = watch_at[i];
		if (polled >= 0 && revents_of(_poll[static_cast<std::size_t>(polled)]) != 0)
			drain_watch_topic(i, _poll[static_cast<std::size_t>(polled)].fd, result);
	}

	// Before the walk, and only with nothing to walk: the handler's turns clear
	// `_events`. What was typed is walked first and the descriptor is still
	// readable then.
	if (descriptors != 0 && _events.empty() && !_exiting) [[unlikely]]
		run_descriptor_handlers(descriptors_at, descriptors);
	// A TRAP, as in zsh at once and not with the next command (#488). Behind the
	// keys that came first, which are walked in this turn.
	if (_events.empty() && !_exiting && trap_owed()) [[unlikely]] {
		_job_ended = false;
		run_bound_function(leshper::run_shell_function{tl::small_string{kTraps}, _state.gen});
	}
	if (runtime::next_scheduled != 0 && _events.empty() && !_exiting && may_run_scheduled()) [[unlikely]]
		run_scheduled();

	// SWAPPED OUT BEFORE THE WALK, the way `drain_registry_effects` does it
	// (#162). `handle` PUSHES onto `_events` - the shell reactor's `worker_result`
	// does it from inside `notify_reactors`, and a shell message drained inside a
	// blocked `wait_on_shell` was the case that found it - and a range-for over
	// the vector being appended to reads freed memory the moment the push
	// reallocates: a heap-use-after-free ASan catches. The push lands in the
	// emptied `_events` now and the outer pass picks it up, so nothing is dropped
	// and nothing dangles.
	// AND THE TRAILING SLICES, BETWEEN THE TWO WALKS (#202). The owner asked for
	// "reactor slices before and after the UI part"; the record adds that whatever
	// a trailing slice emits may land on the next (immediate) turn. It lands on
	// THIS one, and the reason is not ambition: `turn` clears `_events` and
	// `_needs_render` at the top, so a `worker_result` pushed after the last walk
	// and a repaint asked for after the last render would BOTH be dropped rather
	// than deferred. Walking once more after the slices is three lines and keeps
	// #201's property - the highlight lands in the turn that produced the
	// keystroke, one paint where there used to be two.
	// A NESTED PICK'S TURN WALKS ITS OWN VECTOR (#251). It runs from inside
	// the outer walk - the line that ran `zi` was accepted by an event of it -
	// and swapping `_carried_events` here would free what that walk is reading.
	tl::vector<leshper::event>& carried = _walk_depth == 0 ? _carried_events : _nested_events;
	// A function that runs inside a nested read turns the loop too, and with
	// nothing to walk: what is typed waits.
	LESH_ASSERT((_walk_depth < 2 || _events.empty()) && "a pick nested inside a pick");
	// BY INDEX, AND THE SIZE RE-READ EVERY STEP: a pick or a bound function
	// handled by the outer walk takes the events after it away (`take_walk_tail`),
	// which shortens `carried` under this loop without reallocating it.
	for (bool sliced = false;;) {
		while (!_events.empty()) {
			carried.clear();
			carried.swap(_events);
			const bool outer = _walk_depth == 0;
			++_walk_depth;
			for (std::size_t at = 0; at < carried.size(); ++at) {
				// A PICK'S CLOSING KEY ENDS WHAT IT READS (#251's review). The
				// events after it were typed for the prompt `zi` returns to, so
				// they wait for it in `_typeahead`, in order, unhandled - with
				// whatever this walk's handling pushed behind them.
				if (_picking && (nested_read_over() || _pick_interrupted)) {
					_typeahead.insert(_typeahead.end(),
					                  std::make_move_iterator(carried.begin() + static_cast<std::ptrdiff_t>(at)),
					                  std::make_move_iterator(carried.end()));
					_typeahead.insert(_typeahead.end(), std::make_move_iterator(_events.begin()),
					                  std::make_move_iterator(_events.end()));
					_events.clear();
					carried.resize(at);
					break;
				}
				(outer ? _walk_at : _nested_at) = at;
				handle(carried[at], result);
				if (_exiting)
					break;
			}
			--_walk_depth;
			result.events += carried.size();
			if (_exiting)
				break;
		}
		if (sliced || _exiting) {
			// `exit` in a function while `vared` reads: its wait is over as well,
			// and the next turn runs it.
			if (_exiting && _picking && _await_count != 0) [[unlikely]]
				service_awaits();
			break;
		}
		sliced = true;
		// `zle-line-pre-redraw` (#488), before the slices, so that the colours are
		// worked out once and for the line it leaves.
		// Not in the turns of a function that runs: it is owed until that is over.
		if (_redraw_hook_owed && may_run_in_place()) [[unlikely]]
			run_redraw_hook();
		// THE PICK'S WAIT IS ANSWERED BY AN EVENT, not by a descriptor: the key
		// that closed the picker was walked just now. Asked here, so the fiber
		// waiting in `pick` gets its slice below rather than after a poll that
		// has nothing left to wake it.
		if (_picking && _await_count != 0)
			service_awaits();
		tick_fibers();
	}

	// NO RENDER WHILE A COMMAND RUNS (#208). The screen is the command's, the
	// terminal is out of raw mode, and the frame that goes back up is the full
	// repaint `resume_after_execution` asks for.
	// THE TERMINAL'S EVENTS (#410), at the prompt and before its render.
	if (terminal_events_owed() && _phase == phase::editing && !_picking && !_exiting)
		deliver_terminal_events();
	if (_child_changed && _phase == phase::editing && !_picking && !_exiting)
		tell_of_jobs();
	// `lesh.complete.auto` TURNED OFF WITH ITS POPUP OPEN (#453), by a callback
	// no key ran: a key's own turn has already closed it.
	if (_state.pager.automatic && !_state.pager.by_key && _registry != nullptr
	    && !_registry->completion.auto_open) {
		leshper::close_automatic_popup(_state);
		_needs_render = true;
	}
	if (_needs_render && !_exiting && (_phase != phase::executing || _picking)) {
		render();
		result.rendered = true;
	}
	// THE POPUP IS ON THE SCREEN, AND EVERY KEY TYPED BEFORE IT WAS IS READ
	// (#453): the keys after this are typed at it. One still waiting is the
	// line's, and the next turn asks again.
	if (leshper::automatic_popup_wants_its_keys(_state) && _have_previous && !_exiting
	    && !keys_waiting())
		leshper::give_automatic_popup_its_keys(_state);
	result.exiting = _exiting;
	return result;
}

void event_loop::drain_tty(leshper::input_instant now, turn_result& result) {
	++result.topics_drained;
	_read_buffer.clear();

	// A CTRL-C BEFORE THE READ IS A CTRL-C BEFORE THE KEYS (#483): the driver
	// threw the unread input away with it, so all that is there now was typed
	// behind it, and the event goes first. `foo`, Ctrl-C, `ls` Enter in one turn
	// ran `ls` and interrupted it. One that arrives during the read is behind the
	// keys, as `drain_signal_topic` puts it: an Enter among them runs its command
	// and the interrupt is that command's.
	if (_signals != nullptr && _signals->take(SIGINT)) {
		_stop_behind = 0;
		if (_picking) {
			// The keys are for whoever reads after the pick.
			interrupt_the_pick();
			return;
		}
		_events.push_back(leshper::signal_event{SIGINT});
	}

	// THE OTHER WAY TO READ (#264), where the kernel will not take keys back.
	// A branch on one bool; the bulk path below is untouched by it.
	if (_per_byte_reads) {
		const std::size_t from = _events.size();
		const bool hangup = read_tty_by_byte(now);
		after_tty_feed(from);
		if (hangup) {
			_events.push_back(leshper::signal_event{SIGHUP});
			_exiting = true;
			_hung_up = true;
		}
		return;
	}

	bool hangup = false;
	for (;;) {
		char chunk[4096];
		const ssize_t n = ::read(_fds.input, chunk, sizeof(chunk));
		if (n > 0) {
			_tty_recoveries = 0;
			_read_buffer.append(chunk, static_cast<std::size_t>(n));
			if (_read_buffer.size() >= _options.readahead_limit)
				break;
			// #128's trap 4, fish's `read_normal_chars`: batch while a
			// ZERO-TIMEOUT poll says the fd is still readable, so a paste is one
			// edit and one repaint while a typed character paints now. The poll
			// is what makes it "while there is more", not "up to N bytes".
			// AND THIS ONE IS ON THE KEYSTROKE PATH (#206): a single typed
			// character is one read that gets it and one readiness check that
			// finds nothing more, so the 8 us `poll` costs when nothing is ready
			// was being paid once per keystroke as well as once per yield.
			struct pollfd again{};
			again.fd = _fds.input;
			again.events = POLLIN;
			if (ready_now(&again, 1, 0) == 1 && (again.revents & kReadable) != 0)
				continue;
			break;
		}
		if (n == 0) {
			// EOF ON THE TERMINAL IS A HANGUP, NOT A KEY (fish `input.cpp`:
			// `reader_sighup`). Ctrl-D at an empty prompt is a BINDING, decided
			// by the keymap on a real U+0004; this is the descriptor closing.
			// Or nothing was there to read, which is no event at all.
			hangup = input_ended();
			if (!hangup)
				_tty_recoveries = 0;
			break;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			break;
		// Back to the poll, which wakes at once for what is queued.
		if (tty_read_recovered(errno))
			break;
		LESH_LOG(log::level::error, log::category::loop, "tty read failed: %s",
		         std::strerror(errno));
		hangup = true;
		break;
	}

	if (!_read_buffer.empty()) {
		const std::size_t from = _events.size();
		std::string_view keys{_read_buffer};
		if (const std::size_t before = std::exchange(_stop_behind, 0);
		    before != 0 && before <= keys.size()) {
			const char stop = static_cast<char>(_terminal.suspend_key());
			_decoder.feed(keys.substr(0, before), now, _events);
			_decoder.feed(std::string_view{&stop, 1}, now, _events);
			keys.remove_prefix(before);
		}
		_decoder.feed(keys, now, _events);
		after_tty_feed(from);
	}

	if (hangup) {
		_events.push_back(leshper::signal_event{SIGHUP});
		_exiting = true;
		_hung_up = true;
	}
}

void event_loop::after_tty_feed(std::size_t from) {
	// Zero on every keystroke but the query's answers: one load.
	if (const unsigned reports = _decoder.take_reports(); reports != 0)
		note_terminal_reports(reports);
	if (_terminal.keyboard_pushed())
		interrupt_from_keys(_events, from);
}

bool event_loop::tty_read_recovered(int error) {
	// A poll and a write need no such care: from a background group, with
	// SIGTTOU ignored, both work as before. Only the read says EIO.
	// And a read of 0 is another question, `input_ended`'s.
	if (error != EIO || !_options.manage_terminal)
		return false;
	// BOUNDED. A terminal that fails while it is ours has hung up; one more read
	// is allowed, for a thief that gave it back between the read and the question.
	constexpr int kMostRecoveries = 8;
	const bool ours = owns_terminal(_fds.input);
	_tty_recoveries += ours ? kMostRecoveries / 2 : 1;
	if (_tty_recoveries >= kMostRecoveries)
		return false;
	if (ours)
		return true;
	if (_terminal.take_back() != tty_transfer::ok)
		return false;
	LESH_LOG(log::level::info, log::category::loop, "the terminal was taken; took it back");
	// Whoever had it may have changed the modes, the size and the screen.
	if (!_terminal.enter_raw())
		return false;
	refresh_size_from_terminal();
	_have_previous = false;
	_needs_render = true;
	return true;
}

bool event_loop::input_ended() const noexcept {
	// A RAW TERMINAL ANSWERS 0 FOR "NOTHING QUEUED" (VMIN 0, `enter_raw`), and a
	// hangup says so in the poll. Anything else has the one meaning, the end.
	if (!_terminal.raw() || !_terminal.is_terminal())
		return true;
	struct pollfd one{};
	one.fd = _fds.input;
	one.events = POLLIN;
	return ::poll(&one, 1, 0) == 1 && (one.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
}

bool event_loop::read_tty_by_byte(leshper::input_instant now) {
	// WHAT BASH'S READLINE AND ZLE DO (#264): a byte per read while editing, so
	// the bytes after the Enter that starts a command are still in the kernel
	// when the command reads the terminal. Fed to the decoder as they come,
	// because whether the next read may take a chunk depends on whether this
	// one opened a paste.
	//
	// A PASTE IS READ IN CHUNKS, as on the bulk path: its payload is text for
	// the buffer, and a paste of a kilobyte is not a thousand syscalls. The
	// chunk that holds the closing marker may hold keys after it, and those are
	// read with it - a terminal writes a paste whole, so a key typed after one
	// is a later write in practice.
	//
	// WHAT THIS CANNOT DO, AND THE PUSH-BACK CAN: under the kitty protocol the
	// bytes left in the kernel were sent while the flags were pushed, so the
	// command reads them in the protocol's encoding (Ctrl-A as `CSI 97;5u`).
	// Re-encoding needs the bytes in hand, and leaving them unread is the point.
	// Text and Enter are the same bytes either way. Nor does it cover the keys
	// `settle_keyboard_query` reads at the first accept of a session, while the
	// answer to the query may still be on its way: those wait for the prompt.
	std::size_t total = 0;
	for (;;) {
		const bool chunked = _decoder.pasting();
		char chunk[4096];
		const ssize_t n = ::read(_fds.input, chunk, chunked ? sizeof(chunk) : 1);
		if (n > 0) {
			_tty_recoveries = 0;
			total += static_cast<std::size_t>(n);
			_decoder.feed(std::string_view{chunk, static_cast<std::size_t>(n)}, now, _events);
			// THE STOP. A CR or LF may be the accept, and whatever follows it
			// is the command's if it is. If it was not - a continuation line, a
			// menu's Enter - the next turn's poll finds the rest at once.
			if (!chunked && (chunk[0] == '\r' || chunk[0] == '\n'))
				return false;
			if (total >= _options.readahead_limit)
				return false;
			struct pollfd again{};
			again.fd = _fds.input;
			again.events = POLLIN;
			if (ready_now(&again, 1, 0) == 1 && (again.revents & kReadable) != 0)
				continue;
			return false;
		}
		if (n == 0) {
			if (input_ended())
				return true;   // a hangup, as on the bulk path
			_tty_recoveries = 0;
			return false;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return false;
		if (tty_read_recovered(errno))
			return false;
		LESH_LOG(log::level::error, log::category::loop, "tty read failed: %s",
		         std::strerror(errno));
		return true;
	}
}

void event_loop::note_position(unsigned row) noexcept {
	// A late answer to a question this prompt did not ask, or one asked before
	// the screen changed under it (a resize, a fresh paint), names nothing.
	if (!_position_asked || row == 0)
		return;
	_position_asked = false;
	const int top = static_cast<int>(row) - 1 - _position_cursor_row;
	_frame_top = static_cast<std::uint16_t>(
		std::max(0, std::min<int>(top, _state.rows - _rows_since_ask)));
	// The row is what a snapshot waits for (#406): it may be owed now.
	consider_save_under();
}

void event_loop::note_terminal_colors() noexcept {
	leshper::terminal_colors colors = _decoder.colors();
	colors.truecolor = _options.capabilities.colors == leshper::color_depth::truecolor;
	const std::uint64_t before = _theme.generation();
	_theme.set_terminal(colors);
	if (_registry != nullptr)
		_registry->terminal_colors = colors;
	// In place (#426): the answer arrives with the first frame on the screen
	// and the cursor at that frame's input cell, not at its origin.
	if (_theme.generation() != before)
		repaint_in_place();
}

void event_loop::note_terminal_reports(unsigned reports) noexcept {
	const bool was_unknown = _terminal.keyboard() == terminal::keyboard_protocol::unknown;
	if ((reports & leshper::terminal_report::keyboard_flags) != 0)
		_terminal.keyboard_flags_reported();
	if ((reports & leshper::terminal_report::primary_attributes) != 0)
		_terminal.primary_attributes_reported();
	if ((reports & leshper::terminal_report::cursor_position) != 0)
		note_position(_decoder.take_position());
	// THE TERMINAL'S COLOURS: derived theme colours are made from them, once,
	// here - and the frame drawn again when that changed a pen.
	if ((reports & leshper::terminal_report::colors) != 0)
		note_terminal_colors();
	if ((reports & leshper::terminal_report::synchronized_output) != 0)
		_terminal.synchronized_output_reported(_decoder.synchronized_output()
		                                       && _options.terminal.protocols);
	// THE PROBE'S ANSWER (#410), folded in as it arrives - only what the
	// terminal was asked: a report bit is never raised by typing into a pipe
	// the loop asked nothing of.
	constexpr unsigned kProbeReports = leshper::terminal_report::keyboard_flags
	                                   | leshper::terminal_report::primary_attributes
	                                   | leshper::terminal_report::synchronized_output
	                                   | leshper::terminal_report::probe;
	// With the protocol layer off (#410) nothing past the kitty answer is
	// believed: the caps stay the environment's, and no mode follows from a
	// reply the probe did not ask for.
	if ((reports & kProbeReports) != 0 && _terminal.query_writes() != 0
	    && _options.terminal.protocols) {
		const terminal_host host = _caps.host;
		const bool truecolor = _caps.truecolor;
		const bool answered = _caps.answered;
		_caps.absorb(_decoder.replies());
		if (_shell != nullptr && (_caps.answered || host != _caps.host || truecolor != _caps.truecolor))
			_shell->terminal_probed(_caps);
		// MODE 2027 (#410): set where the terminal takes it, and the width
		// model follows what it said - one flag on the measuring path. A
		// changed model redraws the frame still on screen in its new geometry.
		const ui::grapheme_mode graphemes = ui::grapheme_mode_for(
			_decoder.replies().mode(leshper::probed_mode::grapheme_clusters));
		if (graphemes.set)
			(void)_terminal.set_mode(terminal_mode::grapheme_clusters, true);
		if (graphemes.clusters != _terminal_clusters) {
			_terminal_clusters = graphemes.clusters;
			repaint_in_place();
		}
		// `term_caps` (#410), once: the batch has just closed.
		if (_caps.answered && !answered)
			_term_caps_owed = true;
		// Mode 2031 for the theme (#409), now the terminal said it has it.
		if (theme_follows_scheme())
			(void)_terminal.set_mode(terminal_mode::color_scheme_reports, true);
	}
	// A LIGHT/DARK SWITCH (#410), DSR 997: owed to `color_scheme` when it
	// changed what the terminal said before.
	if ((reports & leshper::terminal_report::color_scheme) != 0) {
		const std::uint8_t scheme = _decoder.replies().color_scheme;
		if (scheme != _caps.color_scheme) {
			_caps.color_scheme = scheme;
			_color_scheme_owed = true;
			scheme_switched();
		}
	}
	// FOCUS IN OR OUT (#410), CSI I / CSI O: owed to `focus` when it changed
	// what the terminal said before.
	if ((reports & leshper::terminal_report::focus) != 0) {
		const std::uint8_t focus = _decoder.replies().focus;
		if (focus != _focus) {
			_focus = focus;
			_focus_owed = true;
		}
	}
	// THE ANSWER IS IN (#281): a Ctrl+Shift+letter binding init.lua made before
	// it held its warning, and it is printed now if the answer is legacy - with
	// the prompt up, so the frame is drawn again below it.
	if (was_unknown && _terminal.keyboard() != terminal::keyboard_protocol::unknown)
		if (lua::key_bindings* const bindings = lua_bindings(); bindings != nullptr)
			if (bindings->keyboard_answered(_terminal.keyboard()
			                                == terminal::keyboard_protocol::kitty)
			    != 0)
				repaint_all();
}

namespace {

[[nodiscard]] bool is_typed(const leshper::event& one) noexcept {
	return std::holds_alternative<leshper::key_event>(one)
	       || std::holds_alternative<leshper::paste_event>(one);
}

// Drops the typed events of `[from, to)`, keeping the rest in order.
void drop_typed(tl::vector<leshper::event>& events, std::size_t from, std::size_t to) {
	const auto begin = events.begin();
	const auto end = begin + static_cast<std::ptrdiff_t>(to);
	events.erase(std::remove_if(begin + static_cast<std::ptrdiff_t>(from), end, is_typed), end);
}

} // namespace

std::string_view event_loop::last_widget(tl::small_string& scratch) const {
	return _widgets != nullptr ? _widgets->widget_now(scratch) : std::string_view{};
}

bool event_loop::trap_owed() const {
	// Not in the middle of a key sequence, which the run would drop.
	return _shell_knowledge != nullptr && _shell_knowledge->trap_owed(_job_ended)
	       && _phase == phase::editing && !_picking && !_editor_console.editing()
	       && _shell != nullptr && !_decoder.pasting() && !_decoder.deadline().has_value()
	       && !_state.keymaps.holding();
}

bool event_loop::interrupt_owed() const {
	return _shell_knowledge == nullptr || _shell_knowledge->interrupt_pending();
}

void event_loop::interrupt_the_pick() noexcept {
	// AN INTERRUPT FLUSHES WHAT WAS TYPED BEFORE IT, as the line discipline's
	// VINTR does to its own input queue. What comes behind it is the prompt's.
	_pick_interrupted = true;
	drop_typed(_typeahead, 0, _typeahead.size());
	drop_typed(_events, 0, _events.size());
	if (std::find(_deferred_signals.begin(), _deferred_signals.end(), SIGINT)
	    == _deferred_signals.end())
		_deferred_signals.push_back(SIGINT);
}

void event_loop::interrupt_from_keys(tl::vector<leshper::event>& events, std::size_t from,
                                     bool ahead) noexcept {
	// UNDER THE PROTOCOL CTRL-C IS A KEY, `CSI 99;5u`, and the line discipline
	// never sees a VINTR byte to turn into SIGINT. Everything the shell does on
	// Ctrl-C at the prompt - `cancel-line`, the INT trap the zsh way, a picker's
	// interrupt - hangs off the SIGNAL (#98), so the key is turned back into
	// one: dropped from the events, as the driver drops the byte, and raised, so
	// it arrives through the hub exactly as the driver's would. Alt-Ctrl-C is not
	// it; Ctrl-Shift-C is, as a legacy terminal sends 0x03 for both.
	//
	// AND ITS PLACE AMONG THE KEYS IS KNOWN HERE (#483), so it is kept: the event
	// stands where the key did. Of several, what is between the first and the last
	// was cancelled before anybody read it. `ahead` says the keys were typed
	// behind an accepted line's Enter: the interrupt is the command's, and
	// everything before it goes, as the driver's flush would have it.
	const auto interrupt = [](const leshper::event& one) noexcept {
		const auto* key = std::get_if<leshper::key_event>(&one);
		return key != nullptr && !key->named && key->codepoint == 0x03 && !key->modifiers.alt;
	};
	const auto first = std::find_if(events.begin() + static_cast<std::ptrdiff_t>(from),
	                                 events.end(), interrupt);
	if (first == events.end())
		return;
	runtime::note_interrupt_key();
	(void)::raise(SIGINT);
	// Nobody caught it (`trap '' INT`): Ctrl-C is no key, and nothing else.
	if (_signals == nullptr || !_signals->take(SIGINT)) {
		events.erase(std::remove_if(first, events.end(), interrupt), events.end());
		return;
	}
	auto last = events.end() - 1;
	while (!interrupt(*last))
		--last;
	const auto behind = static_cast<std::size_t>(last - events.begin()) + 1;
	if (ahead) {
		drop_typed(events, 0, behind);
	} else if (_picking) {
		drop_typed(events, 0, behind);
		tl::vector<leshper::event> after;
		if (&events == &_events)
			after.swap(_events);
		interrupt_the_pick();
		if (&events == &_events)
			_events.swap(after);
	} else {
		*first = leshper::signal_event{SIGINT};
		events.erase(first + 1, last + 1);
	}
}

void event_loop::settle_keyboard_query() {
	// A LINE ACCEPTED BEFORE THE ANSWER CAME BACK - type-ahead at startup, a
	// slow link - would hand the command a terminal with `CSI ? 1 u` and a DA1
	// report still on their way to it. So the answer is waited for here, and
	// only here, and only for what is left of `kKeyboardQueryBound` since the
	// query went out: a line accepted after that pays nothing, and so does every
	// line once the answer is in. What else arrives while waiting was typed at
	// the prompt's terminal and is kept, as type-ahead for the next prompt.
	if (!_terminal.keyboard_query_outstanding() || _fds.input < 0)
		return;
	while (_terminal.keyboard_query_outstanding()) {
		const auto now = clock::now();
		if (now >= _keyboard_query_deadline)
			return;
		const auto left = std::chrono::ceil<std::chrono::milliseconds>(
			_keyboard_query_deadline - now);
		struct pollfd one{};
		one.fd = _fds.input;
		one.events = POLLIN;
		const int ready = ::poll(&one, 1, static_cast<int>(left.count()));
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready != 1 || (one.revents & POLLIN) == 0)
			return;
		char chunk[256];
		const ssize_t n = ::read(_fds.input, chunk, sizeof(chunk));
		if (n < 0 && (errno == EINTR || tty_read_recovered(errno)))
			continue;
		if (n <= 0)
			return;
		const std::size_t from = _typeahead.size();
		_decoder.feed(std::string_view{chunk, static_cast<std::size_t>(n)}, now, _typeahead);
		note_terminal_reports(_decoder.take_reports());
		if (_terminal.keyboard_pushed())
			interrupt_from_keys(_typeahead, from, _keys_owed);
	}
}

void event_loop::drain_signal_topic(turn_result& result) {
	if (_signals == nullptr)
		return;

	_signal_numbers.clear();
	// THE PIPE FIRST, then the counter, then the ioctl. Draining before reading
	// the counter is what keeps a SIGWINCH that lands during this function from
	// being lost: its byte is written after our read, so the next poll wakes,
	// and its counter bump is after our read, so the next turn re-queries.
	const std::size_t signals = _signals->drain(_signal_numbers);
	const unsigned resizes = _signals->resize_count();
	_signals_drained += signals;

	if (signals != 0 || resizes != _resizes_seen)
		++result.topics_drained;

	// DRAINED, AND THEN DROPPED, WHILE A COMMAND RUNS (#208). The byte was the
	// point: it woke the poll so the awaited children can be reaped. What must NOT
	// happen is an event - a SIGINT turned into `cancel_line` here would call
	// `execute` a second time from inside the first, and a resize dispatched into
	// an editor with no terminal would paint over the command's output. Both are
	// answered where they always were: the shell's own handler chain set
	// `g_pending` for the signal (#134), and `resume_after_execution` re-reads the
	// resize counter and the winsize on the way back.
	if (_phase == phase::executing) {
		// A PICK ANSWERS TWO OF THEM ITSELF (#251). A resize reflows its list,
		// so it is an event as at a prompt; a SIGINT ends it, as Ctrl-C ends
		// fzf, and is deferred as well - the shell's own handler has it pending
		// for the command, which is the command's business.
		if (_picking) {
			if (resizes != _resizes_seen) {
				_resizes_seen = resizes;
				const terminal_size size = _terminal.size();
				_events.push_back(leshper::resize_event{size.columns, size.rows});
				_frame_top = leshper::no_frame_top;
				_position_asked = false;
			}
			if (std::find(_signal_numbers.begin(), _signal_numbers.end(), SIGINT)
			    != _signal_numbers.end())
				interrupt_the_pick();
		}
		for (const int signo : _signal_numbers) {
			// A LEVEL AND NOT A COUNT, exactly as the hub's own `_pending` is, which
			// is what bounds this list by the number of signals that exist.
			if (std::find(_deferred_signals.begin(), _deferred_signals.end(), signo)
			    == _deferred_signals.end())
				_deferred_signals.push_back(signo);
		}
		LESH_LOG(log::level::debug, log::category::loop,
		         "topic=signal during execution: %zu signal(s) deferred, %u resize(s)",
		         signals, resizes);
		return;
	}

	if (resizes != _resizes_seen) {
		// #128's trap 12: the counter was read BEFORE this ioctl.
		_resizes_seen = resizes;
		const terminal_size size = _terminal.size();
		_events.push_back(leshper::resize_event{size.columns, size.rows});
		// A reflow moves the frame's rows: its screen row is not known now.
		_frame_top = leshper::no_frame_top;
		_position_asked = false;
		// And the rows a popup covers went with it (#406): nothing is painted.
		if (_save_under)
			_save_under->resized();
	}

	for (int signo : _signal_numbers) {
		LESH_LOG(log::level::debug, log::category::loop, "topic=signal signo=%d", signo);
		_child_changed = _child_changed || signo == SIGCHLD;
		if (signo == SIGHUP)
			_exiting = _hung_up = true;
		_events.push_back(leshper::signal_event{signo});
	}
}

void event_loop::fire_timers(leshper::input_instant now, turn_result& result) {
	// A timer can only be in the table because a registry produced the `arm_timer`
	// that put it there, so the second half of this is an invariant rather than a
	// case - written down because the log line below resolves a handle through it.
	if (_timers.empty() || _registry == nullptr)
		return;

	for (timer_due& armed : _timers) {
		if (armed.due > now)
			continue;
		// Rearmed from NOW rather than from the missed due instant: a loop that
		// was blocked in an execution for a minute must not then fire a
		// one-second timer sixty times.
		armed.due = due_after(now, armed.interval_ms);
		++result.topics_drained;
		++_timer_dispatches;
		// The name is resolved ONLY here, and `LESH_LOG` evaluates its arguments
		// only when the category is on: an expiry that nobody is logging costs a
		// due-instant comparison and an event push.
		LESH_LOG(log::level::debug, log::category::loop, "topic=timer id=%llu action=%.*s",
		         static_cast<unsigned long long>(armed.id),
		         static_cast<int>(leshper::timer_action_name(*_registry, armed.action).size()),
		         leshper::timer_action_name(*_registry, armed.action).data());
		// AN EVENT, NOT A DISPATCH (#168). What the host knows is that a timer
		// came due; which action that is and how to run it is the editor's, and
		// `step` runs it through the same registry a keystroke reaches - so a timer
		// expiry and a key cannot run through two different objects.
		_events.push_back(leshper::timer_fired{armed.id, armed.action});
	}
}

bool event_loop::keys_waiting() const noexcept {
	if (_decoder.deadline().has_value())
		return true;   // half a key
	struct pollfd one{_fds.input, POLLIN, 0};
	return _fds.input >= 0 && ::poll(&one, 1, 0) > 0;
}

void event_loop::fire_popup_pause(clock::time_point now, turn_result& result) {
	if (*_popup_due > now)
		return;
	// THE KEYS FIRST. One read in this turn, or not read yet, was typed before
	// the popup opened: it may end the word, or the line, and the popup would
	// open on what is left. The deadline stands, and the next turn asks again
	// about the line those keys made.
	if (!_events.empty() || keys_waiting())
		return;
	_popup_due.reset();
	// The line went on without a word typed - an accept, a cursor move, a
	// recall: nothing is owed for what it was.
	if (_registry == nullptr || !(_popup_for.computed_against == _state.gen)
	    || !(_popup_for.cursor == _state.cursor))
		return;
	++result.topics_drained;
	_events.push_back(leshper::timer_fired{
		0, leshper::intern_timer_action(*_registry, "popup_open_automatically")});
}

void event_loop::fire_waiting_completion(clock::time_point now, turn_result& result) {
	// The keys first, as for the popup's pause.
	if (*_completion_due > now || !_events.empty() || keys_waiting())
		return;
	_completion_due.reset();
	const bool moved_on = !(_completion_for.computed_against == _state.gen)
	                      || !(_completion_for.cursor == _state.cursor);
	// A popup that is open followed the line there.
	const bool late = _completion_late;
	_completion_late = !moved_on || (late && _state.pager.open);
	if (!_completion_late)
		return;
	++result.topics_drained;
	if (late) {
		_events.push_back(leshper::timer_fired{
			leshper::k_completion_late,
			leshper::intern_timer_action(*_registry, "popup_open_automatically")});
		return;
	}
	_events.push_back(leshper::timer_fired{leshper::k_completion_waited, _completion_for.action});
}

bool event_loop::take_batch(leshper::reactor_batch& answer) {
	// THE DROP RULE lives in `apply_batch` (N-4, ADR-0008), which is the one
	// applier both this and the harness path go through (#144). A batch computed
	// against a generation the editor has moved past is not rejected so much as
	// it has nowhere to go: nothing else applies batches.
	bool changed = false;
	if (!apply_batch(_state, answer, changed)) {
		++_dropped;
		LESH_LOG(log::level::debug, log::category::reactor,
		         "dropped %s: gen=%llu editor=%llu", answer.reactor.c_str(),
		         static_cast<unsigned long long>(answer.computed_against.value()),
		         static_cast<unsigned long long>(_state.gen.value()));
		return false;
	}

	// AND IT HAS LANDED (#141, #144). Both halves of the batch went into the
	// editor's own state: the spans and virtual text into `marks`, which is what
	// `lay_out` reads, and the proposals into `proposals`, which is what
	// `lesh_proposal_read` walks. So the trail from a reactor's emit runs to a
	// coloured cell AND to what an accepting action puts in the buffer, and both
	// end in the same object.
	//
	// #141 left the second half out, on the reading that proposals belong to the
	// dispatching harness rather than to the decoration store. The first half of
	// that is right - a proposal is what an action would ACCEPT, not something
	// anchored to a buffer position - and the second half was the defect #144
	// fixed: the harness the loop dispatches through was not the harness that
	// held them, so the shell painted a suggestion no action could read.
	++_applied;
	// NOTHING TO SHOW IS NO REPAINT (#270). A reactor with nothing to say about
	// this line, whose layer was already empty, changed no cell - most
	// reactors' answer on most lines. Its batch still counts as applied.
	if (!changed)
		return false;
	_needs_render = true;
	return true;
}

void event_loop::drain_watch_topic(std::size_t slot, int polled_fd, turn_result& result) {
	const watch_registration registration = _watches[slot];
	// DETACHED OR RE-TARGETED BY AN EARLIER HOOK IN THIS TURN: what the poll
	// said was about a descriptor this slot no longer holds.
	if (registration.hook == nullptr || registration.fd != polled_fd)
		return;
	++result.topics_drained;
	++_watch_drains;
	LESH_LOG(log::level::debug, log::category::loop, "topic=watch fd=%d slot=%zu",
	         registration.fd, slot);
	// THE HOOK CONSUMES THE DESCRIPTOR, not this function - see `attach_watch`.
	// The loop never reads the fd, because it does not know what a read off it
	// means: an inotify record and a kevent are two different shapes and neither
	// is the loop's business.
	registration.hook(registration.userdata);
}

// ---------------------------------------------------------------------------
// One event
// ---------------------------------------------------------------------------

void event_loop::handle(const leshper::event& incoming, turn_result& result) {
	// EVERYTHING BEFORE AND AFTER, so `selection_changed` can be fired by
	// COMPARISON. #116 deliberately left the state emitting no events - it is a
	// data structure - so noticing that a region moved is the loop's job, and
	// doing it by comparison rather than by having every action remember to
	// announce itself is what makes it impossible to forget.
	leshper::effects interrupted;

	const leshper::generation before_gen = _state.gen;
	const leshper::position before_cursor = _state.cursor;
	const leshper::position before_anchor = _state.selection_anchor();
	const bool before_active = _state.selection_active();
	// THE CURSOR'S SHAPE FOLLOWS THE MODE (#405): `i` from vi command mode
	// changes no cell, so the mode is what asks for the frame that carries
	// the new shape. Read only when the shape is the integration's to set.
	const bool shaping = _integrate && _options.terminal.cursor;
	const bool before_block =
		shaping && _state.keymaps.mode() == leshper::keymap_registry::vi_command;

	// KEYBOARD INTERRUPT, BEFORE THE EDITOR SEES IT (#98 decision 2). Ctrl-C in
	// raw mode never arrives as a byte - ISIG and VINTR stay on precisely so the
	// kernel turns it into SIGINT - so it can never reach a keymap, and `step` says as
	// much: the entrance for a signal exists and the binding does not. The
	// binding is HERE, by action name, so it is still the rebindable
	// `cancel_line` of F-13 and not a hardcoded behaviour.
	//
	// AND ONLY AN INTERRUPT THE SHELL STILL OWES (#241). A SIGINT that landed
	// while a command ran was answered by that command - the line abandoned, or
	// the INT trap run - and what reaches this turn afterwards is the same signal
	// a second time: `_deferred_signals` on the fiber, the self-pipe byte inline.
	// Cancelling for it painted `^C` and a prompt twice and set `$?` to 130 over
	// a trap's line. A Ctrl-C typed at the prompt is still pending in the shell.
	//
	// Or one that a hook of the line was ended by (#488).
	//
	// UNLESS A LUA BINDING IS WAITING ON A PROGRAM (#259). Then Ctrl-C is for
	// the program: each one is interrupted, its binding abandoned, and the line
	// the user was typing meanwhile stays.
	const bool for_lua = std::holds_alternative<leshper::signal_event>(incoming)
	                     && std::get_if<leshper::signal_event>(&incoming)->signal_number == SIGINT
	                     && interrupt_lua_runs();
	if (const auto* signal = std::get_if<leshper::signal_event>(&incoming);
	    !for_lua && signal != nullptr && signal->signal_number == SIGINT
	    && !_options.interrupt_action.empty()
	    && (interrupt_owed() || _hook_interrupted)) {
		_hook_interrupted = false;
		leshper::editing_context& context = context_of(_state);
		leshper::action_result what =
			context.loop().invoke(_state, _options.interrupt_action, leshper::invocation{});
		if (what.status == LESH_ERR_NOTFOUND)
			LESH_LOG(log::level::warn, log::category::dispatch,
			         "no action registered for the interrupt: %s",
			         _options.interrupt_action.c_str());
		else
			// Its effects are this turn's too: the interrupt action is the
			// rebindable `cancel_line`, and what it asks for arrives the way every
			// other request does now rather than through a latch (#168).
			interrupted = std::move(what.produced);
	}

	// What two of zsh's hooks are about (#488), kept only while one is defined.
	const bool hooked = *_line_hooks != 0;
	tl::small_string keymap_before;
	std::size_t entry_before = 0;
	if (hooked) [[unlikely]] {
		keymap_before.assign(zsh_keymap());
		entry_before = _state.walk.active ? _state.walk.index : 0;
	}

	// `step` logs the event itself, at #109's `event` category and into the
	// replay file - the one event serialization, and the reason this loop does
	// not write a second one for the events that reach the editor.
	const leshper::effects produced = step(_state, incoming, clock::now());

	std::uint32_t kinds = 0;
	if (!(_state.gen == before_gen))
		kinds |= LESH_EVENT_BUFFER_CHANGED;
	if (!(_state.cursor == before_cursor))
		kinds |= LESH_EVENT_CURSOR_MOVED;
	if (!(_state.selection_anchor() == before_anchor)
	    || _state.selection_active() != before_active)
		kinds |= LESH_EVENT_SELECTION_CHANGED;
	if (shaping && before_block != (_state.keymaps.mode() == leshper::keymap_registry::vi_command))
		_needs_render = true;

	// NOT WHILE PICKING (#251): the emitters are parked with the command, and
	// what a pick does to the state is put back when it ends.
	if (kinds != 0 && !_picking)
		notify_reactors(kinds);
	if (hooked) [[unlikely]]
		run_hooks_after(incoming, keymap_before, entry_before);

	// EVERYTHING THE TURN ASKED FOR, IN ORDER (#168). What an action requested -
	// accept, cancel, exit - is an effect in this list now, so there is no second
	// pass afterwards that reaches back into the editor for a latched outcome.
	// Two verbs on one key still means the second one wins, because the effects
	// are carried out in the order they were produced.
	carry_out(interrupted);
	carry_out(produced);
	// A COMPLETION FUNCTION RUNS NOW (#487), not in the next turn: the keys read
	// together with the Tab are for the line it leaves.
	if (_registry != nullptr && !_registry->pending.empty()) [[unlikely]]
		if (const auto* const wait = std::get_if<leshper::completion_wait>(&_registry->pending.back());
		    wait != nullptr && wait->runs_function)
			drain_registry_effects();
	// A LUA BINDING YIELDED IN `lesh.run` (#259): its first half is committed,
	// and its program starts now, against the generation it left.
	if (_lua_requested)
		start_lua_runs();
	(void)result;
}

void event_loop::carry_out(const leshper::effects& produced) {
	// A SWITCH ON THE VARIANT'S INDEX, not a chain of `holds_alternative`. The
	// chain was nine sequential type comparisons for what is one jump table, on a
	// path that runs per effect per keystroke. `effect_index` keeps the labels
	// spelled as TYPES, so reordering the variant moves the labels with it rather
	// than silently re-pointing them.
	//
	// zsh's `clear-screen` (#374) is a flag on the registry and not an effect,
	// to keep it off the editor's keystroke path: home, erase, and the frame
	// painted at the top as a first paint is - from the origin, nothing to diff
	// against. Not over the picker.
	if (bool& clear = context_of(_state).actions().clear_screen_pending; clear) {
		clear = false;
		if (!_picking) {
			// Not written here: the next frame leads with it (#411), so the
			// terminal shows the cleared screen and the prompt in one update.
			if (_fds.output >= 0)
				_integration_owed.append(std::string_view{"\x1b[H\x1b[2J"});
			_have_previous = false;
			_needs_render = true;
		}
	}
	for (const leshper::effect& one : produced) {
		switch (one.index()) {
			case effect_index<leshper::render_request>:
				_needs_render = true;
				break;

			case effect_index<leshper::worker_request>:
				// The fan-out already happened in `handle`, from the comparison -
				// which is strictly more information than this effect carries, since
				// it knows WHICH of the three kinds changed. Nothing to do.
				break;

			case effect_index<leshper::spawn_request>: {
				// #92's lane 2. The implementation is the shell side's (#134 wires
				// it); what the loop owes is not to silently drop it.
				const auto& spawn = *std::get_if<leshper::spawn_request>(&one);
				LESH_LOG(log::level::warn, log::category::spawn,
				         "spawn_request with no spawner attached: %s",
				         spawn.argv.empty() ? "" : spawn.argv.front().c_str());
				break;
			}

			case effect_index<leshper::line_accepted>:
				// A PICK'S ENTER (#251) accepts the pick, not a line: the line is
				// the one running. The same for the three below.
				if (_picking) {
					if (_editing_value && *_line_hooks != 0 && !run_finish_hooks()) [[unlikely]]
						_pick_interrupted = true;
					else if (_editing_value)
						_value_end = value_end::accepted;
					break;
				}
				accept_current_line();
				break;

			case effect_index<leshper::line_cancelled>:
				if (_picking) {
					if (_editing_value || _reading_command)
						_pick_interrupted = true;
					break;
				}
				// #98 decision 2: discard the buffer, paint the indicator, fresh
				// prompt. `$?` = 130 and the user's INT trap are the SHELL's, and
				// `finish_cancelled_line` is how they are asked for - the loop still
				// does not own exit statuses, it owns the handoff.
				// The line stays on the screen in front of its `^C` (#462).
				if (_have_previous)
					settle_line(false);
				if (_options.manage_terminal || _fds.output >= 0)
					write_all(_fds.output, _shell != nullptr && !_shell->given_up_by_ctrl_c() ? "\r\n" : "^C\r\n");
				apply_edit(_state, leshper::position{}, _state.buffer.end_position(), "");
				// A line `push-line` set aside comes back now (#374), as zsh
				// pops its buffer stack at the next prompt.
				leshper::restore_pushed_line(_state);
				// The history goes with the line, as at accept (#173), and the
				// history WALK with it (#253).
				_state.undo.reset();
				_state.walk.end();
				start_line_mode();
				// And an open Ctrl-R picker (#251): Ctrl-C is SIGINT, never a key
				// the picker's map could see, so it ends the line under it.
				leshper::end_picker(_state);
				// And an open completion menu or popup, for the same reason: left
				// open, it and its keys would be the next line's (#462).
				leshper::close_completion(_state);
				// The same rule accept follows, on both halves of what was applied.
				_state.marks.clear();
				_state.proposals.clear();
				// And the reruns asked for the dead line (#424).
				cancel_reactor_wakes();
				_have_previous = false;
				_needs_render = true;
				finish_cancelled_line();
				begin_prompt_integration();
				owe_init_hook();
				break;

			case effect_index<leshper::end_of_file>:
				if (_picking) {
					if (_editing_value && _value_eof_ends)
						_value_end = value_end::ended;
					break;
				}
				_exiting = true;
				_exit_status = std::get_if<leshper::end_of_file>(&one)->status;
				break;

			case effect_index<leshper::type_again>: {
				// In front of what was typed since; the next turn reads them.
				tl::vector<leshper::event> again;
				const std::string_view keys{std::get_if<leshper::type_again>(&one)->keys};
				std::size_t at = 0;
				for (leshper::key_event key; leshper::decode_key(keys, at, key);)
					again.push_back(key);
				take_walk_tail(_typeahead);
				_typeahead.insert(_typeahead.begin(), std::make_move_iterator(again.begin()),
				                  std::make_move_iterator(again.end()));
				break;
			}
			case effect_index<leshper::run_shell_function>: {
				const auto& request = *std::get_if<leshper::run_shell_function>(&one);
				const bool widget = request.name == kWidgetCall;
				if (widget && (_editor_console.call.in_place || _editing_value)) {
					if (may_run_in_place())
						run_in_place(in_place::key);
				} else if (!_picking) {
					run_bound_function(request);
				}
				// What ran in place has ended its record; any other is no change
				// that `.` could do again.
				leshper::settle_change(_state, _state.gen);
				_registry->pasted.clear();
				break;
			}

			case effect_index<leshper::recursive_edit_request>:
				// F-18's recovery shape. Nothing in v1 nests reads, and inventing
				// half of it here would be building the thing its ticket must.
				LESH_LOG(log::level::warn, log::category::dispatch,
				         "recursive_edit requested; not implemented in v1");
				break;

			case effect_index<leshper::arm_timer>: {
				// Re-arming an id that is already here is not a thing the registry
				// can produce - ids are minted once and never reused - so this is an
				// append, and the due instant is put on at the moment the host hears
				// about it.
				const auto& arm = *std::get_if<leshper::arm_timer>(&one);
				_timers.push_back(
					timer_due{arm.id, arm.interval_ms, arm.action,
				              due_after(clock::now(), arm.interval_ms)});
				break;
			}

			case effect_index<leshper::popup_pause>:
				_popup_for = *std::get_if<leshper::popup_pause>(&one);
				_popup_due = clock::now()
				             + (_popup_for.refresh ? popup_refresh_pause : popup_open_pause);
				break;

			case effect_index<leshper::completion_wait>: {
				const auto& wait = *std::get_if<leshper::completion_wait>(&one);
				if (wait.runs_function) {
					run_completion_function(wait);
					break;
				}
				const bool same = _completion_due.has_value()
				                  && wait.computed_against == _completion_for.computed_against
				                  && wait.cursor == _completion_for.cursor;
				// One wait for one line, from the first who asked; and a key's list is
				// not turned into the popup of a pause.
				if (!same) {
					_completion_due = clock::now() + _completion_patience;
					_completion_late = false;
				}
				if (!same || !wait.automatic)
					_completion_for = wait;
				// Such a Tab changed nothing on the screen, and no frame starts what it owes.
				start_idle_work();
				break;
			}

			case effect_index<leshper::disarm_timer>: {
				const std::uint64_t id = std::get_if<leshper::disarm_timer>(&one)->id;
				_timers.erase(std::remove_if(_timers.begin(), _timers.end(),
				                             [&](const timer_due& armed) {
					                             return armed.id == id;
				                             }),
				              _timers.end());
				break;
			}

			default:
				break;
		}
	}
}

void event_loop::drain_registry_effects() {
	if (_registry == nullptr || _registry->pending.empty())
		return;
	// SWAPPED OUT FIRST, then carried: an effect that arms a timer while this
	// runs would otherwise be walked by the loop that is draining the queue it
	// was appended to. The member keeps its capacity, which is what N-2 asks of
	// everything a turn touches.
	// AND NOT FROM A NESTED TURN (#251): a pick's turns run inside the carry
	// below when the line that ran `zi` came off this queue, and swapping
	// `_carried` there would free what the outer walk is reading. The queue
	// waits for the outer drain's next turn.
	if (_carrying_registry)
		return;
	_carried.clear();
	_carried.swap(_registry->pending);
	_carrying_registry = true;
	carry_out(_carried);
	_carrying_registry = false;
}

void event_loop::refresh_dispatch_table() {
	_dispatch_table.clear();
	if (_registry == nullptr) {
		_dispatch_valid = false;
		return;
	}
	// AN UNREGISTERED REACTOR (#262) keeps its lane - a fiber cannot be
	// cancelled - but loses its function, so a compute already in flight is
	// dropped at apply, and its layer and offers leave the screen now rather
	// than at the line's end. Registered again, the loop below gives the same
	// lane its function back.
	for (const tl::unique<reactor_lane>& each : _lanes) {
		if (each->fn == nullptr || _registry->reactors.contains(std::string_view{each->name}))
			continue;
		each->fn = nullptr;
		each->userdata = nullptr;
		each->wake_at = 0;
		each->superseded.store(true, std::memory_order_relaxed);
		const bool painted = _state.marks.forget(each->name);
		tl::vector<leshper::proposal> none;
		_state.proposals.apply(each->name, none);
		if (painted)
			_needs_render = true;
	}
	for (const auto& [name, entry] : _registry->reactors) {
		// ADR-0011: the highlighter reads the alias, function and builtin tables,
		// and that state has exactly one owner, on this thread. So what the
		// comparison decides is WHOSE HOST is stamped on the token, and it is made
		// HERE, once per table change, rather than once per reactor per keystroke.
		//
		// AND THE FIBER IS SPAWNED HERE: `lane_for` creates the lane and its fiber
		// the first time a name is seen and hands back the existing one on every
		// rebuild after that. The fn and userdata are refreshed from the registry on
		// every rebuild, so a re-registered reactor runs its new function on the
		// fiber it already had.
		reactor_lane& lane = lane_for(name);
		lane.fn = entry.fn;
		lane.userdata = entry.userdata;
		lane.priority = entry.rank();
		lane.host_stamped = name == _options.host_stamped_reactor;
		_dispatch_table.push_back(reactor_dispatch{
			std::string_view{name}, entry.fn, entry.userdata, entry.event_mask,
			lane.host_stamped, &lane});
	}
	_dispatch_built_from = _registry;
	_dispatch_generation = _registry->reactors_generation;
	_dispatch_host_stamped_reactor = _options.host_stamped_reactor;
	_dispatch_valid = true;
}

void event_loop::ensure_dispatch_table() {
	// THE STALENESS CHECK IS THE STEADY STATE. Two scalar comparisons and one
	// short string comparison, against a map walk plus a string comparison per
	// entry - and the rebuild below runs only when a binding registers a reactor
	// or the caller renames the shell-thread one.
	if (!_dispatch_valid || _dispatch_built_from != _registry
	    || _dispatch_generation != _registry->reactors_generation
	    || _dispatch_host_stamped_reactor != _options.host_stamped_reactor)
		refresh_dispatch_table();
}

void event_loop::send_to_lane(reactor_lane& lane, std::uint32_t kinds, bool host_stamped,
                              std::uint64_t tick) {
	// INTO THE LANE'S OWN STORAGE, so the fan-out allocates nothing warm:
	// `take_snapshot` assigns into the buffer the last keystroke grew.
	take_snapshot(lane.arriving, _state, kinds);
	lane.arriving.tick = tick;
	// THE STAMP (#151). Not the snapshot-taker's and not the reactor's: the loop
	// serves one shell, and this is that shell's door, on every token it mints
	// for the reactor that reads shell state. Every other reactor is state-free
	// and gets the honest null `take_snapshot` just wrote.
	if (host_stamped)
		lane.arriving.host = _shell_host;
	// A SEND ENDS THE PENDING RERUN (#424): the compute it starts sees the line
	// as it is now and asks again if it is still animating. The one deadline is
	// recomputed only when a rerun was really pending, so a keystroke to a
	// reactor that is not animating pays one compare for reruns and no walk.
	if (lane.wake_at != 0) {
		lane.wake_at = 0;
		recompute_reactor_wake();
	}

	// AND THE SEND IS THE CANCELLATION. `slot::send` bumps the counter that
	// supersedes every outstanding token; the flag beside it is that counter as
	// the ABI's poll can read it (see `reactor_lane::superseded`). A reactor
	// mid-walk sees it at its next poll, abandons, and loops back to `recv`;
	// a reactor parked on `recv` is woken by the send itself.
	lane.superseded.store(true, std::memory_order_relaxed);
	lane.owes = true;
	lane.inbox.send(kinds);
}

void event_loop::supersede_reactors() noexcept {
	for (const tl::unique<reactor_lane>& each : _lanes)
		if (each->owes)
			each->superseded.store(true, std::memory_order_relaxed);
}

void event_loop::ask_reactors_again() {
	for (const tl::unique<reactor_lane>& each : _lanes)
		if (each->owes && each->fn != nullptr)
			send_to_lane(*each, LESH_EVENT_BUFFER_CHANGED, each->host_stamped, tick_now());
}

void event_loop::notify_reactors(std::uint32_t kinds) {
	if (_registry == nullptr)
		return;
	ensure_dispatch_table();

	// ONE CLOCK READ PER FAN-OUT, not per reactor, and none when nobody is
	// served: every reactor told about this keystroke was told at one tick.
	std::uint64_t tick = 0;
	bool ticked = false;
	for (const reactor_dispatch& one : _dispatch_table) {
		const std::uint32_t served = one.event_mask & kinds;
		if (served == 0)
			continue;
		LESH_ASSERT(one.lane != nullptr);
		reactor_lane& lane = *one.lane;
		if (lane.fn == nullptr)
			continue;
		if (!ticked) {
			tick = tick_now();
			ticked = true;
		}
		send_to_lane(lane, served, one.host_stamped, tick);
	}
}

// ---------------------------------------------------------------------------
// The reactors' reruns (#424)
// ---------------------------------------------------------------------------
//
// THE PROMPT ENGINE'S TIMER MODEL, MIRRORED (spec §6.10, `lesh_prompt_wake_in`).
// One virtual clock in 10 ms ticks (`ui/virtual_clock.h`), requests in ticks,
// ONE deadline over every pending request, and that deadline is the only thing
// the poll timeout hears - so nothing runs every 10 ms and a line no reactor is
// animating costs no wakeup. Not the prompt's own timer: that one dispatches an
// action through the editor, and a rerun is a send into a reactor's slot.

void event_loop::schedule_rerun(reactor_lane& lane, std::uint64_t tick) noexcept {
	lane.wake_at = tick;
	if (_reactor_wake_next == 0 || tick < _reactor_wake_next)
		_reactor_wake_next = tick;
}

void event_loop::fire_reactor_wakes(leshper::input_instant now) {
	if (_registry == nullptr)
		return;
	const std::uint64_t tick = tick_of(now);
	// `lesh_reactor_wake` FIRST: each is a rerun due now, in the same list the
	// reactors' own requests are in.
	if (_registry->reactor_wakes != _reactor_wakes_seen) {
		_reactor_wakes_seen = _registry->reactor_wakes;
		ensure_dispatch_table();
		for (const reactor_dispatch& one : _dispatch_table) {
			lesh_registry::reactor_entry* const entry = _registry->reactors.find(one.name);
			if (entry == nullptr || !entry->wake)
				continue;
			entry->wake = false;
			if (one.lane != nullptr && one.lane->fn != nullptr)
				schedule_rerun(*one.lane, tick);
		}
	}
	// PAST-DUE IS DUE ONCE: a rerun the loop was too busy to run on time runs
	// at the next opportunity, and is never run twice for the ticks it missed.
	if (_reactor_wake_next == 0 || _reactor_wake_next > tick)
		return;
	for (const tl::unique<reactor_lane>& each : _lanes) {
		reactor_lane& lane = *each;
		if (lane.wake_at == 0 || lane.wake_at > tick || lane.fn == nullptr)
			continue;
		++lane.reruns;
		LESH_LOG(log::level::debug, log::category::reactor, "rerun %s tick=%llu",
		         lane.name.c_str(), static_cast<unsigned long long>(tick));
		send_to_lane(lane, LESH_EVENT_TIMER, lane.host_stamped, tick);
	}
	// AND ONCE MORE AT THE END, whatever was sent: a deadline that came and
	// found nothing due (its lane unregistered, say) must not stay, or the poll
	// would never block again.
	recompute_reactor_wake();
}

void event_loop::recompute_reactor_wake() noexcept {
	// A WALK OVER THE LANES, one per reactor: run only when the deadline came,
	// never per keystroke.
	std::uint64_t next = 0;
	for (const tl::unique<reactor_lane>& each : _lanes)
		if (each->wake_at != 0 && (next == 0 || each->wake_at < next))
			next = each->wake_at;
	_reactor_wake_next = next;
}

void event_loop::cancel_reactor_wakes() noexcept {
	for (const tl::unique<reactor_lane>& each : _lanes)
		each->wake_at = 0;
	_reactor_wake_next = 0;
	if (_registry != nullptr && _registry->reactor_wakes != _reactor_wakes_seen) {
		_reactor_wakes_seen = _registry->reactor_wakes;
		for (auto&& [name, entry] : _registry->reactors)
			entry.wake = false;
	}
}

std::uint64_t event_loop::reactor_wake_at(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->wake_at;
}

std::size_t event_loop::reactor_reruns(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->reruns;
}

// ---------------------------------------------------------------------------
// The reactor fibers (#202, step 1d of #145)
// ---------------------------------------------------------------------------

void event_loop::tick_fibers() {
	// ONE MASK FOR BOTH LANES, and no phase test, because the scheduler's own park
	// bit already answers it: while a command runs the emitters' group is parked
	// and skipped, and while a line is being edited the execution fiber is parked
	// on its inbox. Two sets that are never runnable at once are one tick.
	(void)_sched.tick(sliced_lanes);
}

// ---------------------------------------------------------------------------
// Idle work (#356)
// ---------------------------------------------------------------------------

void event_loop::idle_body(fiber::scheduler& on, void* userdata) {
	event_loop& self = *static_cast<event_loop*>(userdata);
	// FOR EVER, like a reactor. A step owns nothing across the yield - each one
	// is a whole call into the session - so a loop destroyed with this fiber
	// suspended loses nothing with its stack.
	for (;;) {
		while (self._idle_owed) {
			if (self._idle_step == nullptr || self._idle_step(self._idle_userdata))
				self._idle_owed = false;
			else
				on.yield();
		}
		on.park();
	}
}

bool event_loop::run_aside(const lua::run_spec& spec, runtime::shell_state& shell,
                           aside_done_fn done, void* userdata) {
	if (_aside.active() || !_aside.start(spec, shell, _aside_outcome))
		return false;
	_aside_done = done;
	_aside_userdata = userdata;
	return true;
}

void event_loop::start_idle_work() {
	if (!_idle_owed || _idle_step == nullptr || _phase != phase::editing || _picking)
		return;
	// The group went down with the emitters at `quiesce` and stays down through
	// `resume_after_execution`: only a frame brings it back, so a step owed at
	// the command boundary never runs before the prompt that follows it.
	if (_sched.group_parked(group_index(fiber_group::idle)))
		(void)_sched.resume_group(group_index(fiber_group::idle));
	if (_idle == nullptr) {
		_idle = &_sched.spawn(&event_loop::idle_body, this, "idle",
		                      group_index(fiber_group::idle));
		return;
	}
	if (_idle->parked())
		_sched.wake(*_idle);
}

reactor_lane& event_loop::lane_for(std::string_view name) {
	for (const tl::unique<reactor_lane>& each : _lanes) {
		if (each->name == name)
			return *each;
	}
	_lanes.push_back(tl::make_unique<reactor_lane>(*this, _sched, name));
	reactor_lane& made = *_lanes.back();
	// THE NAME IS THE LANE'S OWN COPY, because `spawn` requires a name that
	// outlives the scheduler and the registry's key only outlives the table.
	//
	// SPAWNED INTO `emitters`, and spawning into a PARKED group is legal (#200):
	// the fiber is ready, is not runnable, and takes its first slice at the resume.
	// So a reactor registered from inside a command - a binding sourced by an rc
	// file, say - is not a special case.
	made.self = &_sched.spawn(&event_loop::reactor_body, &made, made.name.c_str(),
	                          group_index(fiber_group::emitters));
	LESH_LOG(log::level::debug, log::category::reactor,
	         "reactor fiber spawned: %s", made.name.c_str());
	return made;
}

void event_loop::reactor_body(fiber::scheduler& on, void* userdata) {
	reactor_lane& lane = *static_cast<reactor_lane*>(userdata);
	(void)on;
	// FOR EVER. A reactor fiber is never called and never returns: it parks on its
	// slot, computes what it is sent, applies the batch, and parks again (#145's
	// pinned rule - "no fiber call stack"). The host is the only resumer, and the
	// only way out is the process ending or `~scheduler` unmapping the stack, which
	// `drain_emitters` makes sure happens with the fiber parked on `recv`.
	for (;;) {
		const std::uint32_t kinds = lane.inbox.recv();
		// CLEARED RIGHT AFTER `recv`, which is what makes the flag equal to the
		// token's own answer: `recv` minted a fresh token, so nothing outstanding is
		// superseded until the next send.
		lane.superseded.store(false, std::memory_order_relaxed);
		// AND THE HOST'S WRITE BUFFER BECOMES THE COMPUTE'S. Both keep their
		// capacity, so the next notification assigns into the string this compute is
		// about to give back rather than allocating one.
		std::swap(lane.arriving, lane.computing);
		LESH_ASSERT(lane.computing.event_kind == kinds
		            && "the slot's notification and the snapshot it arrived with disagree");
		(void)kinds;
		// Unregistered while the notification waited (#262): nothing to run.
		if (lane.fn == nullptr)
			continue;
		++lane.computes;
		run_reactor_here(lane.name, lane.fn, lane.userdata, lane.computing,
		                 lane.superseded, lane.batch,
		                 lane.computing.at_once
		                     ? reactor_cooperation{}
		                     : reactor_cooperation{&event_loop::reactor_yield, &lane});
		lane.batch.priority = lane.priority;
		lane.owner->apply_reactor_batch(lane);
		lane.owes = lane.superseded.load(std::memory_order_relaxed);
		// THE RERUN IT ASKED FOR (#424), unless the compute was superseded: a
		// send has replaced it, and the compute that send starts asks for itself.
		// A batch dropped as stale still counts - the rerun sees the line as it
		// is then, which is what a reactor that animates wants.
		if (lane.batch.wake_in != 0 && lane.fn != nullptr
		    && !lane.superseded.load(std::memory_order_relaxed)
		    && lane.batch.status != LESH_ERR_SUPERSEDED)
		{
			// PAST-DUE CLAMPS TO ONE TICK, as the prompt's `timer_interval_ms`
			// does: a compute that outlasted its own request is run again at
			// the next tick, not at once - an animation never spins the loop.
			const std::uint64_t asked = lane.computing.tick + lane.batch.wake_in;
			const std::uint64_t floor = tick_now() + 1;
			lane.owner->schedule_rerun(lane, asked > floor ? asked : floor);
		}
	}
}

void event_loop::reactor_yield(void* userdata) {
	reactor_lane& lane = *static_cast<reactor_lane*>(userdata);
	++lane.yields;
	// THE YIELD IS THE WHOLE OF IT. The host gets the thread back, polls the
	// terminal, dispatches whatever arrived - and a keystroke that changed the
	// buffer sends into this very slot on its way through, which is what the poll
	// this call is inside of is about to read.
	lane.owner->_sched.yield();
	// AND THE FLAG STILL COVERS THE SLOT (see `reactor_lane::superseded`).
	//
	// AN IMPLICATION AND NOT AN EQUALITY, which is the honest invariant: a SEND
	// must never fail to raise the flag - that direction is the whole of #90's
	// cancellation and the one a broken send site would break - while the flag is
	// deliberately a superset, because `quiesce()` and `drain_emitters()` raise it
	// with nothing sent. That is #115's lever kept: parking supersedes what is in
	// flight, through the poll the ABI already has, rather than waiting it out.
	//
	// Asserted HERE because this is the one place both are observable at a moment
	// the host has just had the thread, so a send that bumped the counter without
	// raising the flag fails on the next poll rather than in a stale highlight
	// nobody can reproduce.
	LESH_ASSERT((!lane.inbox.superseded() || lane.superseded.load(std::memory_order_relaxed))
	            && "a send left this reactor's cancellation flag down");
}

void event_loop::apply_reactor_batch(reactor_lane& lane) {
	// THE RECEIVER'S HALF OF THE DROP RULE, and it is two rules deep on purpose.
	//
	// The first is the token's: a batch computed under a superseded token is for a
	// line the user has left, and it is not applied at all - which is what makes
	// "an emission computed for the dead line is never applied" true at accept,
	// where `quiesce` raised every flag before parking the group.
	//
	// The second is `apply_batch`'s generation rule (N-4, ADR-0008), inside
	// `take_batch`, and it stays exactly where it was: it is the one applier both
	// this path and `loop_harness`' go through.
	if (lane.fn == nullptr || lane.superseded.load(std::memory_order_relaxed)
	    || lane.batch.status == LESH_ERR_SUPERSEDED) {
		++lane.abandoned;
		LESH_LOG(log::level::debug, log::category::reactor,
		         "abandoned %s: gen=%llu", lane.name.c_str(),
		         static_cast<unsigned long long>(lane.batch.computed_against.value()));
		return;
	}
	LESH_LOG(log::level::debug, log::category::reactor,
	         "reactor %s gen=%llu status=%d spans=%zu", lane.name.c_str(),
	         static_cast<unsigned long long>(lane.batch.computed_against.value()),
	         static_cast<int>(lane.batch.status), lane.batch.spans.size());
	lane.applied = lane.batch.computed_against;
	// What it left to be asked (#474) waits for no frame: a batch that changes
	// nothing draws none.
	if (!_sched.group_parked(group_index(fiber_group::idle)))
		start_idle_work();
	if (!take_batch(lane.batch))
		return;
	// AND THE EDITOR HEARS ABOUT THE ARRIVAL: `step` carries the same drop rule,
	// emits the redraw, and the replay file records it (#109's `event`). Pushed
	// from inside a slice, which `turn` runs BETWEEN its two event walks - so this
	// push cannot reallocate a vector somebody is walking, and the walk that
	// follows the trailing slices is what picks it up.
	_events.push_back(leshper::worker_result{lane.batch.computed_against});
}

const reactor_lane* event_loop::lane_named(std::string_view reactor) const noexcept {
	for (const tl::unique<reactor_lane>& each : _lanes) {
		if (each->name == reactor)
			return each.get();
	}
	return nullptr;
}

void event_loop::drain_emitters() {
	// EVERY EMITTER OUT OF ITS COMPUTE AND BACK ONTO `recv`. See the destructor for
	// why this is not optional. The group is resumed first because a parked group's
	// fibers are not runnable and `tick` would skip them; every flag is raised so
	// that a walk in progress abandons at its next poll rather than finishing.
	if (_sched.group_parked(group_index(fiber_group::emitters)))
		_sched.resume_group(group_index(fiber_group::emitters));
	for (const tl::unique<reactor_lane>& each : _lanes)
		each->superseded.store(true, std::memory_order_relaxed);
	// BOUNDED, and the bound is a diagnostic rather than a policy: a reactor that
	// ignores its cancellation poll cannot be made to stop, and spinning here
	// for ever at shutdown would be worse than saying so and leaving.
	constexpr int ceiling = 4096;
	int slices = 0;
	while (_sched.runnable(group_mask(fiber_group::emitters))) {
		if (++slices > ceiling) {
			LESH_LOG(log::level::warn, log::category::reactor,
			         "a reactor fiber would not give up after %d slices", ceiling);
			break;
		}
		(void)_sched.tick(group_mask(fiber_group::emitters));
	}
}

std::size_t event_loop::reactor_slices(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr || lane->self == nullptr ? 0 : lane->self->slices();
}

std::size_t event_loop::reactor_computes(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->computes;
}

std::size_t event_loop::reactor_abandoned(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->abandoned;
}

std::size_t event_loop::reactor_yields(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->yields;
}

std::uint64_t event_loop::reactor_sends(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->inbox.sends();
}

std::size_t event_loop::reactor_superseded_sends(std::string_view reactor) const noexcept {
	const reactor_lane* const lane = lane_named(reactor);
	return lane == nullptr ? 0 : lane->inbox.superseded_sends();
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

// THE CURSOR'S SHAPE (#405): a block in vi command mode, a bar in every other,
// written when it changes - a keystroke that keeps the mode adds nothing - and
// the terminal's own again when the setting goes off.
void event_loop::append_cursor_shape(tl::small_string& out) {
	if (!_integrate)
		return;
	std::uint8_t shape = 0;
	if (_options.terminal.cursor)
		shape = terminal_integration::cursor_shape(
			_state.keymaps.mode() == leshper::keymap_registry::vi_command, _options.terminal.steady);
	if (shape != _terminal.modes().cursor_shape()) {
		terminal_integration::append_cursor_shape(out, shape);
		_terminal.cursor_shape_written(shape);
	}
}

void event_loop::write_cursor_shape() {
	tl::small_string out;
	append_cursor_shape(out);
	if (!out.empty() && _fds.output >= 0)
		write_all(_fds.output, out);
}

void event_loop::owe_init_hook() {
	_init_hook_owed = true;
	// The keys typed behind the line are for after it.
	if (has_line_hook(hook_line_init)) [[unlikely]]
		take_walk_tail(_typeahead);
}

void event_loop::render() {
	if (_state.columns == 0 || _state.rows == 0) {
		// "There is no honest picture of a screen whose size is unknown"
		// (layout.h). Not an error: the size arrives with the first read entry.
		// Nor a reason to hold idle work back for ever.
		start_idle_work();
		return;
	}

	leshper::layout_input in = input_for(_state, _options.prompt, _options.continuation);
	if (!_right_prompt_retired)
		in.right_prompt = _options.right_prompt;
	// THE LAST FRAME OF A LINE (#462) is the prompt and the text, whatever else
	// the state still has open, and the cursor at the text's end: what is
	// written next starts below all of it.
	if (_last_frame) {
		in.buffer = _state.buffer.text();
		in.cursor = _state.buffer.end_position();
		in.marks = &_state.marks;
		in.pager = nullptr;
		in.picker = nullptr;
		in.overlay = {};
	}
	const bool picking = _state.picker.active && !_last_frame;
	const bool paneled = !_state.panels.open.empty() && !_last_frame;
	// THE SEMANTIC PROMPT MARKS (#405): where OSC 133 A, P and B go.
	const bool marking = _integrate && _options.terminal.marks;
	in.semantic_marks = marking;
	in.mark_aid = std::string_view{_aid.data(), _aid.size()};
	// OSC 8 HYPERLINKS (#410) on the popup's paths: a terminal this loop
	// integrates with, the protocol layer on, and a host known to read them.
	in.links = _integrate && _options.terminal.protocols && hyperlink::host_reads_hyperlinks(_caps.host)
	           && !_state.pager.link_directory.empty();
	if (in.links)
		in.link_host = hostname();
	in.width = _options.width;
	in.width.clusters = in.width.clusters && _terminal_clusters;
	in.prompt_pen = _options.prompt_pen;
	in.text_pen = _options.text_pen;

	// The theme, caught up with whatever the registry has interned since the
	// last repaint. Here rather than at `attach_registry` because a binding may
	// intern a name at any time, and incremental so that it is a size comparison
	// on every repaint after the first - which is what keeps the repaint pin in
	// allocation_tests.cpp at zero with highlighting in it.
	if (_registry != nullptr) {
		// And the user's own opinion over it (#216), read live from the shell.
		// AFTER the sync and not instead of it: `sync` decides what an id looks
		// like by default and this decides whether the user disagreed, which is an
		// order and not a preference - a name interned this very frame must have
		// its default row in place before anything can restore it.
		//
		// AGAIN WHEN A SPEC NAMED A ROLE NOBODY HAD INTERNED (#381 follow-up):
		// `lighten(ui.float.bg,0.1)` must read the user's `LESH_COLOR_UI_FLOAT`,
		// so the pass interns `ui.float` and the next one binds it. Bounded by
		// the chain's length, and only on a pass that read a changed value.
		refresh_theme();
		in.theme = &_theme;
	}

	// THE PANELS (ADR-0023, #381): the state's open ones with the registry's
	// definitions, and their pens resolved through the same theme. Gated on one
	// being open, so a plain repaint pays one emptiness test.
	// The completion popup (#381) is drawn by the panel core too, with the same
	// pens, and without a definition in the registry.
	// So is an open picker (#381 step 4): its definition is the registry's
	// `history` or `directories`.
	const bool popup = in.pager != nullptr && in.pager->showing()
	                   && in.pager->menu == leshper::complete_menu::popup;
	if (popup || paneled || picking) {
		apply_chrome_settings();
		in.chrome = &_component_chrome[0];
		for (std::size_t c = 0; c < leshper::ui_component_count; ++c)
			in.component_chrome[c] = &_component_chrome[c];
	}
	if ((paneled || popup || picking) && _registry != nullptr) {
		if (paneled || picking)
			leshper::attach_panels(in, _state, _registry->panels);
		// EACH COMPONENT'S PENS, RESOLVED WHEN THE THEME CHANGED and read by
		// pointer otherwise (#381 follow-up): a paint does no lookup at all.
		for (std::size_t c = 0; c < leshper::ui_component_count; ++c) {
			if (!_registry->panels.roles_interned[c])
				continue;
			if (_component_pens_generation[c] != _theme.generation()) {
				leshper::resolve_panel_pens(_theme, _registry->panels.role_ids[c], _component_pens[c]);
				_component_pens_generation[c] = _theme.generation();
			}
			in.component_pen[c] = &_component_pens[c];
		}
		in.panel_pen = in.component_pen[0];
	}
	// THE MENU BELOW THE LINE (`menu.*`): its pens, interned the first
	// time it shows and resolved when the theme changes, copied per paint.
	if (in.pager != nullptr && in.pager->showing() && !popup && _registry != nullptr) {
		if (_menu_ids[0] == 0) {
			(void)lesh_style_intern(_registry, "menu", &_menu_ids[0]);
			(void)lesh_style_intern(_registry, "menu.selection", &_menu_ids[1]);
			(void)lesh_style_intern(_registry, "menu.header", &_menu_ids[2]);
			(void)lesh_style_intern(_registry, "menu.selection.text", &_menu_ids[3]);
			(void)lesh_style_intern(_registry, "menu.danger", &_menu_ids[4]);
			_theme.sync(_registry->styles, _registry->literal_pens);
			apply_theme_overrides(_registry->styles);
		}
		if (_menu_pens_generation != _theme.generation()) {
			const leshper::pager_pens plain{};
			_menu_pens.entry = _theme.over(_menu_ids[0], plain.entry);
			_menu_pens.selected = _theme.over(_menu_ids[1], plain.selected);
			_menu_pens.header = _theme.over(_menu_ids[2], plain.header);
			_menu_pens.selected_text = _theme.over(_menu_ids[3], plain.selected_text);
			_menu_pens.danger = _theme.over(_menu_ids[4], plain.entry);
			_menu_pens_generation = _theme.generation();
		}
		in.pager_pen = _menu_pens;
	}
	if (!_last_frame)
		in.message = _message;
	in.reserve_rows = _line_reserve;
	in.frame_top = _frame_top;
	in.save_under_rows = _save_under ? _save_under->rows_above() : 0;
	if (popup && _state.pager.stays && _have_previous)
		in.popup_stood = _previous.popup_stood;
	if (_registry != nullptr) {
		in.popup_look = &_registry->completion.popup;
		in.kinds = &_registry->kinds;
	}
	// A POPUP AN ACTION OPENED (`complete_popup` on a key while `menu` names
	// another menu) asks for the frame's row at its first paint, once per
	// prompt: the prompt did not ask, because nothing said a popup would come.
	// The answer places it from the next paint on.
	if (popup && !_position_tried && !_position_asked && _frame_top == leshper::no_frame_top) {
		_position_tried = true;
		_ask_position = _options.manage_terminal;
	}

	// THE FILE PALETTE, RESOLVED PER PAINT AND HANDED DOWN (#229). This is the
	// one place the two sides can meet: the pager colours by `(kind, name)`
	// through a palette it is handed and cannot name `LS_COLORS` itself -
	// `lesh_leshper` links `lesh_substrate` and nothing else, and keeping it
	// that way is the boundary's whole point - while THIS side reads shell
	// state through `shell_knowledge` exactly as the theme overrides above do.
	// The four variables are read off SHELL STATE and never `getenv`, for
	// #218's reason: the shell never syncs exports back to `environ`, and a
	// menu reading `environ` would disagree with the `ls` builtin it exists to
	// match. Resolving EVERY paint is what #228's contract asks for - the
	// reference is valid until the next resolve with different arguments, so it
	// must be taken fresh inside the turn and never cached across a yield - and
	// what makes it affordable is the same contract's cache: a Tab, and every
	// menu-narrowing keystroke after it, is four `string_view` compares and zero
	// allocation unless a variable actually changed. Gated on the pager
	// SHOWING so a plain repaint - the steady state the allocation pin in
	// allocation_tests.cpp measures - reads no variables at all.
	//
	// WHY THE MENU HONOURS NO `--color`-STYLE SUPPRESSION: `--color` and
	// `CLICOLOR` govern when one `ls` INVOCATION activates colour on a stream
	// that may be a pipe; the menu is always a terminal and is not an `ls`
	// invocation, so those flags have no jurisdiction here - which is zsh's and
	// fish's answer too (zsh colours its listings by its own `list-colors`
	// style, fish by its own theme; neither reads ls's flags). Where they gate
	// on their own configuration, this menu gates on the palette's own
	// liveness: `LS_COLORS`/`LSCOLORS` when set, the gated index defaults when
	// not - default-on, fish's choice and the one #229's acceptance list fixes
	// ("unset both gives the index defaults") - and a poisoned `LS_COLORS` or a
	// TERM/COLORTERM pair the gate refuses paints plain, exactly as `ls` goes
	// plain on the same inputs.
	//
	// `lesh.complete{ colors = "none" }` (#371) turns it off: one field load,
	// and the variables are not read at all.
	const bool menu_colors =
		_registry == nullptr || _registry->completion.colors == leshper::complete_colors::ls;
	if (menu_colors && in.pager != nullptr && in.pager->showing() && _shell_knowledge != nullptr) {
		const auto shell_var = [this](const char* name) -> std::string_view {
			std::string_view value;
			if (!_shell_knowledge->variable(name, value))
				return {};  // null data: UNSET, the facility's own convention
			return value.data() != nullptr ? value : std::string_view{""};
		};
		in.file_colors = &file_palette::resolve(shell_var("LS_COLORS"), shell_var("LSCOLORS"),
		                                        shell_var("TERM"), shell_var("COLORTERM"));
	}

	// INTO THE SPARE BUFFER (#293): `_next` is the frame before last, whose
	// cells `lay_out` resets and reuses. The swap below makes this frame the
	// previous one. A repaint the size of the last two allocates nothing.
	lay_out(_pool, in, _next);
	const leshper::layout& desired = _next;
	const std::uint16_t reserve_grew =
		desired.reserve_rows > _line_reserve
			? static_cast<std::uint16_t>(desired.reserve_rows - _line_reserve)
			: 0;
	_line_reserve = desired.reserve_rows;

	_out.clear();
	// THE FRAME'S BRACKET (#411): synchronized output from its first byte to
	// its last, in this one buffer and this one write. Nothing written, no
	// markers either - `close` takes the begin back out.
	const leshper::synchronized_output& sync = _terminal.synchronized();
	const std::size_t opened = sync.open(_out);
	// WHAT A NEW PROMPT OWES THE TERMINAL (#405) - D, OSC 7, the title -
	// leads its first frame's bytes, in the same write. A clear-screen's home
	// and erase wait here too (#411), so the cleared screen and the frame on it
	// show together.
	if (!_integration_owed.empty()) {
		_out.append(_integration_owed);
		_integration_owed.clear();
	}
	// `lesh.term.osc`'s (#410), inside the same bracket.
	if (!_osc_owed.empty()) {
		_out.append(_osc_owed);
		_osc_owed.clear();
	}
	// A PROMPT THAT CHANGED IS PAINTED WHOLE when the marks are on (#405): a
	// diff would rewrite prompt cells with the terminal in its input state,
	// and the marks are written only among a repaint's cells. Async prompt
	// updates, a reset-prompt and a new continuation prompt all land here; a
	// keystroke compares two strings.
	const leshper::semantic_marks* const marks = marking ? &desired.prompt_marks : nullptr;
	const bool prompt_moved =
		marking && _have_previous
		&& (std::string_view{in.prompt} != std::string_view{_previous_input.prompt}
		    || std::string_view{in.continuation} != std::string_view{_previous_input.continuation});
	// A NEW THEME REPAINTS IN PLACE (#426): every pen may have changed, and the
	// frame is still on the screen, so it goes the replacing way below.
	const bool in_place = std::exchange(_repaint_in_place, false);
	if (_have_previous && !prompt_moved && !in_place && can_diff(_previous, desired)) {
		_blitter.update_into(_previous.screen, desired.screen, _out);
	} else if (_have_previous) {
		// A REPAINT WITH A FRAME STILL ON SCREEN (#185, F-38): a resize or a frame
		// that changed HEIGHT - a menu opening or closing does that too - which is
		// what reaches here with a previous frame: `can_diff` answers no exactly
		// when the sizes differ, and every path that leaves the screen showing
		// something that is not ours drops `_have_previous` instead. So there is a
		// frame to REPLACE, and painting from where the cursor happens to be is
		// what put a second copy of the prompt below the first, once per resize.
		//
		// The frame's ROW COUNT rides along (#231): rows of `desired` beyond it do
		// not exist on the screen yet, and handing the count to the blitter is
		// what lets it create them with `\n` - a deliberate scroll when the frame
		// sits on the screen's last row - instead of an ESC[B that clamps there
		// and paints the menu over the input line.
		replaced_frame frame = frame_top_above_cursor();
		// A RESERVE MADE THIS PAINT (#381, B15): the screen scrolls by its rows
		// BEFORE the frame is painted, so the prompt keeps its screen row and the
		// rows the popup takes above it are the scrolled-up output's, which goes
		// into the scrollback rather than under the popup. Down to the screen's
		// last row, a newline per row, and back up: the cursor ends on the row it
		// started on, now that many rows further from the frame's top.
		if (reserve_grew > 0 && _frame_top != leshper::no_frame_top) {
			const int cursor = _frame_top + _previous.screen.cursor().row;
			const int below = std::max(0, static_cast<int>(_state.rows) - 1 - cursor);
			char move[16];
			if (below > 0) {
				const int n = std::snprintf(move, sizeof move, "\x1b[%dB", below);
				_out.append(std::string_view{move, static_cast<std::size_t>(n)});
			}
			for (std::uint16_t i = 0; i < reserve_grew; ++i)
				_out.push_back('\n');
			if (below > 0) {
				const int n = std::snprintf(move, sizeof move, "\x1b[%dA", below);
				_out.append(std::string_view{move, static_cast<std::size_t>(n)});
			}
			frame.top.row = static_cast<std::uint16_t>(frame.top.row + reserve_grew);
			frame.rows = static_cast<std::uint16_t>(frame.rows + reserve_grew);
			_frame_top = static_cast<std::uint16_t>(std::max(0, _frame_top - reserve_grew));
		}
		LESH_LOG(log::level::debug, log::category::render,
		         "repaint: the frame's top is %u row(s) up, %u row(s) shown (%s)",
		         static_cast<unsigned>(frame.top.row), static_cast<unsigned>(frame.rows),
		         _options.assume_reflow ? "reflowed" : "unreflowed");
		_blitter.paint_from(frame.top, frame.rows, desired.screen, _out, marks);
	} else {
		// The first paint of a read: the cursor IS at the surface's origin,
		// because the shell has just written the newline that put it there.
		// Wherever that is on screen, nothing known about the last frame holds.
		_frame_top = leshper::no_frame_top;
		_position_asked = false;
		_blitter.paint_into(desired.screen, _out, marks);
	}

	append_cursor_shape(_out);
	sync.close(_out, opened);

	if (!_out.empty() && _fds.output >= 0) {
		// #98: the redraw goes out through the loop, like every other byte the
		// terminal receives. The blitter produced them and touched no fd.
		if (!write_all(_fds.output, _out)) {
			LESH_LOG(log::level::error, log::category::render, "terminal write failed: %s",
			         std::strerror(errno));
			_exiting = true;
		}
	}

	// THE FRAME'S SCREEN ROW, KEPT (#381): a frame that grew past the screen's
	// bottom scrolled it, which moved its top up. An answer still awaited
	// learns the same from the tallest frame painted since it was asked.
	if (_frame_top != leshper::no_frame_top)
		_frame_top = static_cast<std::uint16_t>(
			std::max(0, std::min<int>(_frame_top, _state.rows - desired.screen.rows())));
	if (_position_asked)
		_rows_since_ask = std::max(_rows_since_ask, desired.screen.rows());
	// AND ASKED, once per prompt, after its first paint so the answer names the
	// row the cursor is on in a frame that is on screen. Never waited for: the
	// answer arrives as input, and a terminal that never answers leaves the
	// row unknown, which is the popup opening below.
	if (_ask_position && _fds.output >= 0) {
		_ask_position = false;
		if (write_all(_fds.output, "\x1b[?6n")) {
			_decoder.expect_position();
			_position_asked = true;
			_position_cursor_row = desired.screen.cursor().row;
			_rows_since_ask = desired.screen.rows();
		}
	}

	// A swap of two layouts trades their vectors' storage, and allocates nothing.
	swap(_previous, _next);  // layout's own: the used panel slots only
	_have_previous = true;
	_state.suggestion_hidden = _previous.rest_hidden;
	// The popup over the output, or off it, and a snapshot owed (#406).
	if (_save_under) {
		paint_save_under(_previous);
		consider_save_under();
	}
	// The input beside the picture, so the next repaint can ask where the
	// terminal has since moved this frame's top row to (#185). `assign` into
	// strings that already have the capacity, which is what keeps the repaint
	// at the zero `AWarmLoopRepaintAllocatesNothing` pins.
	_previous_input.prompt.assign(in.prompt);
	_previous_input.continuation.assign(in.continuation);
	_previous_input.buffer.assign(in.buffer);
	_previous_input.cursor = in.cursor;
	_previous_input.width = in.width;
	_previous_input.rows = in.rows;
	_previous_input.prompt_pen = in.prompt_pen;
	_previous_input.text_pen = in.text_pen;
	LESH_LOG_TRACE(log::category::render, "rendered %zu bytes", _out.size());
	// THE FRAME IS OUT, so whatever was waiting for it may start (#356).
	start_idle_work();
}

// The user's palette, over leshper's (#216; §6.10's grammar, #101's "the shell's
// variables ARE the configuration").
//
// FISH'S MODEL AND NOT A THEME FILE. Configuration is shell variables, read
// live: `LESH_COLOR_KEYWORD=blue` at the prompt takes effect on the next
// repaint, `unset` puts the default back, and neither needs a reload verb, a
// file format or a place to keep one. The only thing that had to be invented is
// the name, and `derive_color_variable` above invents it once per id.
//
// WHAT THIS COSTS PER REPAINT, because the pin in allocation_tests.cpp is the
// reason the shape is what it is: one `variable()` lookup per interned id -
// a transparent-hash probe of the shell's own map, no key constructed - and one
// `string_view` compare against bytes this loop already owns. Nothing is
// allocated while the answers hold still, which for a session that set its
// colours in `~/.leshrc` is every repaint after the first. The three things that
// DO allocate all happen on change: a new id's derived name, a changed value's
// copy, and neither is on the steady-state path.
//
// EVERY BRANCH IS A CASE OF ONE QUESTION - what does this id look like NOW - and
// the four answers are worth naming because three of them are easy to get wrong:
// absent-and-was-absent must not re-bind the default (that would make `sync`'s
// incrementality a lie for any id a `bind` had customized), present-and-unchanged
// must not re-parse (a refused spec would be re-parsed every frame forever), and
// absent-after-present must restore rather than leave the last override standing.
//
// SILENT ON A REFUSED SPEC, which is fish's behaviour and the only one available
// here: the render path has no place to put a diagnostic that would not be
// erased by the next frame, and a shell that printed a warning per repaint over
// a typo in `~/.leshrc` would be unusable. The pen stays at its default and the
// raw bytes are remembered so the cost is one parse, not one per frame.
void event_loop::refresh_theme() {
	for (;;) {
		const std::size_t interned = _registry->styles.size();
		_theme.sync(_registry->styles, _registry->literal_pens);
		apply_theme_overrides(_registry->styles);
		if (_registry->styles.size() == interned)
			break;
	}
}

void event_loop::apply_theme_overrides(
	const tl::vector<tl::small_string>& names) {
	// The rows for whatever has been interned since last time, appended in id
	// order so the vector's index IS the id - the same identity `style_table`
	// relies on, and the reason neither side needs a map.
	//
	// UNCONDITIONALLY, even with no knowledge attached. A loop that is later given
	// one must not then have to rediscover the defaults of ids interned before it
	// arrived, and the growth is bounded by the intern table either way.
	while (_theme_overrides.size() < names.size()) {
		const std::size_t id = _theme_overrides.size();
		theme_override row;
		// A LITERAL PEN (#310) has an empty name and no variable: no theme
		// recolours it, so its row is skipped below and costs no lookup.
		row.literal = id != 0 && names[id].empty();
		if (row.literal) {
			_theme_overrides.push_back(std::move(row));
			continue;
		}
		derive_color_variable(names[id], row.name);
		_theme_overrides.push_back(std::move(row));
	}

	if (_shell_knowledge == nullptr)
		return;

	// NOTHING MOVED, NOTHING TO READ (#381 follow-up): the shell counts its
	// writes to the UI's variables, and with no write and no new id since the
	// last pass the answers are the ones already bound. One compare a repaint,
	// where the pass is a variable lookup per interned id.
	std::uint64_t generation = 0;
	const bool counted = _shell_knowledge->ui_settings_generation(generation);
	if (counted && _theme_seen_valid && generation == _theme_seen
	    && _theme_scanned == _theme_overrides.size())
		return;
	_theme_seen = generation;
	_theme_seen_valid = counted;
	_theme_scanned = _theme_overrides.size();

	// ONE RESOLUTION for the whole pass, however many rows it binds.
	_theme.begin_batch();
	struct batch_end {
		leshper::style_table& theme;
		~batch_end() { theme.end_batch(); }
	} ending{_theme};

	// FROM 1, because id 0 is abi.h's LESH_STYLE_NONE. The registry seeds its
	// intern table with an empty name at that index and `style_table::knows`
	// refuses it outright, so it has no pen to override and no name to derive one
	// from.
	for (std::size_t id = 1; id < _theme_overrides.size(); ++id) {
		theme_override& row = _theme_overrides[id];
		if (row.literal)
			continue;
		// Back to the catalogue's default - its pen or link, and its adaptive
		// spec. A name with no row at all - a plugin's own vocabulary - goes
		// back to theme.h's degradation: the id is unknown again and `over`
		// hands the caller's pen straight back, which is ordinary text rather
		// than a colour nobody chose.
		const auto restore_default = [&] { _theme.restore(static_cast<std::uint32_t>(id)); };

		std::string_view value;
		if (!_shell_knowledge->variable(row.name, value)) {
			if (!row.present)
				continue;
			row.present = false;
			row.last.clear();
			restore_default();
			continue;
		}

		if (row.present && value == row.last)
			continue;

		row.present = true;
		row.last.assign(value);
		++_theme_parses;
		// EMPTY IS NOT INVALID. `style_grammar` defines the empty spec as the legal
		// "no styling" and answers `style{}`, which is the user's "uncolor this" -
		// a bound row that paints plain text, and a different statement from an
		// unset variable, which puts the default back.
		// A THEME SPEC (#381 follow-up): the style grammar plus derived
		// colours, evaluated here, once, and stored.
		if (!_theme.bind_spec(static_cast<std::uint32_t>(id), value)) {
			restore_default();
			continue;
		}
		if (_registry != nullptr && value.find('(') != std::string_view::npos) {
			const leshper::theme_spec_parse parsed = leshper::parse_theme_spec(value);
			for (const std::string_view expr : {parsed.fg_expr, parsed.bg_expr})
				leshper::for_each_color_reference(expr, [&](std::string_view role) {
					const tl::small_string name{role};
					std::uint32_t ignored = 0;
					(void)lesh_style_intern(_registry, name.c_str(), &ignored);
				});
		}
	}
}

// THE CHROME SETTINGS (#381 follow-up): `LESH_UI_CHROME` and each component's
// `LESH_<SCOPE>_CHROME`, read under the same count as the theme and parsed only
// when a value changed. Each component's chrome - the global one, the
// component's default, the user's - is made here and read by pointer at paint.
// A value that does not parse is that scope's default, silently, as a refused
// `LESH_COLOR_*` is; the session reports it at the command boundary.
void event_loop::apply_chrome_settings() {
	bool changed = !_chrome_made;
	if (_shell_knowledge != nullptr) {
		std::uint64_t generation = 0;
		const bool counted = _shell_knowledge->ui_settings_generation(generation);
		if (!(counted && _chrome_seen_valid && generation == _chrome_seen)) {
			_chrome_seen = generation;
			_chrome_seen_valid = counted;
			for (std::size_t c = 0; c < leshper::ui_component_count; ++c) {
				chrome_row& row = _chrome_rows[c];
				std::string_view value;
				const bool present = _shell_knowledge->variable(leshper::chrome_variables[c], value);
				if (present == row.present && (!present || value == std::string_view{row.last}))
					continue;
				row.present = present;
				row.last.assign(present ? value : std::string_view{});
				++_chrome_parses;
				if (!present || !row.setting.assign(value))
					row.setting.clear();
				changed = true;
			}
		}
	}
	if (!changed)
		return;
	_chrome_made = true;
	_component_chrome[0] = leshper::resolve_chrome(leshper::default_panel_chrome, _chrome_rows[0].setting.over());
	for (std::size_t c = 1; c < leshper::ui_component_count; ++c)
		_component_chrome[c] = leshper::component_chrome(
			leshper::default_panel_chrome, static_cast<leshper::ui_component>(c), _chrome_rows[0].setting.over(),
			_chrome_rows[c].setting.over());
}

event_loop::replaced_frame event_loop::frame_top_above_cursor() {
	// A NON-REFLOWING TERMINAL LEFT THE ROWS WHERE THEY WERE, so the frame's top
	// is as many rows up as it was before the resize - which is what the picture
	// we painted already says - and so is its height.
	if (!_options.assume_reflow)
		return {_previous.screen.cursor(), _previous.screen.rows()};

	// AND NOTHING WAS REWRAPPED WHEN THE SIZE IS THE SAME: a frame that only
	// changed height, as a menu or a suggestion that wraps makes it. The picture
	// is what is on the screen, with the text drawn into the line (a suggestion)
	// that the re-layout below does not know.
	if (_previous.screen.columns() == _state.columns && _previous_input.rows == _state.rows)
		return {_previous.screen.cursor(), _previous.screen.rows()};

	// A REFLOWING ONE REWRAPPED THEM, and the honest answer is the same input
	// laid out at the size the terminal is now: the row the cursor lands on IS
	// how far below that frame's top row the terminal's cursor now sits. Hard
	// newlines survive this for free - `lay_out` starts a new row at one either
	// way - which is why the answer is a re-layout rather than arithmetic on the
	// old row count.
	//
	// AND THE FRAME IT REWRAPPED IS THE ONE WE PAINTED (#189): the blitter writes
	// a soft-wrapped row through the right edge, so the terminal holds those rows
	// as one logical line and rewraps them exactly as this re-layout does. While
	// it did not - while every row was painted as a hard line - this count was
	// right about a frame nobody had drawn.
	leshper::layout_input was;
	was.prompt = _previous_input.prompt;
	was.continuation = _previous_input.continuation;
	was.buffer = _previous_input.buffer;
	was.cursor = _previous_input.cursor;
	was.width = _previous_input.width;
	was.prompt_pen = _previous_input.prompt_pen;
	was.text_pen = _previous_input.text_pen;
	// The reserve is rows above the edit line, so the cursor sits that much
	// lower in the frame (#381).
	was.reserve_rows = _previous.reserve_rows;
	was.columns = _state.columns;
	was.rows = _state.rows;
	// THE ROW COUNT DELIBERATELY UNDER-COUNTS THE PAGER (#231): `was` carries no
	// pager, so a frame that had one reads as its edit rows alone. Honest, because
	// how a terminal reflowed the MENU rows is not knowable from here - and safe
	// in exactly one direction: a row reported missing that in fact exists costs a
	// `\n` where ESC[B would have done, an identical one-row move anywhere above
	// the screen's bottom; a row reported existing that is not there is the ESC[B
	// clamp this ticket is about. Under-report, never over-report.
	lay_out(_pool, was, _reflowed);
	return {_reflowed.screen.cursor(), _reflowed.screen.rows()};
}

// ---------------------------------------------------------------------------
// Quiesce
// ---------------------------------------------------------------------------

void event_loop::quiesce(bool runs) {
	if (!_quiesced) {
		// THE EMITTERS DIE AT ACCEPT - "cancel, park", in the owner's words, and
		// not kill. Every flag is raised first, so a walk in progress abandons at
		// its next poll and `apply_reactor_batch` declines whatever it produced;
		// then the group's bit goes down, which makes every one of them unrunnable
		// in one store (#200). The fibers stay alive and own nothing of the dead
		// line, and the next line's first send is waiting for them at the resume.
		for (const tl::unique<reactor_lane>& each : _lanes)
			each->superseded.store(true, std::memory_order_relaxed);
		// And every rerun asked for the line (#424): an animation is the line's,
		// and a command's output is no place for its frames.
		cancel_reactor_wakes();
		// ONE OF THE TWO PHASE WRITES, and the derivation runs one way only: the
		// group bit is written FROM the phase and never independently.
		_phase = phase::executing;
		_sched.park_group(group_index(fiber_group::emitters));
		// And the idle work with them (#356): it touches what the command may
		// change, and it comes back with the next frame, not with the resume.
		_sched.park_group(group_index(fiber_group::idle));
		// Whatever runs gets the terminal's own cursor shape (#405): the mode
		// stack's restore carries it in `leave_raw` below (#410). An accepted
		// line already said so in its own write.
		// And the screen reads (#406): a read in flight resumes, out of time, at
		// the next prompt's first wake and finds its generation gone.
		_sched.park_group(group_index(fiber_group::save_under));
		if (_options.manage_terminal) {
			settle_keyboard_query();
			if (_keys_owed && !_per_byte_reads)
				gather_keys_for_command(clock::now());
			if (_keys_owed)
				drop_keys_if_interrupted();
			// PUSHED WHILE RAW (#396), where the queue can be counted. The input
			// flags (ICRNL) apply as they are pushed; turning ICANON on then
			// makes them the command's line, and the BSD driver echoes them
			// when it is read (PENDIN) - keys bash's readline left unread get
			// the same.
			//
			// A CTRL-Z AMONG THEM IS THE COMMAND'S, AS A SIGNAL (#483), and the
			// runtime delivers it. What cannot be read back - per byte, or typed
			// since - it looks for on the terminal once that is cooked, which
			// echoes what is there; so not when keys were pushed.
			if (!_for_command.empty())
				push_keys_to_command();
			else if (_keys_owed)
				runtime::look_for_stop_key();
			if (_keys_owed && _per_byte_reads)
				note_stop_among(_typeahead, 0);
			// Before the driver makes signals again.
			if (runs)
				runtime::open_line_for_keys();
			_terminal.leave_raw();
		}
		_keys_owed = false;
		_decoder.reset();
	}
	// IDEMPOTENT: a second call finds the bit up and does nothing. Nothing nests -
	// see the header.
	_quiesced = true;
}

void event_loop::resume_after_execution() {
	LESH_ASSERT(_quiesced && "a resume with nothing parked is a caller that lost track");
	_quiesced = false;
	const bool stop_left = runtime::forget_stop_key();
	// THE SECOND PHASE WRITE. `execute` has returned, so the history append has
	// already happened inside `session::execute` and the prompt is refreshed on
	// the way out of the command; `boundary` is that instant, and it is the phase
	// an `observers` group would still be runnable in.
	_phase = phase::boundary;
	if (_options.manage_terminal) {
		// The order is the read-entry order, because that is what this is: the
		// terminal comes back, then the modes, then the size.
		ignore_background_write_signals();
		_terminal.reclaim();
		want_event_modes();
		_terminal.enter_raw();
		runtime::end_line_for_keys();
	}
	// Unless the line read some of what was before it: where it stood is gone.
	if (_stop_behind != 0
	    && (!stop_left || _terminal.queued_input() < static_cast<int>(_stop_behind)))
		_stop_behind = 0;
	// The counter only; see `enter_read`. The command that just ran may well have
	// been a `trap`, but the side that ran it re-asserts before it hands the loop
	// back - one thread writes dispositions (#142).
	if (_signals != nullptr)
		_resizes_seen = _signals->resize_count();
	refresh_size_from_terminal();
	// The screen is whatever the command left behind, so there is nothing to
	// diff against: the next render is a full repaint.
	_have_previous = false;
	_needs_render = true;
	// AND THE EDITOR IS BACK. The emitters are runnable again from here, and
	// each of them is parked on `recv` owning nothing of the line that just
	// ran - the supersede at `quiesce` is what made that true.
	if (_save_under)
		_save_under->new_prompt();
	_phase = phase::editing;
	_sched.resume_group(group_index(fiber_group::emitters));
}

void event_loop::assert_quiesced() const noexcept {
	// TWO CLAUSES SINCE #203, and both of them are checks rather than echoes. The
	// group's bit and the park flag are stores `quiesce()` made a few lines up -
	// asserting them proved that an assignment assigns. What is worth asserting
	// is what the code around them CLAIMS:
	//
	// NO EMITTER IS MID-SLICE. Structurally true - the host is the only resumer,
	// every yield returns there, and nothing a reactor can reach forks - and
	// #91 chose crash-on-violation over `pthread_atfork` precisely so that the day
	// somebody adds a fork site inside a slice, the sanitized gate says so.
	const fiber::fiber* const running = _sched.current();
	LESH_ASSERT(running == nullptr
	            || running->group() != group_index(fiber_group::emitters));
	(void)running;   // `LESH_ASSERT` is nothing in Release
	// The other half, and the one only the loop can check: a fork taken with the
	// terminal still in raw mode gives the child a terminal it cannot use.
	LESH_ASSERT(!_options.manage_terminal || !_terminal.raw());
}

// ---------------------------------------------------------------------------
// Accept, and the port
// ---------------------------------------------------------------------------

void event_loop::settle_marks() {
	for (const tl::unique<reactor_lane>& each : _lanes) {
		reactor_lane& lane = *each;
		// `applied`: a rerun may be pending for a line it has answered already.
		if (!lane.owes || lane.fn == nullptr || lane.applied == _state.gen)
			continue;
		// THE HIGHLIGHTER ANSWERS NOW. The send replaces whatever it was doing, so
		// its one slice gives that up, takes this and runs to the end: a parse of
		// microseconds, and questions to the shell's tables and the system's disk
		// (`editor_host::classify_command_at_once`).
		if (lane.host_stamped && !_sched.group_parked(group_index(fiber_group::emitters))) {
			send_to_lane(lane, LESH_EVENT_BUFFER_CHANGED, true, tick_now());
			lane.arriving.at_once = true;
			_sched.run_one_slice(*lane.self);
			if (!lane.owes)
				continue;
		}
		// ANYBODY ELSE IS NOT WAITED FOR: a history walk, a Lua function. What they
		// said was about an earlier line - colours on the wrong bytes, a suggestion
		// in the middle of the text - so it goes.
		if (_state.marks.forget(lane.name))
			_needs_render = true;
	}
}

void event_loop::settle_line(bool accepted) {
	if (_fds.output < 0)
		return;
	settle_marks();
	// A SUGGESTION NOBODY TOOK IS NOT PART OF THE LINE, and neither is any other
	// text drawn into it: fish and zsh-autosuggestions take theirs off too.
	_state.marks.drop_texts();
	// The rows kept free for a popup above the line go with it (#381), and no
	// question goes to the terminal: its answer would be the command's.
	_line_reserve = 0;
	_ask_position = false;
	// TRANSIENT_RPROMPT (#370) is about accepted lines. Off - zsh's default - the
	// right prompt stays in the scrollback.
	_right_prompt_retired = accepted && _options.transient_right_prompt;
	_last_frame = true;
	render();
	_last_frame = false;
	_right_prompt_retired = false;
}

std::optional<std::int32_t> event_loop::accept_current_line() {
	// `zle-line-finish` (#488), which may still change the line and its prompt.
	if (*_line_hooks != 0 && !run_finish_hooks()) [[unlikely]]
		return std::nullopt;
	_position_asked = false;
	_accepted.assign(_state.buffer.text());

	// A LINE ACCEPTED WITH NO FRAME ON SCREEN gets one first (#186 step 2). A
	// bound function's `leshper accept-line` arrives here with the frame erased
	// for the function and its repaint still owed - and the scrollback should
	// read as Enter's does, the prompt and the line that ran above its output,
	// not the output under whatever the function drew.
	//
	// AND SO DOES ONE WHOSE FRAME IS BEHIND IT (#462): the keys before this Enter
	// may have come in the same read, with no frame between, or in the turns the
	// highlighter was still at work. What stays on the screen is the line that
	// runs, in its colours, whatever the timing was.
	settle_line(true);
	// The output under a popup back before the newline (#406).
	settle_save_under();

	// The last frame left the cursor at the end of the text, so the command's
	// output starts on a fresh row below the whole of it (F-39).
	// THE COMMAND STARTS (#405), in the same write: OSC 133;C, the command
	// as the title, the terminal's own cursor shape. A blank line runs
	// nothing, so its prompt's D is bare.
	// An osc still waiting for a frame goes first (#410).
	_accept_bytes.assign(_osc_owed);
	_osc_owed.clear();
	_accept_bytes.append(std::string_view{"\r\n"});
	if (_integrate) {
		const bool blank = std::all_of(_accepted.begin(), _accepted.end(), [](char c) {
			return c == ' ' || c == '\t' || c == '\n';
		});
		if (!blank && _options.terminal.marks) {
			terminal_integration::append_command_start(_accept_bytes);
			_command_ran = true;
		}
		if (!blank && _options.terminal.title)
			terminal_integration::append_title(_accept_bytes, _accepted);
		// #409's: Rex's status says working, the progress bar goes up.
		_line_ran = !blank;
		if (!blank)
			append_command_signals(_accept_bytes);
		if (_terminal.modes().cursor_shape() != 0) {
			terminal_integration::append_cursor_shape(_accept_bytes, 0);
			_terminal.cursor_shape_written(0);
		}
	}
	if (_fds.output >= 0)
		write_all(_fds.output, _accept_bytes);
	_have_previous = false;

	// THE KEYS TYPED AFTER THIS ENTER ARE THE COMMAND'S (#264), as they are in
	// bash, zsh and fish - `quiesce` hands them back to the terminal.
	take_keys_for_command();

	// PARK, THEN RESTORE, THEN CALL. In that order, and the order is the whole of
	// quiesce: the fork happens inside `execute`, on this thread, so the emitters
	// have to be parked and the terminal handed back BEFORE the call is made.
	// #201 shortened the distance between the park and the fork from a channel to
	// a stack frame; it did not change what has to be true at it.
	quiesce(std::string_view{_accepted}.find_first_not_of(" \t\n") != std::string_view::npos);
	assert_quiesced();

	std::optional<std::int32_t> status;
	if (_shell != nullptr) {
		status = run_the_line(_accepted);
		_exit_status = *status;
	}
	_command_status = status.value_or(0);

	// THE LINE THAT JUST RAN MAY HAVE BEEN AN `exit` (#152). Only the shell can
	// know that, and it says so by `request_stop()` from inside the call above -
	// so the flag is settled by the time it is read here, and reading it here is
	// the whole point: one line further down the loop lays out a fresh prompt for
	// a line nobody will ever type, paints it, and the process exits out from
	// under it, leaving the user's parent shell to start its own prompt after
	// `$ `. The unpark still happens - the park depth is a balance and
	// `leave_read` is owed a terminal to hand back - but the repaint does not.
	// OR THE LOOP ITSELF IS DONE (#211 §4.1): a poll that failed while the command
	// ran leaves `_exiting` up, and a fresh prompt painted onto a terminal that has
	// gone is the same mistake as one painted for a line nobody will type.
	const bool ending = _stopping || _exiting;

	resume_after_execution();

	if (ending) {
		_exiting = true;
		return status;
	}

	// The decorations go with the line they were computed for. Not because they
	// are stale - the drop rule would sort that out - but because they are
	// anchored to BYTE OFFSETS in a buffer that is about to be emptied, and a
	// suggestion left standing over an empty prompt is a suggestion for a line
	// that has already run.
	//
	// The offers go with them (#144). A proposal carries no offsets, so the first
	// reason does not reach it - but the second does, and more plainly: a
	// proposal is what this line would BECOME, and this line has just run.
	_state.marks.clear();
	_state.proposals.clear();

	// A fresh line: the accepted text is gone, and so is its history. Undo
	// never walks back into a command that has already run - Ctrl-_ on a fresh
	// prompt does nothing, as in zsh and readline (F-1 as amended by #173). The
	// reset keeps the history's storage, which is what lets the next line's
	// typing cost no heap.
	if (!_state.buffer.text().empty())
		apply_edit(_state, leshper::position{}, _state.buffer.end_position(), "");
	// And a line `push-line` set aside takes its place (#374): zsh's buffer
	// stack, popped at the next prompt. Before the undo reset, so Ctrl-_ on
	// the restored line does not empty it again.
	leshper::restore_pushed_line(_state);
	_state.undo.reset();
	// And so is the history walk (#253): the next Up starts from the newest
	// entry with an empty draft, whatever this line recalled.
	_state.walk.end();
	start_line_mode();
	// A picker accept closed its picker before the line was accepted; this is
	// for an accept that came some other way while one was open (#251).
	leshper::end_picker(_state);
	leshper::close_completion(_state);
	begin_prompt_integration();
	_needs_render = true;
	render();
	owe_init_hook();
	return status;
}

namespace {

// Moves the typed events of `from[begin..]` onto `into`, keeping the rest in
// order. Compacted in place, so nothing before `begin` moves.
void take_typed(tl::vector<leshper::event>& from, std::size_t begin,
                tl::vector<leshper::event>& into) {
	if (begin >= from.size())
		return;
	auto keep = from.begin() + static_cast<std::ptrdiff_t>(begin);
	for (auto at = keep; at != from.end(); ++at) {
		if (is_typed(*at))
			into.push_back(std::move(*at));
		else
			*keep++ = std::move(*at);
	}
	from.erase(keep, from.end());
}

} // namespace

void event_loop::take_keys_for_command() {
	// ONLY WHERE THERE IS A KERNEL QUEUE TO PUT THEM ON, only from the outer walk
	// (a pick's own walk keeps its keys, #251), and only for a line that runs
	// something: a blank line's Enter starts no command, and its type-ahead is
	// the next prompt's exactly as before.
	if (!_options.manage_terminal || _walk_depth != 1 || _picking)
		return;
	if (std::all_of(_accepted.begin(), _accepted.end(),
	                [](char c) { return c == ' ' || c == '\t' || c == '\n'; }))
		return;
	_keys_owed = true;
	if (_per_byte_reads)
		return;
	// A CTRL-C BEHIND SOME OF THEM is the command's, and those went with it.
	for (std::size_t at = _carried_events.size(); at-- > _walk_at + 1;) {
		const auto* signal = std::get_if<leshper::signal_event>(&_carried_events[at]);
		if (signal != nullptr && signal->signal_number == SIGINT && interrupt_owed()) {
			drop_typed(_carried_events, _walk_at + 1, at);
			break;
		}
	}
	// THE TAIL OF THE WALK, keys and pastes only: a signal, a resize, a worker's
	// answer stay where they are and are walked after the command, as before.
	// The event being handled, at `_walk_at`, does not move.
	take_typed(_carried_events, _walk_at + 1, _for_command);
}

void event_loop::gather_keys_for_command(leshper::input_instant now) {
	// What the keyboard settle read while the answer was outstanding was typed
	// after the Enter too.
	take_typed(_typeahead, 0, _for_command);
	// NOTHING LEFT OVER IS THE COMMON ACCEPT, and one question settles it: a
	// Ctrl-Z typed since the turn's read has to be found while it can be (#483).
	if (_for_command.empty() && _terminal.queued_input() <= 0)
		return;
	// No kernel queue to put them on: they are the next prompt's, as before.
	if (!_terminal.is_terminal()) {
		_typeahead.insert(_typeahead.begin(), std::make_move_iterator(_for_command.begin()),
		                  std::make_move_iterator(_for_command.end()));
		_for_command.clear();
		return;
	}
	// THE KERNEL'S QUEUE, DRAINED FIRST. TIOCSTI appends, so a byte that is
	// already queued - the end of a paste past the read-ahead cap, a key typed
	// since the turn's read - would be read by the command BEFORE the keys that
	// were typed ahead of it. Taking it here, while the terminal is still raw
	// and still speaks the protocol it was read in, keeps the order.
	read_queued_keys(now);
}

void event_loop::read_queued_keys(leshper::input_instant now) {
	std::size_t total = 0;
	while (total < _options.readahead_limit) {
		struct pollfd more{};
		more.fd = _fds.input;
		more.events = POLLIN;
		if (ready_now(&more, 1, 0) != 1 || (more.revents & kReadable) == 0)
			break;
		drop_keys_if_interrupted();
		char chunk[4096];
		const ssize_t n = ::read(_fds.input, chunk, sizeof(chunk));
		if (n < 0 && (errno == EINTR || tty_read_recovered(errno)))
			continue;
		if (n <= 0)
			break;
		total += static_cast<std::size_t>(n);
		const std::size_t from = _for_command.size();
		_decoder.feed(std::string_view{chunk, static_cast<std::size_t>(n)}, now, _for_command);
		if (const unsigned reports = _decoder.take_reports(); reports != 0)
			note_terminal_reports(reports);
		if (_terminal.keyboard_pushed())
			interrupt_from_keys(_for_command, from, true);
	}
}

void event_loop::drop_keys_if_interrupted() {
	if (_signals != nullptr && _signals->take(SIGINT) && interrupt_owed())
		drop_typed(_for_command, 0, _for_command.size());
}

namespace {

[[nodiscard]] bool is_key(const leshper::event& one, int byte, tl::small_string& scratch) {
	const auto* key = std::get_if<leshper::key_event>(&one);
	if (key == nullptr || byte < 0)
		return false;
	scratch.clear();
	(void)leshper::append_legacy_bytes(*key, scratch);
	return scratch.size() == 1 && static_cast<unsigned char>(scratch[0]) == byte;
}

} // namespace

void event_loop::note_stop_among(tl::vector<leshper::event>& keys, std::size_t from) {
	const int suspend = _terminal.suspend_key();
	for (std::size_t at = from; at < keys.size(); ++at) {
		if (!is_key(keys[at], suspend, _push_one))
			continue;
		runtime::note_stop_key();
		keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(at));
		return;
	}
}

void event_loop::push_for_command(tl::vector<leshper::event> keys, void (*between)(void*),
                                  void* data) {
	_for_command = std::move(keys);
	_push_interloper = between;
	_push_interloper_data = data;
	push_keys_to_command();
}

void event_loop::push_keys_to_command() {
	if (_push_interloper != nullptr)
		std::exchange(_push_interloper, nullptr)(_push_interloper_data);
	// ONE EVENT AT A TIME, in the order typed, each as a legacy terminal would
	// have sent it (`append_legacy_bytes`): the command reads a cooked terminal
	// with the protocol popped, and a key it was never going to see from a
	// legacy terminal - Ctrl-; under the protocol - is dropped. A completed
	// bracketed paste goes back as its text, unbracketed: paste mode is off for
	// the command, and that is what it would have read had the paste arrived a
	// moment later. A paste still open at the accept is dropped with the
	// decoder's other held bytes, as it always was.
	//
	// AND COUNTED AFTERWARDS (#396). The drain before this and the pushes are
	// separate system calls, and TIOCSTI appends: a key that reaches the queue
	// between them is read before every key pushed after it. Typing on through
	// an Enter did exactly that - `b`, Tab, Ctrl-Y and Enter landing ahead of
	// the `cat al` and Tab still in hand, and the next prompt reading a line
	// nobody typed. So the terminal is still raw here, where FIONREAD is every
	// queued byte: as many as were pushed is the common case and the end of it.
	// More means a key came in between. The queue is read back, the pushed
	// bytes are taken out of it in order, and what is left - typed after all of
	// them - is decoded behind them for the next round.
	//
	// THE FIRST CTRL-Z IS NOT PUSHED (#483): on the queue it would be a signal
	// only for a command that reads. It stops the line's first job before that
	// has read a key, so what was typed before it and behind it stays on the
	// queue, in order, for the next prompt. A line with no job leaves it to
	// the lines behind it (`_stop_behind`).
	//
	// THE QUEUE IS THE KERNEL'S, and so is its size: macOS holds about a
	// kilobyte of canonical input, and a push past that is lost there exactly as
	// typing past it would be.
	constexpr int kMostRounds = 4;
	const int suspend = _terminal.suspend_key();
	tl::small_string queued;
	tl::small_string later;
	for (int round = 0; round < kMostRounds; ++round) {
		_push_bytes.clear();
		std::size_t at = 0;
		bool refused = false;
		bool stopped = false;
		for (; at < _for_command.size(); ++at) {
			if (!stopped && is_key(_for_command[at], suspend, _push_one)) {
				stopped = true;
				runtime::note_stop_key();
				_stop_behind = _push_bytes.size();
				continue;
			}
			_push_one.clear();
			if (const auto* key = std::get_if<leshper::key_event>(&_for_command[at]))
				(void)leshper::append_legacy_bytes(*key, _push_one);
			else if (const auto* paste = std::get_if<leshper::paste_event>(&_for_command[at]))
				_push_one.append(std::string_view{paste->text});
			if (_push_one.empty())
				continue;
			const terminal::push_back_result pushed = _terminal.push_back_input(_push_one);
			_push_bytes.append(std::string_view{_push_one}.substr(0, pushed.pushed));
			if (pushed.refused) {
				// REFUSED, AND FOR GOOD: the rest of the session reads per
				// byte, and these keys - all of this one's if none of it went
				// back - wait for the next prompt, which is where they went
				// before #264.
				LESH_LOG(log::level::info, log::category::loop,
				         "TIOCSTI refused (%s): reading the terminal per byte from here",
				         std::strerror(errno));
				_per_byte_reads = true;
				if (pushed.pushed != 0)
					++at;
				refused = true;
				break;
			}
		}
		if (refused) {
			if (!stopped)
				note_stop_among(_for_command, at);
			if (at < _for_command.size())
				_typeahead.insert(_typeahead.begin(),
				                  std::make_move_iterator(_for_command.begin()
				                                          + static_cast<std::ptrdiff_t>(at)),
				                  std::make_move_iterator(_for_command.end()));
			break;
		}
		const int count = _terminal.queued_input();
		// The last round leaves the queue as it is: out of order beats lost.
		if (count < 0 || static_cast<std::size_t>(count) <= _push_bytes.size()
		    || round + 1 == kMostRounds)
			break;
		// SOMETHING CAME IN BETWEEN: the whole queue back ...
		queued.clear();
		while (queued.size() < static_cast<std::size_t>(count)) {
			char chunk[4096];
			const ssize_t n = ::read(_fds.input, chunk, sizeof(chunk));
			if (n < 0 && (errno == EINTR || tty_read_recovered(errno)))
				continue;
			if (n <= 0)
				break;
			queued.append(std::string_view{chunk, static_cast<std::size_t>(n)});
		}
		// ... the pushed bytes out of it, in order ...
		later.clear();
		std::size_t next = 0;
		for (const char byte : std::string_view{queued}) {
			if (next < _push_bytes.size() && byte == _push_bytes[next])
				++next;
			else
				later.push_back(byte);
		}
		LESH_LOG(log::level::debug, log::category::loop,
		         "topic=typeahead %zu byte(s) slipped in ahead of a push; pushing again",
		         later.size());
		// ... and the rest decoded behind the keys in hand, as typed after them.
		const std::size_t from = _for_command.size();
		_decoder.feed(std::string_view{later}, clock::now(), _for_command);
		if (const unsigned reports = _decoder.take_reports(); reports != 0)
			note_terminal_reports(reports);
		if (_terminal.keyboard_pushed())
			interrupt_from_keys(_for_command, from, true);
	}
	_for_command.clear();
}

void event_loop::start_line_mode() {
	// THE FRAME'S ROW (#381, B15) is asked at each prompt's first paint, and
	// only when the completion popup is the menu: with any other menu nothing
	// reads it, and nothing is sent. Every new line comes through here.
	_frame_top = leshper::no_frame_top;
	_position_asked = false;
	_ask_position = _options.manage_terminal && _registry != nullptr
	                && _registry->completion.expects_popup();
	_position_tried = _ask_position;
	if (!_options.line_mode.empty() && _state.keymaps.mode() != _options.line_mode)
		_state.keymaps.set_mode(_options.line_mode);
	_message.clear();
}

void event_loop::finish_cancelled_line() {
	// #98 decision 3, the zsh way: Ctrl-C at the prompt cancels the line AND
	// fires the user's INT trap, with `$?` = 130. Both are the shell's, and the
	// only door to the shell is `execute` - so a cancel is delivered as an EMPTY
	// line, which is exactly what it is: nothing to run, at a command boundary,
	// which is where #33 says a trap body belongs.
	//
	// THE QUIESCE IS NOT CEREMONY. A trap body is arbitrary shell code and may
	// fork, so the emitters have to be parked and the terminal handed back before
	// the call is made, on the identical path an accepted line takes.
	settle_save_under();
	if (_shell == nullptr)
		return;
	quiesce(false);
	assert_quiesced();
	// THE STATUS IS KEPT, as it was when this went through the `execute` slot and
	// `wait_on_shell` recorded every `execute_done` it matched: a cancel reports
	// 130 (#98 decision 3), and the loop's copy of `$?` is what a test reads to
	// see that it did. Down the same door an accepted line takes, so an INT trap
	// body that forks forks from wherever an ordinary command would.
	_exit_status = run_the_line(std::string_view{});
	// THE SAME QUESTION `accept_current_line` ASKS, and it was missing here (#211
	// §4.4). An INT trap body is arbitrary shell code: it may run `exit`, which
	// sets `_stopping` from inside the call above, and the poll may have failed
	// while it ran. Either way the loop is done and the unpark is still owed -
	// `leave_read` has a terminal to hand back.
	const bool ending = _stopping || _exiting;
	resume_after_execution();
	if (ending)
		_exiting = true;
}

void event_loop::run_bound_function(const leshper::run_shell_function& request) {
	if (_shell == nullptr)
		return;

	// THE FRAME GOES FIRST. A function that draws a TUI or prints a line is
	// writing where the prompt was, and the prompt comes back below whatever it
	// left - so there is nothing on screen to keep, and a frame left standing
	// would be a dead copy of the line above the live one. zsh's `zle -I` is the
	// same idea, which a zsh widget has to remember to call; here it is the
	// host's job. Up to the frame's top row, then erase to the end of the screen.
	erase_frame();

	// AN ESC THAT CAME WITH THE KEY AND STILL WAITED FOR MORE is a key by now
	// (#488): handing the terminal over forgets a decoder's half sequence.
	if (_decoder.deadline().has_value() && !_decoder.pasting()) {
		take_walk_tail(_typeahead);
		_decoder.expire(clock::now() + std::chrono::hours{1}, _typeahead);
	}

	// THE ACCEPT PATH'S ORDER, for the accept path's reason: the function may
	// fork, so the emitters are parked and the terminal handed back first.
	quiesce();
	assert_quiesced();

	// The window `$BUFFER` and friends mean something in: exactly the call.
	const line_mark before = mark_of_line();
	open_line_console();
	(void)run_the_line(request.name, true);
	// What `zle -R` painted on the way.
	if (_have_previous)
		erase_frame();
	function_answer left = close_line_console(before);
	// The line is not a trap's to write: $BUFFER is read only there in zsh.
	if (_editor_console.call.reads_only) [[unlikely]] {
		_editor_console.call.reads_only = false;
		left.written = false;
	}

	// THE SAME QUESTION `accept_current_line` ASKS: the function may have run
	// `exit`, and the poll may have failed while it ran.
	const bool ending = _stopping || _exiting;
	resume_after_execution();
	if (ending) {
		_exiting = true;
		return;
	}
	// A Ctrl-C or a trap ended it, and the line with it; what was typed behind
	// the key is the next line's.
	if (_shell->line_given_up()) [[unlikely]] {
		give_line_up();
		take_walk_tail(_events);
		return;
	}
	if (!_function_effects.empty()) {
		leshper::effects made;
		made.swap(_function_effects);
		carry_out(made);
	}
	// What its `zle WIDGET`s did to the line is done; the rest is below.
	if (left.moved != 0)
		notify_reactors(left.moved);

	// AN EVENT, FOR `step`, and not an edit made here. The buffer is the
	// editor's, and `step` is the one place it changes - so the writes land as
	// one mutation through the path every other input takes, and the turn's walk
	// picks it up after this effect. The generation is the one the function ran
	// against; `step` drops the answer if the buffer has moved since.
	//
	// WHAT `leshper` ASKED FOR RIDES ON THE SAME EVENT (#186 step 2), after the
	// text, so the order is the event's and not this function's: the writes
	// land, then `accept_line` runs as the action Enter is bound to - against
	// the final buffer, whichever the function did first, as zsh's
	// `zle accept-line` does. A function that wrote nothing but asked for an
	// action answers with the buffer it was given, which `step` applies as no
	// change at all.
	if (!left.written && !left.then.empty()) {
		_function_text.assign(_state.buffer.text());
		left.cursor = _state.cursor.byte_offset();
	}
	if (left.written || !left.then.empty()) {
		leshper::set_buffer answer{_state.gen, _function_text, left.cursor};
		_function_text.clear();
		answer.then = std::move(left.then);
		_events.push_back(std::move(answer));
	}
	take_typed_by_function(_events);
	// AND THE KEYS TYPED AFTER THE BOUND KEY COME AFTER ITS ANSWER (#251's
	// review). They were decoded in the same read and are still in the outer
	// walk, which would type them into the line the answer replaces - moving
	// the buffer, so the answer arrived stale and was dropped. Behind it in
	// `_events`, they are typed into the line the function left.
	take_walk_tail(_events);
	// `resume_after_execution` asked for the full repaint already: the screen is
	// whatever the function left. The prompt in it is fresh too, which is the
	// whole of `leshper reset-prompt`: `run_function` re-evaluated it on its way
	// out, `cd` and all.
}

bool event_loop::may_run_scheduled() const noexcept {
	return _phase == phase::editing && !_picking && !_decoder.pasting()
	       && !_decoder.deadline().has_value() && !_state.keymaps.holding();
}

void event_loop::run_scheduled() {
	tl::small_string command;
	if (!runtime::take_scheduled(command))
		return;
	tl::small_string call{kScheduledCommand};
	call.append(command.view());
	run_bound_function(leshper::run_shell_function{std::move(call), _state.gen});
}

void event_loop::run_descriptor_handlers(int first, int count) {
	// Copied first: a handler's own turns use the poll set, and it may add and
	// remove watches.
	struct ready {
		int fd;
		short what;
		const char* trouble;  // zsh's second argument
	};
	std::array<ready, kMaxDescriptorWatches> found{};
	std::size_t n = 0;
	for (int i = first; i < first + count; ++i) {
		struct pollfd& one = _poll[static_cast<std::size_t>(i)];
		if (one.revents == 0)
			continue;
		// `select` in `ready_now` says "readable" for all of them.
		(void)::poll(&one, 1, 0);
		found[n++] = {one.fd, one.revents,
		              (one.revents & POLLERR) != 0    ? " err"
		              : (one.revents & POLLHUP) != 0  ? " hup"
		              : (one.revents & POLLNVAL) != 0 ? " nval"
		                                              : ""};
	}
	for (std::size_t i = 0; i < n && !_exiting && _events.empty(); ++i) {
		tl::small_string call;
		for (const runtime::editor_console::descriptor_watch& one : _editor_console.watches())
			if (one.fd == found[i].fd) {
				call.append(kDescriptorHandler).append(tl::decimal{one.fd});
				call.append(found[i].trouble).push_back('\n');
				call.append(one.function);
			}
		if (call.empty())
			continue;
		run_bound_function(leshper::run_shell_function{std::move(call), _state.gen});
		// One that is closed is "ready" for ever: a single call, not a spin.
		if ((found[i].what & POLLIN) == 0)
			(void)_editor_console.unwatch(found[i].fd);
	}
}

void event_loop::take_walk_tail(tl::vector<leshper::event>& into) {
	// THE OUTER WALK ONLY. It is the one walking `_carried_events`, and it is
	// the one a line, a pick or a bound function is handled from; a nested
	// walk's own vector holds what a pick's turns read, and that is the pick's.
	if (_walk_depth == 0 || _walk_at + 1 >= _carried_events.size())
		return;
	const auto from = _carried_events.begin() + static_cast<std::ptrdiff_t>(_walk_at + 1);
	into.insert(into.end(), std::make_move_iterator(from),
	            std::make_move_iterator(_carried_events.end()));
	// ERASED FROM THE END, so nothing before it moves: the walk is still
	// holding a reference to the event at `_walk_at`.
	_carried_events.erase(from, _carried_events.end());
}

void event_loop::take_this_walks_tail(tl::vector<leshper::event>& into) {
	if (_walk_depth < 2) {
		take_walk_tail(into);
		return;
	}
	if (_nested_at + 1 >= _nested_events.size())
		return;
	const auto from = _nested_events.begin() + static_cast<std::ptrdiff_t>(_nested_at + 1);
	into.insert(into.end(), std::make_move_iterator(from),
	            std::make_move_iterator(_nested_events.end()));
	_nested_events.erase(from, _nested_events.end());
}

void event_loop::append_frame_erase(tl::small_string& out) {
	if (!_have_previous)
		return;
	const replaced_frame frame = frame_top_above_cursor();
	out += '\r';
	if (frame.top.row > 0) {
		out += "\x1b[";
		out += tl::decimal{frame.top.row};
		out += 'A';
	}
	out += "\x1b[J";
}

void event_loop::erase_frame() {
	settle_save_under();
	// A frame like any other (#411): the erase is bracketed too. What the next
	// frame owed - a clear-screen's home and erase, the one thing that can be
	// waiting here - goes out with it rather than after whatever runs next.
	if (_fds.output >= 0 && (_have_previous || !_integration_owed.empty())) {
		tl::small_string erase;
		const leshper::synchronized_output& sync = _terminal.synchronized();
		const std::size_t opened = sync.open(erase);
		erase.append(_integration_owed);
		_integration_owed.clear();
		append_frame_erase(erase);
		sync.close(erase, opened);
		write_all(_fds.output, erase);
	}
	_have_previous = false;
}

void event_loop::tell_of_jobs() {
	_child_changed = false;
	tl::string said;
	if (_shell == nullptr || !_shell->job_news(said))
		return;
	_job_ended = true;
	erase_frame();
	if (_fds.output >= 0)
		write_all(_fds.output, said);
	_needs_render = true;
}

// ---------------------------------------------------------------------------
// The nested pick (#251)
// ---------------------------------------------------------------------------

event_loop::pick_end event_loop::pick(std::uint32_t source, std::string_view query,
                                      std::string_view prompt) {
	// NOTHING TO DRAW ON, OR NOBODY TO DRAW FOR. The terminal is the loop's only
	// when it manages one; a forked child - `$(zi)`, `zi | cat` - has a copy of
	// this object and no business with the tty its parent is reading; and a pick
	// opened from inside a pick would be a second frame over the first.
	if (!may_read_nested())
		return pick_end::unavailable;

	// THE SHELL IS STOPPED IN `zi` FOR THE LENGTH OF THIS, so ADR-0009's
	// tripwire comes down: a repaint reads the theme's variables, and nothing
	// writes them until the builtin returns.
	const shell_executing_flag::pause reading{*_executing};

	// THE READ ENTRY'S ORDER, minus the phase: the terminal, the modes, the size.
	// The emitters stay parked and the phase stays `executing` - this is a
	// command's own read, like `read`'s, and everything a turn gates on the phase
	// stays gated except what `_picking` lets back in.
	open_nested_read();

	// THE EDITOR STATE, WHOLE. The picker's accept stages its row into the
	// buffer and Enter asks for `accept_line`; neither is wanted here, and the
	// line under the pick may be one the user is still typing (a
	// `directory_picker` key). A copy is human frequency and puts back every
	// field - buffer, undo, walk, keymaps - without a list of them to keep.
	leshper::state saved = _state;
	_state.marks.clear();
	_state.proposals.clear();
	if (_signals != nullptr)
		_resizes_seen = _signals->resize_count();
	refresh_size_from_terminal();

	tl::small_string saved_prompt = std::move(_options.prompt);
	_options.prompt.assign(prompt);

	// THE KEYS ALREADY READ AFTER `zi`'s ENTER ARE THE PICKER'S (#251's
	// review), as the kernel would have given them to fzf: the outer walk's
	// remaining events join the type-ahead, behind whatever an earlier pick of
	// this line left there, and the pick's first turn walks them.
	take_walk_tail(_typeahead);

	pick_end ended = pick_end::closed;
	if (context_of(_state).loop().open_picker(_state, source, query) != LESH_OK) {
		ended = pick_end::unavailable;
	} else {
		turn_nested();
		if (_pick_interrupted)
			ended = pick_end::interrupted;

		// A PICKER STILL OPEN - an interrupt, a terminal gone - is closed for the
		// host too, so its snapshot goes and no choice is left behind.
		leshper::end_picker(_state);
		erase_frame();
	}

	_options.prompt = std::move(saved_prompt);
	_state = std::move(saved);
	_needs_render = false;
	// THE COMMAND GETS ITS TERMINAL BACK as `quiesce` left it: cooked, and the
	// decoder's held bytes dropped.
	close_nested_read();
	return ended;
}

bool event_loop::may_read_nested() const noexcept {
	return _options.manage_terminal && _fds.input >= 0 && _fds.output >= 0 && !_picking
	       && !_in_read.running && _registry != nullptr && ::getpid() == g_main_pid
	       && _phase == phase::executing;
}

void event_loop::open_nested_read() {
	ignore_background_write_signals();
	(void)_terminal.reclaim();
	_nested_was_raw = _terminal.raw();
	_terminal.enter_raw();
}

// Turns the loop until the nested read is over, painting as at a prompt.
void event_loop::turn_nested() {
	_picking = true;
	_pick_interrupted = false;
	// The rest of a command is typed under the line that is there.
	if (!_reading_command)
		_have_previous = false;
	render();

	const auto over = [this] {
		return nested_read_over() || _pick_interrupted || _exiting || _poll_failed;
	};
	struct pick_frame {
		event_loop* loop;
	} frame{this};
	for (;;) {
		awaiter waiting{[](void* self, std::intptr_t& answer) noexcept {
			                event_loop& me = *static_cast<pick_frame*>(self)->loop;
			                answer = 0;
			                return me.nested_read_over() || me._pick_interrupted
			                       || me._exiting || me._poll_failed || me._in_read.wanted;
		                },
		                &frame,
		                {-1, -1},
		                {}};
		(void)_sched.block_or_park(
			waiting.slot,
			// INLINE: this frame turns the loop itself, as `run_the_line` does
			// for the fiber.
			[&] {
				while (!over())
					(void)turn();
				return 0;
			},
			[&] { enlist(waiting); });
		if (!_in_read.wanted)
			break;
		_in_read.wanted = false;
		_in_read.status = _shell->run_function(_in_read.name);
		_in_read.done = true;
	}
	_picking = false;
}

std::int32_t event_loop::run_in_read(std::string_view function) {
	const shell_executing_flag::scope executing{*_executing};
	_in_read.name.assign(function);
	_in_read.running = true;
	// The turns below are a command's: they read no key.
	_picking = false;
	if (_options.execution == execution_mode::inline_) {
		_in_read.status = _shell->run_function(_in_read.name);
	} else {
		_in_read.done = false;
		_in_read.wanted = true;
		service_awaits();
		while (!_in_read.done)
			(void)turn();
	}
	_picking = true;
	_in_read.running = false;
	return _in_read.status;
}

void event_loop::close_nested_read() {
	// A hook's own terminal is the editor's (#488).
	if (!_nested_was_raw)
		_terminal.leave_raw();
	_decoder.reset();
}

// ---------------------------------------------------------------------------
// Running a line: the execution fiber, or the host's own stack (#208)
// ---------------------------------------------------------------------------

namespace {

// 8 MB OF RESERVE FOR THE EXECUTION FIBER, 16 under ASan - the same doubling
// `stack.h` applies to a reactor's, and for the same reason: instrumented frames
// are bigger and a guard-page fault is not a recoverable condition.
//
// RESERVE, NOT MEMORY. minicoro's mapping is committed page by page as the stack
// is touched, so a shell that never nests pays for the pages a `run_input`
// actually walks and nothing more. What the number buys is the case a 512 KB
// reactor stack could not carry: `tree_walking_executor` recurses through the
// node tree, and a deeply nested script - a function calling a function inside a
// `while` inside a `case` - is frames all the way down. Eight megabytes is what
// a thread gets on Linux by default, so it is also the depth the same script
// survives in a non-interactive shell.
[[nodiscard]] std::size_t execution_stack_bytes() noexcept {
	return fiber::built_under_asan() ? 16u * 1024u * 1024u : 8u * 1024u * 1024u;
}

} // namespace

void event_loop::execution_body(fiber::scheduler& on, void* userdata) {
	event_loop& me = *static_cast<event_loop*>(userdata);
	(void)on;
	// FOR EVER, like a reactor's (ADR-0011's "there is no fiber call stack"): it
	// parks on its inbox, runs the line it is sent, sends the status back and
	// parks again. It is never called and never returns, so the host stays the
	// sole resumer and every yield inside `execute` - which is what a foreground
	// wait's park is - comes back to `turn`.
	for (;;) {
		const execution_request request = me._exec_inbox.recv();
		std::int32_t status = 0;
		if (me._shell != nullptr) {
			// ADR-0009's one writer, ANNOUNCED (#151): this is where a `PATH=`
			// assignment, an `alias`, a function definition or an `unset` actually
			// happens. The flag is up for the whole command now - including the
			// turns the host takes while this fiber is parked in a wait - and that
			// is exactly right: the shell IS writing for the whole of it, and the
			// emitters that would read through the adapter are a parked group.
			const shell_executing_flag::scope executing{*me._executing};
			status = request.function ? me._shell->run_function(request.text)
			                          : me._shell->execute(request.text);
		}
		me._exec_done.send(status);
	}
}

std::int32_t event_loop::run_the_line(std::string_view line, bool as_function) {
	if (_picking)
		return run_in_read(line);
	if (!_in_hook)
		give_stdin_back();
	if (_options.execution == execution_mode::inline_) {
		// THE DIRECT CALL, KEPT FIRST-CLASS. `execute` runs on this stack,
		// `scheduler::current()` is null throughout, and every `wait_child` under
		// it is a blocking `::waitpid` - the shell exactly as it ran before this
		// ticket, and the honest fallback if a fiber stack ever turns out to be
		// the wrong place to fork from.
		const shell_executing_flag::scope executing{*_executing};
		return as_function ? _shell->run_function(line) : _shell->execute(line);
	}

	// SPAWNED ON THE FIRST LINE AND NEVER AGAIN. A loop that never accepts one -
	// which is most of the editor's own tests - reserves no stack at all.
	if (_execution == nullptr) {
		_execution = &_sched.spawn(&event_loop::execution_body, this, "execution",
		                           group_index(fiber_group::execution),
		                           execution_stack_bytes());
		LESH_LOG(log::level::debug, log::category::exec,
		         "execution fiber spawned: stack=%zu", execution_stack_bytes());
	}

	// THE LINE ITSELF, OWNED (#211 §2.3). It was a `string_view` into `_accepted`,
	// which every accept reassigns - safe only for as long as nothing re-enters
	// `accept_current_line`, which is a rule nothing wrote down and `vared`'s
	// nested read will break. One copy per accepted line is human frequency and
	// buys a message that owns its bytes.
	_exec_inbox.send(execution_request{tl::small_string{line}, as_function});

	// AND THE HOST KEEPS TURNING. This is the whole of what the ticket buys: the
	// signal topic and the watch are polled, the execution fiber gets its slices,
	// and the wait at the bottom of the interpreter is a park rather than a
	// blocked thread. The tty and the timers are out of the turn - see `turn`.
	//
	// RE-ENTRANT `turn`, AND IT IS SAFE BY EXCLUSION. The outer turn is walking
	// `_carried_events` when it reaches `accept_current_line`; a turn taken from
	// here pushes nothing onto `_events` (the signal drain drops its events while
	// `executing` and no other topic is polled), so the swap that would move the
	// outer walk's storage never happens.
	// AND THE CONDITION IS THE ANSWER AND NOTHING ELSE (#211 §4.1). It used to be
	// `&& !_exiting`, which made a fatal poll error during a command a way of
	// leaving with the fiber suspended inside `execute` - see `turn`. Nothing else
	// sets `_exiting` while `executing`: the tty topic is out of the poll set, no
	// event is dispatched, and nothing renders. So this terminates when the command
	// does, which is what it means for a command to be running.
	while (_exec_done.empty())
		turn();

	// AND NOW WE LEAVE, if the terminal went away while the command ran. The turns
	// above happened only so that the fiber could finish and give its stack back;
	// there is nothing left to edit on.
	if (_poll_failed)
		_exiting = true;

	// `try_recv` and not `recv`, because the host has no stack to park - and the
	// answer is always there now, because the loop above waits for it.
	return _exec_done.try_recv().value_or(0);
}

namespace {

// WHAT A FOREGROUND WAIT KEEPS ON THE WAITING FIBER'S OWN FRAME (#208; §1.1).
// `waitpid`'s three arguments, and nothing the loop has to learn: the table
// holds the address of one of these and a function that reads it.
struct child_frame {
	pid_t pid = -1;
	int flags = 0;
	int* status = nullptr;   // the executor's own `wait_status`
};

// ONLY AWAITED PIDS, NEVER `-1`. A background child stays a zombie until `wait`
// asks for it, exactly as it did before #208, so nothing about job control moved
// there and nothing moves here.
//
// WNOHANG ON TOP OF THE CALL SITE'S OWN FLAGS, which is what keeps `WUNTRACED`
// meaning what it means: a foreground command stopped by Ctrl-Z reports here
// exactly as it reported to the blocking wait, and the executor's stop path runs
// unchanged.
//
// `> 0` is an exit or a stop; `< 0` is ECHILD, which is `waitpid`'s own answer
// and the one the blocking call would have returned. Either is the end of the
// wait; only `0` - still running - is not.
bool child_is_done(void* self, std::intptr_t& answer) noexcept {
	auto& waiting = *static_cast<child_frame*>(self);
	for (;;) {
		int status = 0;
		const pid_t got = ::waitpid(waiting.pid, &status, waiting.flags | WNOHANG);
		if (got == 0) {
			// Nobody waits past a hang-up (#460): tree_walking_executor::reap.
			if (!runtime::hung_up())
				return false;
			answer = -1;
			return true;
		}
		// EINTR IS NOT AN ANSWER, so ask again about the SAME child rather than
		// moving on: a signal landing inside `waitpid` says nothing about whether
		// the child has exited, and leaving the entry enlisted on the strength of
		// one would park a fiber whose wake has already been and gone.
		if (got < 0 && errno == EINTR)
			continue;
		if (waiting.status != nullptr)
			*waiting.status = status;
		answer = got;
		return true;
	}
}

// THE INTEREST IS ASKED PER WAITER rather than read off the turn's `revents`
// (#209): one zero-timeout `select` per outstanding wait per wake, 0.2 us on this
// platform (see `ready_now`), and it buys ONE probe with the two call sites the
// table has - the turn, and the verb's own `enlist`, which has no poll set to
// read. Mapping poll slots back to entries would have been the same work plus an
// index that goes stale the moment an entry is removed.
//
// EVERYTHING THAT IS NOT "NOTHING THERE YET" MEANS GO AND READ IT, deliberately.
// `ready > 0` is POLLIN, or a POLLHUP/POLLERR that `revents_of` has always folded
// into "go and drain it", or a POLLNVAL from a descriptor that is not open;
// `ready < 0` is a poll that refuses the set at all. In every one of those the
// caller's `::read` is the thing with the right answer - a byte, end of file, or
// EBADF, which `read` reports as end of input - and a wait would be for ever.
// READABLE, OR A KEYBOARD INTERRUPT THE SHELL WILL ABANDON THE COMMAND FOR
// (#242). The second half is asked only when a signal has been drained since the
// wait began, so a wait that nothing signalled costs what it always did.
// Readiness first, so a byte and a signal in one wake read as the byte.
//
// Both waits also end for a signal that ends a leshnici builtin (#470). A trap's
// SIGTERM does not come through the hub, so it is no drained byte: its EINTR
// ends the loop's poll and `utility_ended` says why.
struct fd_frame {
	int fd = -1;
	const std::uint64_t* drained = nullptr;   // the loop's `_signals_drained`
	std::uint64_t seen = 0;                   // its value when the wait began
	const shell_knowledge* shell = nullptr;   // null: no shell, no interrupt
};

bool fd_is_readable(void* self, std::intptr_t& answer) noexcept {
	const auto& waiting = *static_cast<const fd_frame*>(self);
	for (;;) {
		struct pollfd one{};
		one.fd = waiting.fd;
		one.events = POLLIN;
		const int ready = ready_now(&one, 1, 0);
		if (ready == 0) {
			if (!runtime::utility_ended()
			    && (*waiting.drained == waiting.seen || waiting.shell == nullptr
			        || !waiting.shell->interrupt_abandons_command()))
				return false;
			answer = 0;
			return true;
		}
		// EINTR IS NOT AN ANSWER: ask again about the same descriptor. See
		// `child_is_done`.
		if (ready < 0 && errno == EINTR)
			continue;
		answer = 1;
		return true;
	}
}

// OVER WHEN THE INSTANT HAS PASSED, OR WHEN A SIGNAL HAS BEEN DRAINED SINCE THE
// WAIT BEGAN (#179), OR WHEN ONE OF ITS DESCRIPTORS HAS SOMETHING TO SAY (#217).
// The second half is the no-op's EINTR in this loop's terms: see
// `event_loop::await_deadline`. The third is `fd_is_readable`'s readiness rule,
// asked the same way - anything that is not a definite "nothing there yet" -
// because a hung-up output and a watch that will not answer are both reasons to
// go and look. Every answer is the end of the wait and the caller is told none
// of them, so the number written is only what a test can read.
struct deadline_frame {
	std::chrono::steady_clock::time_point due;  // `max()` for no deadline
	const std::uint64_t* drained = nullptr;     // the loop's `_signals_drained`
	std::uint64_t seen = 0;                     // its value when the wait began
	std::array<int, runtime::cooperation::kMaxWakeDescriptors> fds{-1, -1};
};

// One descriptor asked without waiting: true for anything but "nothing yet".
bool has_something_to_say(int fd) noexcept {
	for (;;) {
		struct pollfd one{};
		one.fd = fd;
		one.events = POLLIN;
		const int ready = ready_now(&one, 1, 0);
		if (ready < 0 && errno == EINTR)
			continue;  // not an answer; see `child_is_done`
		return ready != 0;
	}
}

bool deadline_is_over(void* self, std::intptr_t& answer) noexcept {
	const auto& waiting = *static_cast<const deadline_frame*>(self);
	if (*waiting.drained != waiting.seen || runtime::utility_ended()) {
		answer = 0;
		return true;
	}
	for (const int fd : waiting.fds) {
		if (fd >= 0 && has_something_to_say(fd)) {
			answer = 2;
			return true;
		}
	}
	if (waiting.due != std::chrono::steady_clock::time_point::max() &&
	    tl::steady_clock::now() >= waiting.due) {
		answer = 1;
		return true;
	}
	return false;
}

} // namespace

pid_t event_loop::await_child(pid_t pid, int flags, int* status) noexcept {
	// NO SIGCHLD, NO WAKE - so do the thing that always worked (#208).
	//
	// The park below is paid for by exactly one wake, and that wake is the hub's
	// self-pipe byte. `signal_hub::reassert`'s rule 3 leaves an inherited SIG_IGN
	// and a user's `trap '' CHLD` alone, both of which are legitimate and both of
	// which mean nothing will ever ring the pipe again - and with SIGCHLD ignored
	// the kernel reaps children itself, so even a poll that woke for another
	// reason would find nothing. Asking the kernel per foreground command is a
	// syscall nowhere near a keystroke, and the alternative is a shell that hangs
	// on `trap '' CHLD; sleep 1`.
	//
	// And a WNOHANG is a question, not a wait: "not yet" is its answer, where a
	// park would hold the line until the child ended (#466) - `: <(sleep 9)` and
	// `exec 2> >(cat)`, whose children the shell only looks after.
	if (_signals == nullptr || !_signals->catches(SIGCHLD) || (flags & WNOHANG) != 0)
		return ::waitpid(pid, status, flags);

	child_frame frame{pid, flags, status};
	awaiter waiting{&child_is_done, &frame, {-1, -1}, {}};
	return static_cast<pid_t>(_sched.block_or_park(
		waiting.slot,
		// No fiber to park: an action's `port_call`, the EXIT trap after `run()`
		// has returned, or `execution_mode::inline_`.
		[&] { return ::waitpid(pid, status, flags); },
		[&] { enlist(waiting); }));
}

void event_loop::await_readable(int fd) noexcept {
	// A DESCRIPTOR THAT IS NOT ONE is not something to park on. The caller's read
	// will answer with EBADF, which is what it would have answered anyway.
	if (fd < 0)
		return;

	fd_frame frame{fd, &_signals_drained, _signals_drained, _shell_knowledge};
	awaiter waiting{&fd_is_readable, &frame, {fd, -1}, {}};
	(void)_sched.block_or_park(
		waiting.slot,
		// NO FIBER TO PARK, so there is nothing to say: `execution_mode::inline_`,
		// an action's `port_call`, a `read` in the EXIT trap after `run()` has
		// returned. The caller's `::read` blocks on this stack, exactly as it did
		// before #209 - which is the same answer the no-op cooperation gives every
		// non-interactive shell.
		[] { return 0; },
		[&] { enlist(waiting); });
}

void event_loop::await_deadline(int ms, std::span<const int> wake_on) noexcept {
	LESH_ASSERT(wake_on.size() <= runtime::cooperation::kMaxWakeDescriptors &&
	            "more wake descriptors than the seam admits");
	deadline_frame frame{ms < 0 ? clock::time_point::max()
	                            : clock::now() + std::chrono::milliseconds(ms),
	                     &_signals_drained, _signals_drained};
	for (std::size_t i = 0; i < frame.fds.size() && i < wake_on.size(); ++i)
		frame.fds[i] = wake_on[i];
	awaiter waiting{&deadline_is_over, &frame, frame.fds, {}, frame.due};
	(void)_sched.block_or_park(
		waiting.slot,
		// NO FIBER TO PARK: inline mode, an action's `port_call`, the EXIT trap
		// after `run()` has returned. The no-op's own wait, on this stack, with
		// the no-op's EINTR - called rather than copied, so the two cannot drift.
		[&] {
			runtime::noop_cooperation().await_deadline(ms, frame.fds);
			return 0;
		},
		[&] { enlist(waiting); });
}

void event_loop::enlist(awaiter& waiting) noexcept {
	// THE ONE PLACE THE FIXED CAPACITY IS CHECKED, and an overflow degrades rather
	// than corrupts: no entry means no park, which means the blocking call the
	// `run_blocking` branch would have taken. Unreachable with today's shapes -
	// one waiter, one thing waited for.
	if (_await_count >= kMaxAwaits) {
		LESH_ASSERT(false && "more waits outstanding than the table can hold");
		waiting.slot.complete(0);
		return;
	}
	_awaits[_await_count++] = &waiting;
	// AND ASK ONCE, RIGHT NOW. The thing may have happened already - `sleep 0.1 &
	// wait` finds a zombie whose SIGCHLD was drained turns ago, and a regular file
	// is always readable - in which case `service_awaits` completes the slot here
	// and `block_or_park`'s loop returns without ever parking.
	service_awaits();
}

void event_loop::service_awaits() noexcept {
	for (std::size_t i = 0; i < _await_count;) {
		awaiter& waiting = *_awaits[i];
		std::intptr_t answer = 0;
		if (!waiting.ready(waiting.self, answer))
			{ ++i; continue; }             // not yet: leave it enlisted
		// THE ENTRY GOES BEFORE THE WAITER IS WOKEN, because a woken fiber may
		// enlist again on its very next statement - which for `await_readable` is
		// the next byte of the same line.
		for (std::size_t at = i + 1; at < _await_count; ++at)
			_awaits[at - 1] = _awaits[at];
		--_await_count;
		waiting.slot.complete(answer);
	}
}

std::size_t event_loop::execution_slices() const noexcept {
	return _execution != nullptr ? _execution->slices() : 0;
}

port_result event_loop::call_port(std::string_view code) {
	port_result answer;
	if (_shell == nullptr) {
		LESH_LOG(log::level::warn, log::category::exec, "port call with no shell attached");
		return answer;
	}

	// THE MODES DO NOT CHANGE (fish #7770). An action's shell code runs with the
	// editor's terminal, because restoring cooked modes around it would race new
	// input against the restore - and there is deliberately no call in tty.h
	// that would let this function do otherwise.
	//
	// NO QUIESCE EITHER, and that is not an omission: #92's lane discipline
	// refuses the forking forms, so an action's shell code does not fork. What is
	// raised is the writing flag - arbitrary shell code may define, unset or
	// export anything - and the answer is the call's, so there is nothing left for
	// a sequence number to match.
	{
		const shell_executing_flag::scope executing{*_executing};
		answer.status = _shell->port_call(code);
	}
	answer.answered = true;
	return answer;
}

// ---------------------------------------------------------------------------
// Running
// ---------------------------------------------------------------------------

void event_loop::run() {
	// ON THE CALLER'S THREAD, WHICH IS MAIN, AND MAIN TAKES NO SIGNAL MASK - a
	// mask survives `execve`, main is the thread that forks and execs, and a child
	// born with SIGINT blocked ignores the `kill -INT` meant for it (#142, #143).
	// The handler runs here, and the poll below takes the EINTR it always could.
	enter_read();
	_init_hook_owed = true;
	// THE PROMPT IS PAINTED BEFORE THE FIRST POLL. `enter_read` asks for a
	// render, but a turn clears that flag before it polls and the first poll
	// blocks until a key arrives - so without this the prompt would appear only
	// once the user had typed something, which is the one moment they no longer
	// need it.
	render();
	while (!_exiting && !_stopping)
		turn();
	give_stdin_back();
	leave_read();
	// THE USER ENDED THE SHELL (#409): its status and resume records go
	// with it. A hangup keeps them - they are what a restored pane reads.
	if (_integrate && !_hung_up && _fds.output >= 0) {
		tl::small_string goodbye;
		append_goodbye_signals(goodbye);
		if (!goodbye.empty())
			write_all(_fds.output, goodbye);
	}
}

void event_loop::request_stop() noexcept {
	// A FLAG AND NOTHING ELSE. Every caller is this thread - `end_of_file` and the
	// hangup from inside a turn, an `exit` from inside the `execute` this loop
	// called - and a poll that is not running needs no wakeup. `run`'s `while` and
	// `accept_current_line` read it at the next statement either way.
	_stopping = true;
}

} // namespace lesh::ui
