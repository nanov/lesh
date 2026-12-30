#include "ui/history_search.h"
#include "leshper/blit.h"
#include "ui/reactors.h"
#include "leshper/keymap.h"
#include "ui/loop.h"

#include "ui/history/store.h"
#include "ui/shell_side.h"
#include "ui/tty.h"
#include "ui/reactor_call.h"
#include "substrate/fork_guard.h"
#include "substrate/log.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"
#include "ui_fakes.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <memory>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

using namespace lesh::leshper;
using namespace lesh::ui;
using lesh::testing::fake_tty;
namespace log = lesh::log;

// THE EVENT LOOP (#129): poll(2), five topics, quiesce.
//
// ONE THREAD SINCE #201. There is no `loop.start()` and no shell thread to
// spawn beside it: `run()` is a call on the calling thread, and the loop reaches
// the shell by calling `shell_side` - so a test that used to post to a slot,
// start the actor and wait for a byte now calls the loop and asserts on what
// came back. `fake_shell` is unchanged, which is the point of the interface.
//
// EVERY TEST HERE DRIVES FDS THE TEST OWNS. Pipes for the ordinary path,
// `openpty` where real termios is the point, and never the process's own
// terminal - which is #128's test contract and also self-defence: a test that
// got raw mode wrong on the real tty would leave the developer's shell unusable
// and the failure would be invisible in the gtest output.
//
// The dispositions are the other thing not to disturb. `signal_hub::deliver()`
// is the handler's entire body, so a test delivers to a hub it owns and no
// `sigaction` is anywhere near the binary's real state; the one test that DOES
// install guards with `saved_disposition`, which the shell's own signal tests
// have used since #37.

namespace {

// A loop over a pipe, with the terminal management off - there is nothing to
// manage, and leaving it on would put `tcsetpgrp` in the path of every test.
loop_options pipe_options() {
	loop_options options;
	options.manage_terminal = false;
	options.prompt = "> ";
	return options;
}

std::string buffer_of(const event_loop& loop) {
	return std::string{loop.editor().buffer.text()};
}

// --- A reactor, registered exactly as a plugin would ------------------------

std::atomic<int> g_reactor_runs{0};

int32_t counting_reactor(lesh_request* request, void* userdata) {
	g_reactor_runs.fetch_add(1, std::memory_order_relaxed);
	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	if (length > 0)
		lesh_emit_span(request, 0, length, LESH_STYLE_NONE + 1);
	if (userdata != nullptr)
		*static_cast<std::size_t*>(userdata) = length;
	return LESH_OK;
}

// A REACTOR THAT YIELDS ONCE MID-COMPUTE. `lesh_request_superseded` is the
// cancellation poll, and since #202 the poll IS the yield - so one call hands the
// thread back to the host in the middle of the compute, which is the only moment
// at which the editor's generation can move between the snapshot a compute was
// handed and the batch it emits. That is N-4's drop rule in its real shape.
int32_t yielding_reactor(lesh_request* request, void* userdata) {
	int32_t superseded = 0;
	(void)lesh_request_superseded(request, &superseded);
	return counting_reactor(request, userdata);
}

// --- An action, for the timer topic ----------------------------------------

std::atomic<int> g_action_runs{0};

int32_t counting_action(lesh_editor*, const lesh_invocation*, void*) {
	g_action_runs.fetch_add(1, std::memory_order_relaxed);
	return LESH_OK;
}

int32_t exiting_action(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_exit(editor, 7);
}

int32_t accepting_action(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_accept_line(editor);
}

// --- The shell side (A-5), faked -------------------------------------------

class fake_shell : public shell_side {
public:
	std::int32_t execute(std::string_view line) override {
		executed.assign(line);
		if (on_execute)
			on_execute();
		return execute_status;
	}

	std::int32_t port_call(std::string_view code) override {
		called.assign(code);
		return port_status;
	}

	std::string executed;
	std::string called;
	std::int32_t execute_status = 0;
	std::int32_t port_status = 0;
	std::function<void()> on_execute;
};

// Runs `predicate` turns until it holds or the budget runs out. Bounded rather
// than a sleep: the shell thread and the worker pool are real threads here, and
// a fixed sleep is either flaky or slow.
template <typename Predicate>
bool turn_until(event_loop& loop, Predicate predicate, int budget = 200) {
	for (int i = 0; i < budget; ++i) {
		if (predicate())
			return true;
		loop.turn(5);
	}
	return predicate();
}

} // namespace

// ===========================================================================
// The tty topic
// ===========================================================================

TEST(UiLoopTty, BytesBecomeEditsInOneTurn) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	tty.type("hi");
	const turn_result result = loop.turn(50);

	EXPECT_EQ(buffer_of(loop), "hi");
	EXPECT_EQ(result.events, 2u);
	EXPECT_TRUE(result.rendered);
}

TEST(UiLoopTty, ReadsAreBatchedWhileTheFdIsStillReadable) {
	// #128's trap 4, fish's `read_normal_chars`: a paste is one edit and one
	// repaint. Two writes land before the turn, and both are consumed by it -
	// which is what the zero-timeout re-poll buys.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	tty.type("abc");
	tty.type("def");
	const turn_result result = loop.turn(50);

	EXPECT_EQ(buffer_of(loop), "abcdef");
	EXPECT_EQ(result.events, 6u);
	// ONE repaint for the lot, which is the property the batching exists for.
	EXPECT_TRUE(result.rendered);
}

TEST(UiLoopTty, ABracketedPasteIsOneMutationAndOneGeneration) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	const std::uint64_t before = loop.editor().gen.value();
	tty.type("\x1b[200~hello world\x1b[201~");
	loop.turn(50);

	EXPECT_EQ(buffer_of(loop), "hello world");
	// F-6: one buffer mutation, one undo entry, ONE generation bump.
	EXPECT_EQ(loop.editor().gen.value(), before + 1);
}

TEST(UiLoopTty, EndOfFileIsAHangupAndNotAKey) {
	// fish `input.cpp`: EOF on the tty is `reader_sighup`, not a keypress.
	// Ctrl-D at an empty prompt is a BINDING on a real U+0004 and is a different
	// thing entirely.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	tty.close_input();
	const turn_result result = loop.turn(50);

	EXPECT_TRUE(result.exiting);
	EXPECT_TRUE(loop.exiting());
	EXPECT_EQ(buffer_of(loop), "");
}

TEST(UiLoopTty, AnEscapeResolvesOnItsOwnDeadlineAndNotBefore) {
	// Not before: a deadline no slow machine reaches.
	loop_options options = pipe_options();
	options.escape_timeout = std::chrono::hours{1};
	{
		fake_tty tty;
		event_loop loop{tty.fds(), options};
		loop.enter_read();
		tty.type("\x1b");
		EXPECT_EQ(loop.turn(0).events, 0u) << "a bare ESC is ambiguous until its timeout";
		// The timer topic IS the poll timeout, and this is the deadline in it.
		EXPECT_GT(loop.poll_timeout_ms(), 0);
		EXPECT_LE(loop.poll_timeout_ms(), 3'600'001);
		EXPECT_EQ(loop.turn(0).events, 0u);
	}
	// On its own: nothing else is there to end the poll.
	options.escape_timeout = std::chrono::milliseconds{15};
	fake_tty tty;
	event_loop loop{tty.fds(), options};
	loop.enter_read();
	const auto typed = std::chrono::steady_clock::now();
	tty.type("\x1b");
	std::size_t events = 0;
	while (events == 0 && std::chrono::steady_clock::now() - typed < std::chrono::seconds{30})
		events = loop.turn().events;
	EXPECT_EQ(events, 1u);
	EXPECT_GE(std::chrono::steady_clock::now() - typed, options.escape_timeout);
}

// ===========================================================================
// The signal topic
// ===========================================================================

TEST(UiLoopSignals, ResizesAreCountedRatherThanQueued) {
	// #128's trap 12: SIGWINCH bumps a counter and the size is read from the
	// kernel. Queueing resizes would be queueing sizes that were stale when they
	// were queued.
	signal_hub hub;
	EXPECT_EQ(hub.resize_count(), 0u);

	hub.deliver(SIGWINCH);
	hub.deliver(SIGWINCH);
	hub.deliver(SIGWINCH);
	EXPECT_EQ(hub.resize_count(), 3u);

	lesh::tl::vector<int> pending;
	EXPECT_EQ(hub.drain(pending), 0u) << "SIGWINCH is the counter, never a queued number";
	EXPECT_TRUE(pending.empty());
}

TEST(UiLoopSignals, DrainConsumesTheByteAndThePendingSet) {
	signal_hub hub;
	hub.deliver(SIGINT);
	hub.deliver(SIGINT);
	hub.deliver(SIGCHLD);

	lesh::tl::vector<int> pending;
	EXPECT_EQ(hub.drain(pending), 2u) << "the pending set is a set, not a count";
	EXPECT_EQ(pending.size(), 2u);

	// The wakeup fd is disarmed by the same call: a poll now finds nothing.
	struct pollfd watch{};
	watch.fd = hub.wakeup_fd();
	watch.events = POLLIN;
	EXPECT_EQ(::poll(&watch, 1, 0), 0);

	pending.clear();
	EXPECT_EQ(hub.drain(pending), 0u);
}

TEST(UiLoopSignals, ASignalBecomesAnEventOnTheOrdinaryPath) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	loop.signals().deliver(SIGINT);
	const turn_result result = loop.turn(50);

	// A-9: the entrance exists. What SIGINT is BOUND to is keymap data (#93),
	// and this ticket binds it to nothing.
	EXPECT_EQ(result.events, 1u);
	EXPECT_GE(result.topics_drained, 1u);
}

TEST(UiLoopSignals, AResizeIsDeliveredAsAnEventWithTheQueriedSize) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	// A pipe has no winsize, so the query falls back - 80x24, the answer
	// `kFallbackTerminalSize` names.
	loop.editor().columns = 0;
	loop.editor().rows = 0;
	loop.signals().deliver(SIGWINCH);
	const turn_result result = loop.turn(50);

	EXPECT_EQ(result.events, 1u);
	EXPECT_EQ(loop.editor().columns, kFallbackTerminalSize.columns);
	EXPECT_EQ(loop.editor().rows, kFallbackTerminalSize.rows);
}

TEST(UiLoopSignals, ASignalDoesNotTearAMultibyteSequence) {
	// #128's trap 2, and fish's never-fixed FIXME: "here signals may break
	// multibyte sequences." An interrupt injected an event ahead of a half-read
	// UTF-8 sequence.
	//
	// It cannot happen here, and the reason is structural rather than careful:
	// the incomplete prefix lives INSIDE the decoder (#111), so an injected
	// event is appended after whatever the bytes in hand completed - which for
	// half a codepoint is nothing at all. The codepoint arrives whole on the
	// turn its last byte does.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	// U+00E9, LATIN SMALL LETTER E WITH ACUTE: 0xC3 0xA9.
	tty.type("\xC3");
	EXPECT_EQ(loop.turn(50).events, 0u) << "half a codepoint completes nothing";
	EXPECT_EQ(buffer_of(loop), "");

	loop.signals().deliver(SIGWINCH);
	const turn_result torn = loop.turn(50);
	EXPECT_EQ(torn.events, 1u) << "the resize, and nothing from the held byte";
	EXPECT_EQ(buffer_of(loop), "");

	tty.type("\xA9");
	EXPECT_EQ(loop.turn(50).events, 1u);
	EXPECT_EQ(buffer_of(loop), "\xC3\xA9") << "the codepoint survived the signal intact";
}

TEST(UiLoopSignals, InstallPutsBackExactlyWhatItReplaced) {
	// The one test that touches the process's real dispositions, guarded the way
	// the shell's own signal tests have been since #37.
	lesh::testing::saved_disposition interrupt{SIGINT};
	lesh::testing::saved_disposition quit{SIGQUIT};
	lesh::testing::saved_disposition child{SIGCHLD};
	lesh::testing::saved_disposition winch{SIGWINCH};
	lesh::testing::saved_disposition pipe{SIGPIPE};
	lesh::testing::saved_disposition tstp{SIGTSTP};
	lesh::testing::saved_disposition ttou{SIGTTOU};
	lesh::testing::saved_disposition ttin{SIGTTIN};
	interrupt.default_action();
	quit.default_action();

	{
		signal_hub hub;
		ASSERT_TRUE(hub.install());
		EXPECT_TRUE(hub.installed());

		struct sigaction current{};
		ASSERT_EQ(::sigaction(SIGINT, nullptr, &current), 0);
		EXPECT_NE(current.sa_handler, SIG_DFL);
		// SIGINT WITHOUT SA_RESTART: the poll must be interrupted.
		EXPECT_EQ(current.sa_flags & SA_RESTART, 0);

		ASSERT_EQ(::sigaction(SIGCHLD, nullptr, &current), 0);
		// SIGCHLD WITH it: "we want SIGCHLD to not interrupt restartable
		// syscalls" (fish `signal.cpp`).
		EXPECT_NE(current.sa_flags & SA_RESTART, 0);

		ASSERT_EQ(::sigaction(SIGQUIT, nullptr, &current), 0);
		EXPECT_EQ(current.sa_handler, SIG_IGN);
		ASSERT_EQ(::sigaction(SIGTSTP, nullptr, &current), 0);
		EXPECT_EQ(current.sa_handler, SIG_IGN);

		hub.uninstall();
	}

	struct sigaction after{};
	ASSERT_EQ(::sigaction(SIGINT, nullptr, &after), 0);
	EXPECT_EQ(after.sa_handler, SIG_DFL) << "uninstall restores what install saved";
}

// ---------------------------------------------------------------------------
// Ownership: what the hub takes, and what it does not (#142)
// ---------------------------------------------------------------------------

namespace {

// Every disposition an installed hub can touch, restored on the way out. One
// guard per signal was not enough in the shell's own signal tests (#52) and it
// is not enough here either: a hub takes eight signals at once, and a test that
// guarded three would leave the other five as this hub left them for the whole
// rest of the binary.
class every_hub_disposition {
public:
	[[nodiscard]] const lesh::testing::saved_disposition& hangup() const { return _guards[0]; }
	[[nodiscard]] const lesh::testing::saved_disposition& child() const { return _guards[3]; }
	[[nodiscard]] const lesh::testing::saved_disposition& stop() const { return _guards[6]; }

private:
	std::array<lesh::testing::saved_disposition, 9> _guards{
		lesh::testing::saved_disposition{SIGHUP},   lesh::testing::saved_disposition{SIGINT},
		lesh::testing::saved_disposition{SIGQUIT},  lesh::testing::saved_disposition{SIGCHLD},
		lesh::testing::saved_disposition{SIGWINCH}, lesh::testing::saved_disposition{SIGPIPE},
		lesh::testing::saved_disposition{SIGTSTP},  lesh::testing::saved_disposition{SIGTTOU},
		lesh::testing::saved_disposition{SIGTTIN}};
};

// What a `trap` installs, as far as the hub can tell: a real function that is
// not ours. `runtime/signals.cpp`'s `record_signal` is the only one that ever
// appears in a real lesh process, and it is this shape.
volatile sig_atomic_t g_trap_handler_ran = 0;

void trap_style_handler(int) { g_trap_handler_ran = 1; }

void install_handler(int signo, void (*fn)(int)) {
	struct sigaction sa{};
	sa.sa_handler = fn;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	ASSERT_EQ(::sigaction(signo, &sa, nullptr), 0);
}

[[nodiscard]] struct sigaction disposition_of(int signo) {
	struct sigaction current{};
	sigaction(signo, nullptr, &current);
	return current;
}

} // namespace

TEST(UiLoopSignals, ReassertOverAForeignHandlerRetargetsTheChain) {
	// Rule 4a, and the defect it fixes. `trap 'cmd' CHLD` installs
	// `record_signal`; the old save-once hub stomped it and went on chaining to
	// what was there BEFORE the trap existed, so `g_pending[CHLD]` was never set
	// and the trap body never ran - not while editing, not during a command.
	const every_hub_disposition guards;
	guards.child().default_action();

	signal_hub hub;
	ASSERT_TRUE(hub.install());

	// The trap, typed after the hub took the disposition.
	install_handler(SIGCHLD, trap_style_handler);
	EXPECT_TRUE(hub.reassert());

	// Taken back - the wakeup is genuinely ours, because a job notice has to
	// reach a loop blocked in `poll`.
	EXPECT_NE(disposition_of(SIGCHLD).sa_handler, trap_style_handler)
		<< "reassert left SIGCHLD with the trap's handler and lost the wakeup";

	g_trap_handler_ran = 0;
	hub.deliver(SIGCHLD);
	EXPECT_EQ(g_trap_handler_ran, 1) << "the chain still points at the pre-trap disposition";

	hub.uninstall();
}

TEST(UiLoopSignals, ReassertOverAForeignWinchHandlerRetargetsTheChainToo) {
	// The same rule on the other caught signal that a `trap` can reach, because
	// "INT works" was how the CHLD defect stayed invisible: INT escaped only by
	// the accident that the interactive default had installed `record_signal`
	// before the hub's first take.
	const every_hub_disposition guards;

	signal_hub hub;
	ASSERT_TRUE(hub.install());
	install_handler(SIGWINCH, trap_style_handler);
	EXPECT_TRUE(hub.reassert());

	g_trap_handler_ran = 0;
	hub.deliver(SIGWINCH);
	EXPECT_EQ(g_trap_handler_ran, 1);
	// And the hub's own work happened first: the counter, never a queue.
	EXPECT_EQ(hub.resize_count(), 1u);

	hub.uninstall();
}

TEST(UiLoopSignals, ReassertLeavesAnIgnoreStanding) {
	// Rule 3. The newest ignore stands, whoever set it - `nohup`'s before exec
	// or `trap '' CHLD` a moment ago. This is what used to be a SIGHUP-shaped
	// special case, generalized into the rule that governs every signal.
	const every_hub_disposition guards;
	guards.child().default_action();

	signal_hub hub;
	ASSERT_TRUE(hub.install());
	ASSERT_NE(disposition_of(SIGCHLD).sa_handler, SIG_IGN) << "the hub never took SIGCHLD";

	guards.child().ignore();
	EXPECT_TRUE(hub.reassert());
	EXPECT_EQ(disposition_of(SIGCHLD).sa_handler, SIG_IGN)
		<< "reassert stomped an ignore the user asked for";

	hub.uninstall();
}

TEST(UiLoopSignals, ReassertLeavesAForeignHandlerOnTheIgnoredSetStanding) {
	// Rule 4b, and the second defect. The hub never CONSUMED SIGTSTP - its
	// SIG_IGN was only "better than the default action" - so a user's
	// `trap 'cmd' TSTP` outranks it. The old hub re-ignored unconditionally and
	// the trap was not one level removed but erased.
	const every_hub_disposition guards;
	guards.stop().default_action();

	signal_hub hub;
	ASSERT_TRUE(hub.install());
	ASSERT_EQ(disposition_of(SIGTSTP).sa_handler, SIG_IGN);

	install_handler(SIGTSTP, trap_style_handler);
	EXPECT_TRUE(hub.reassert());
	EXPECT_EQ(disposition_of(SIGTSTP).sa_handler, trap_style_handler)
		<< "reassert erased a TSTP trap";

	hub.uninstall();
}

TEST(UiLoopSignals, UninstallRestoresTheEntryDispositionAndNotTheNewest) {
	// The reason `_saved` and `_chain` are two slots. `_chain` follows the newest
	// handler so the trap fires; `_saved` must not, or leaving the editor would
	// hand the process back a disposition it never started with.
	const every_hub_disposition guards;
	guards.child().default_action();

	{
		signal_hub hub;
		ASSERT_TRUE(hub.install());
		install_handler(SIGCHLD, trap_style_handler);
		EXPECT_TRUE(hub.reassert());
		hub.uninstall();
	}

	EXPECT_EQ(disposition_of(SIGCHLD).sa_handler, SIG_DFL)
		<< "uninstall put back the trap's handler rather than the entry disposition";
}

TEST(UiLoopSignals, TheLoopNeverWritesADisposition) {
	// #142's second amendment, as an assertion rather than a convention. Taking
	// the dispositions back used to happen on the LOOP thread, in `enter_read`
	// and on the unpark - two threads writing one piece of process-wide state,
	// the other being the shell thread's `trap` builtin. The re-assert moved to
	// the shell side of the ui layer (`ui/session.cpp`), and what is left here must
	// call no `sigaction` at all: a foreign handler installed after `install()`
	// survives a read entry and a turn untouched.
	const every_hub_disposition guards;
	guards.child().default_action();

	fake_tty tty;
	// THE HUB IS STILL DECLARED BEFORE THE LOOP. It had to be while `~event_loop`
	// called `request_stop` and `request_stop` poked the attached hub's pipe - a
	// hub declared after the loop died first and that poke was a use after scope,
	// which ASan said immediately and is how this line got written. #201 deleted
	// both the destructor's call and the poke; the declaration order stays,
	// because the loop borrows the hub either way and a borrowed thing outliving
	// its borrower is not a rule worth re-deriving per member.
	signal_hub hub;
	event_loop loop{tty.fds(), pipe_options()};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);

	install_handler(SIGCHLD, trap_style_handler);
	loop.enter_read();
	tty.type("x");
	EXPECT_EQ(loop.turn(50).events, 1u);
	loop.leave_read();

	EXPECT_EQ(disposition_of(SIGCHLD).sa_handler, trap_style_handler)
		<< "the loop thread wrote a disposition";

	hub.uninstall();
}

TEST(UiLoopSignals, SighupIsTakenOnlyWhereTheShellRecordsIt) {
	// #142: a hub that took a default SIGHUP swallowed a `kill -HUP`, and
	// `nohup`'s ignore is not the hub's to replace. Only the disposition of a
	// session that is to leave in order (#460) is taken, for the wake. BOTH entry states are
	// checked, because the old conditional got the ignore right and the default
	// wrong - and the default is the one that swallowed a `kill -HUP`.
	{
		const every_hub_disposition guards;
		guards.hangup().ignore();
		signal_hub hub;
		ASSERT_TRUE(hub.install());
		EXPECT_EQ(disposition_of(SIGHUP).sa_handler, SIG_IGN) << "nohup is respected";
		EXPECT_TRUE(hub.reassert());
		EXPECT_EQ(disposition_of(SIGHUP).sa_handler, SIG_IGN);
		hub.uninstall();
	}
	{
		const every_hub_disposition guards;
		guards.hangup().default_action();
		signal_hub hub;
		ASSERT_TRUE(hub.install());
		EXPECT_EQ(disposition_of(SIGHUP).sa_handler, SIG_DFL)
			<< "the hub caught a default-fatal SIGHUP and swallowed it";
		EXPECT_TRUE(hub.reassert());
		EXPECT_EQ(disposition_of(SIGHUP).sa_handler, SIG_DFL);
		hub.uninstall();
	}
}

// ===========================================================================
// The reactors (#202: fibers, where this section used to be the `worker` topic)
// ===========================================================================

TEST(UiLoopReactors, AnEmissionLandsInTheEditorsOwnDecorations) {
	// What the `worker` topic's drain rule used to be asserted through. There is
	// no descriptor and no queue: the reactor's fiber applies its own batch inside
	// the turn, so the assertion is about where the answer LANDS, which is the
	// part that never depended on how it travelled.
	fake_tty tty;
	registry reg;
	std::size_t seen = 0;
	ASSERT_EQ(lesh_reactor_register(&reg, "counter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, &seen),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.enter_read();

	tty.type("ab");
	loop.turn(50);

	ASSERT_TRUE(turn_until(loop, [&] { return loop.applied_batches() > 0; }));
	EXPECT_EQ(seen, 2u) << "the compute saw the whole line";
	// #141: a taken batch lands in the editor's own decorations, namespaced by
	// the reactor that emitted it. There is no loop-side store any more.
	ASSERT_EQ(loop.editor().marks.layers().size(), 1u);
	EXPECT_EQ(loop.editor().marks.layers().front().reactor, "counter");
}

TEST(UiLoopReactors, ABatchComputedAgainstAnOlderGenerationIsDropped) {
	// N-4, and the loop is the only applier, so this is the only place the rule is
	// decided. The staleness is arranged MID-COMPUTE: the reactor yields at its
	// cancellation poll, the host moves the editor's generation on while the fiber
	// is suspended there, and the batch that comes back is about a buffer the
	// editor has left behind.
	//
	// THIS USED TO USE `quiesce()` TO PARK THE GROUP, and #208 took that away: the
	// tty topic is out of the poll set while `executing`, so a keystroke typed
	// after a `quiesce` is not read at all - which is the point of the exclusion,
	// the terminal being the running command's. The yield is a better arrangement
	// anyway: a fiber suspended in the middle of a walk is the production shape,
	// where a parked group with a queued wake was a stand-in for it.
	fake_tty tty;
	registry reg;
	ASSERT_EQ(lesh_reactor_register(&reg, "counter", LESH_EVENT_BUFFER_CHANGED,
	                                &yielding_reactor, nullptr),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.enter_read();

	tty.type("a");
	loop.turn(50);
	// The fiber took the notification, started computing and yielded at its poll:
	// runnable, not finished, and nothing applied yet.
	ASSERT_TRUE(loop.scheduler().runnable(group_mask(fiber_group::emitters)))
		<< "the reactor should be suspended mid-compute at its cancellation poll";
	ASSERT_EQ(loop.applied_batches(), 0u);

	loop.editor().gen.bump();

	ASSERT_TRUE(turn_until(loop, [&] { return loop.dropped_batches() > 0; }));
	EXPECT_EQ(loop.applied_batches(), 0u);
	EXPECT_TRUE(loop.editor().marks.layers().empty());
}

TEST(UiLoopReactors, AcceptingAnAutosuggestionOnTheRealLoopCommitsTheLine) {
	// #154's regression anchor for F-25 on the REAL loop path - the deterministic
	// in-harness cousin of the pty accept test, with no terminal timing in it.
	// The autosuggester runs on ITS OWN FIBER since #202 (it was a helper worker,
	// and before that a pool submission); the whole point of the ticket is that its
	// proposal, not only its virtual text, reaches `state::proposals` where
	// `lesh_proposal_read` walks. Type a prefix, let the batch land, dispatch the
	// DEFAULT accept key, and the buffer must become the whole candidate with one
	// undo entry for the accept.
	//
	// The unit suite drove the accepting actions through `loop_harness::react` +
	// `apply_batch` - a fake scheduler on the test thread - so it never exercised
	// the real notify-compute-apply path end to end. This does, which is the seam
	// #154 was filed against.
	fake_tty tty;
	registry reg;
	vector_history_source history{{"echo hello"}};
	owned_autosuggester self{&history};
	ASSERT_EQ(register_autosuggester(reg, self.get()), 1u);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.enter_read();

	// Type a prefix of the remembered line and let the reactor's batch arrive.
	tty.type("ec");
	ASSERT_TRUE(turn_until(loop, [&] {
		return loop.applied_batches() > 0 && !loop.editor().proposals.empty();
	})) << "the autosuggester's proposal never reached state.proposals";

	// The proposal an accepting action would read is the WHOLE candidate.
	const proposal* offer =
		loop.editor().proposals.find(LESH_PROPOSAL_AUTOSUGGESTION, 0);
	ASSERT_NE(offer, nullptr);
	EXPECT_EQ(offer->bytes, "echo hello");

	// Ctrl-F is the emacs default `accept_suggestion_or_forward_char`, chosen
	// over `<Right>` because it is a single byte with no escape-timing to wait
	// out - the cursor is at the end and a suggestion is showing, so it accepts.
	tty.type("\x06");
	ASSERT_TRUE(turn_until(loop, [&] {
		return std::string{loop.editor().buffer.text()} == "echo hello";
	})) << "the accept never committed; buffer=" << buffer_of(loop);

	// One undo entry for the accept: the typing run is its own step and the
	// accept broke it and added a second (undo.h: every non-inserting action ends
	// the run), so undo puts back exactly what was typed.
	EXPECT_EQ(loop.editor().undo.step_count(), 2u);
	ASSERT_EQ(context_of(loop.editor()).loop().invoke(loop.editor(), "undo", invocation{}).status,
	          LESH_OK);
	EXPECT_EQ(buffer_of(loop), "ec");
}

// ===========================================================================
// The shell, called directly (ADR-0009 as amended by #201)
// ===========================================================================

TEST(UiLoopShell, TheShellStateReactorRunsInPlaceAndLandsWithinTheTurn) {
	// ADR-0009's keystone, with the thread taken out of it (#201): the reactor
	// that reads the alias, function and builtin tables runs on the thread that
	// owns them, and that is this one. What used to be post-serve-reply-drain
	// across a pipe is a call inside `notify_reactors`, so the batch is applied
	// before the turn that produced the keystroke returns - one turn, not two.
	fake_tty tty;
	registry reg;
	fake_shell shell;
	ASSERT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, nullptr),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.attach_shell(shell);
	loop.enter_read();

	tty.type("x");
	loop.turn(50);

	EXPECT_EQ(loop.applied_batches(), 1u) << "the same turn applied it";
	EXPECT_EQ(loop.dropped_batches(), 0u);
	ASSERT_EQ(loop.editor().marks.layers().size(), 1u);
	EXPECT_EQ(loop.editor().marks.layers().front().reactor, "highlighter");
}

TEST(UiLoopShell, AnUnregisteredReactorIsNotCalledAndItsLayerLeaves) {
	// #262: `set +o highlight` unregisters the highlighter, and nothing
	// subscribed costs nothing - the next keystroke runs no compute, and the
	// layer it painted goes rather than waiting for the line to end. Registered
	// again, it runs on the lane it already had.
	fake_tty tty;
	registry reg;
	fake_shell shell;
	ASSERT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, nullptr),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.attach_shell(shell);
	loop.enter_read();

	tty.type("x");
	loop.turn(50);
	ASSERT_EQ(loop.editor().marks.layers().size(), 1u);
	const std::size_t applied = loop.applied_batches();

	ASSERT_EQ(lesh_reactor_unregister(&reg, "highlighter"), LESH_OK);
	tty.type("y");
	loop.turn(50);
	EXPECT_EQ(loop.applied_batches(), applied) << "an unregistered reactor still ran";
	EXPECT_TRUE(loop.editor().marks.layers().empty()) << "its layer stayed on the line";

	ASSERT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, nullptr),
	          LESH_OK);
	tty.type("z");
	loop.turn(50);
	EXPECT_EQ(loop.applied_batches(), applied + 1);
	EXPECT_EQ(loop.editor().marks.layers().size(), 1u);
	EXPECT_EQ(buffer_of(loop), "xyz");
}

TEST(UiLoopShell, EveryKeystrokesHighlightIsFinishedBeforeTheNextOneIsRead) {
	// WHAT REPLACED LATEST-WINS. ADR-0009 gave the `highlight` slot depth one and
	// said "a newer highlight overwrites a pending one, which is the
	// cancellation"; with the reactor run in place there is never a pending one to
	// overwrite, because the call returns before the loop can read the next key.
	// Five keystrokes are five batches applied and none dropped - and the store
	// still holds one layer, because latest-wins lives there and always did.
	//
	// THE COST OF THIS IS THE NEXT TICKET'S. A reactor that walks `$PATH` holds
	// the keystroke it was computed for until it returns; the fiber step is what
	// gives the walk a yield point back.
	fake_tty tty;
	registry reg;
	fake_shell shell;
	ASSERT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, nullptr),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.attach_shell(shell);
	loop.enter_read();

	for (const char* key : {"e", "c", "h", "o", " "}) {
		tty.type(key);
		loop.turn(50);
	}

	EXPECT_EQ(loop.applied_batches(), 5u);
	EXPECT_EQ(loop.dropped_batches(), 0u);
	EXPECT_EQ(loop.editor().marks.layers().size(), 1u);
	EXPECT_EQ(buffer_of(loop), "echo ");
}

TEST(UiLoopShell, AcceptCallsExecuteOnThisThreadBeforeTheTurnReturns) {
	// THE WHOLE OF #201 IN ONE ASSERTION. `execute` used to be a message filled in
	// on this thread and run on another, with the loop blocked in a second poll
	// until the reply came back. It is a call now: it happens inside the turn that
	// carried the accept, on the thread that made it.
	fake_tty tty;
	fake_shell shell;
	shell.execute_status = 42;

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();

	// Enter is the session's binding, not a default (F-35), so the accepting key
	// is bound here the way `ui_session_tests.cpp` binds one.
	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_accept", &accepting_action, nullptr),
	          LESH_OK);
	keymap* map = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(map, nullptr);
	std::string encoded;
	ASSERT_TRUE(parse_key_notation("<C-a>", encoded));
	map->bind(encoded, "ask_accept");

	std::thread::id ran_on;
	shell.on_execute = [&] { ran_on = std::this_thread::get_id(); };

	tty.type("echo hi\x01");
	const turn_result result = loop.turn(50);

	EXPECT_EQ(shell.executed, "echo hi") << "no second turn was needed";
	EXPECT_EQ(ran_on, std::this_thread::get_id()) << "and no second thread";
	EXPECT_EQ(loop.exit_status(), 42);
	EXPECT_EQ(buffer_of(loop), "") << "the line is finished and the editor is fresh";
	EXPECT_FALSE(result.exiting);
}

namespace {

int32_t cancelling_action(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_cancel_line(editor);
}

} // namespace

TEST(UiLoopShell, UndoNeverReachesBackPastAnAcceptOrACancel) {
	// F-1 as amended by #173: undo is unlimited WITHIN a line, and the line
	// boundary resets it - zsh beeps at Ctrl-_ on a fresh prompt, readline frees
	// its undo list at accept. Before #173 the history outlived the line, and
	// Ctrl-_ on a fresh prompt put the command that had just run back.
	fake_tty tty;
	fake_shell shell;
	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();

	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_accept", &accepting_action, nullptr),
	          LESH_OK);
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_cancel", &cancelling_action, nullptr),
	          LESH_OK);
	keymap* map = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(map, nullptr);
	std::string accept_key;
	std::string cancel_key;
	ASSERT_TRUE(parse_key_notation("<C-a>", accept_key));
	ASSERT_TRUE(parse_key_notation("<C-g>", cancel_key));
	map->bind(accept_key, "ask_accept");
	map->bind(cancel_key, "ask_cancel");

	// Accept, then Ctrl-_ (the emacs `undo`): nothing comes back.
	tty.type("echo hi\x01");
	loop.turn(50);
	ASSERT_EQ(shell.executed, "echo hi");
	ASSERT_EQ(buffer_of(loop), "");
	EXPECT_FALSE(loop.editor().undo.can_undo());
	tty.type("\x1f");
	loop.turn(50);
	EXPECT_EQ(buffer_of(loop), "") << "undo reached back into an accepted line";

	// Undo still works within the new line.
	tty.type("ls");
	loop.turn(50);
	tty.type("\x1f");
	loop.turn(50);
	EXPECT_EQ(buffer_of(loop), "");

	// Cancel, then Ctrl-_: nothing comes back either.
	tty.type("abc\x07");
	loop.turn(50);
	ASSERT_EQ(buffer_of(loop), "");
	EXPECT_FALSE(loop.editor().undo.can_undo());
	tty.type("\x1f");
	loop.turn(50);
	EXPECT_EQ(buffer_of(loop), "") << "undo reached back into a cancelled line";
	EXPECT_FALSE(loop.editor().undo.can_redo());
}

TEST(UiLoopShell, APortCallIsSynchronousFromTheActionsPointOfView) {
	// #92's contract, and the implementation change #92 predicted, twice: ADR-0009
	// made it a cross-thread round trip, #201 made it a call. The action blocks
	// either way, and the terminal keeps the EDITOR's modes throughout (fish
	// #7770).
	fake_tty tty;
	fake_shell shell;
	shell.port_status = 3;

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();

	const port_result answered = loop.call_port("echo from an action");

	EXPECT_TRUE(answered.answered);
	EXPECT_EQ(answered.status, 3);
	EXPECT_EQ(shell.called, "echo from an action");
}

TEST(UiLoopShell, ASixteenKeyTurnWithAnAcceptInTheMiddleLosesNothing) {
	// WHAT #162 LEFT BEHIND, AND WHERE THE HAZARD WENT (#202). #162 was a
	// heap-use-after-free: the turn walked `_events` by reference while `handle`
	// pushed onto it, and the push reallocated the vector out from under the walk.
	// Two producers found it in turn - a shell message drained inside
	// `wait_on_shell` (deleted by #201) and the in-place shell reactor's own
	// `worker_result` (deleted here) - and the reactor's push now happens from a
	// FIBER SLICE, which `turn` runs between its two event walks rather than inside
	// one. So the hazard has no producer left; the swap stays as the rule, and this
	// is the test that says the SEQUENCE is still lossless.
	//
	// The arithmetic is still the anchor. `event_loop` reserves exactly sixteen
	// events, so sixteen bytes read in one go fill the queue to its capacity - and
	// the accept is in the MIDDLE of them, so the walk still has elements to
	// dereference after a `quiesce` has parked the emitters group underneath it.
	fake_tty tty;
	registry reg;
	fake_shell shell;
	// DECLARED BEFORE THE LOOP so it outlives it: `~event_loop` runs the emitters
	// out to their next poll, and that poll reads the reactor's userdata.
	std::size_t seen_length = 0;
	ASSERT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_BUFFER_CHANGED,
	                                &counting_reactor, &seen_length),
	          LESH_OK);

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_registry(reg);
	loop.attach_shell(shell);
	loop.enter_read();

	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_accept", &accepting_action, nullptr),
	          LESH_OK);
	keymap* map = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(map, nullptr);
	std::string encoded;
	ASSERT_TRUE(parse_key_notation("<C-a>", encoded));
	map->bind(encoded, "ask_accept");

	tty.type("12345678\x01" "abcdefg");
	const turn_result first = loop.turn(50);
	EXPECT_EQ(shell.executed, "12345678");
	// Left unread for the command, which took none (#500).
	EXPECT_EQ(buffer_of(loop), "");
	const turn_result second = loop.turn(50);
	EXPECT_EQ(buffer_of(loop), "abcdefg")
		<< "the seven keys typed after the accept still reached the fresh line";
	// SIXTEEN KEYS PLUS ONE. Fifteen of the sixteen change the buffer - the accept
	// itself changes none - and all fifteen send into a capacity-one conflating
	// slot, so there is ONE compute and ONE `worker_result`, pushed by the trailing
	// slice and walked by the pass after it. It was 31 and 15 when every keystroke
	// had a worker of its own; the drop to 17 and 1 is latest-wins arriving where
	// #90 always said it should.
	EXPECT_EQ(first.events + second.events, 17u)
		<< "the event a trailing slice pushed was dropped rather than walked";
	// One more, for the accepted line's last frame (#462).
	EXPECT_EQ(loop.applied_batches(), 2u);
	// AND THE LAST COMPUTE IS FOR THE LINE THAT SURVIVED. Seven of the fifteen sends
	// landed while the group was parked for the execution; the resume replayed the
	// wake, and what the fiber then received was the newest of them.
	ASSERT_EQ(loop.editor().marks.layers().size(), 1u);
	EXPECT_EQ(loop.editor().marks.layers().front().reactor, "highlighter");
	EXPECT_EQ(seen_length, 7u) << "the batch was computed for `abcdefg`";
}

// ===========================================================================
// Accept and quiesce
// ===========================================================================

TEST(UiLoopQuiesce, AcceptParksTheEmittersBeforeTheShellRuns) {
	// The whole of quiesce, asserted from inside the execution: by the time
	// `execute` runs, the emitters group is parked and the terminal has been handed
	// back. That is the moment a fork is legal - and since #201 the fork happens
	// one stack frame below this assertion rather than on another thread, which
	// makes the ordering the call's own. #202 turned "the helper pool is parked"
	// into one scheduler bit and left the ordering alone.
	fake_tty tty;
	fake_shell shell;

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();

	bool parked_during_execute = false;
	shell.on_execute = [&] {
		parked_during_execute =
			loop.scheduler().group_parked(group_index(fiber_group::emitters));
	};
	shell.execute_status = 42;

	tty.type("echo hi");
	loop.turn(50);
	ASSERT_EQ(buffer_of(loop), "echo hi");

	const std::optional<std::int32_t> status = loop.accept_current_line();

	EXPECT_TRUE(parked_during_execute) << "quiesce is the emitters parked plus the terminal";
	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(*status, 42);
	EXPECT_EQ(shell.executed, "echo hi");
	// The line is finished and the editor is fresh, in one edit so undo does not
	// walk back into a command that has already run.
	EXPECT_EQ(buffer_of(loop), "");
	// And the resume released it: the group is runnable again.
	EXPECT_FALSE(loop.scheduler().group_parked(group_index(fiber_group::emitters)));
	EXPECT_FALSE(loop.quiesced());
}

TEST(UiLoopQuiesce, QuiesceIsIdempotentAndOneResumeUndoesIt) {
	// #203: the depth counter is a bit. Two parks used to need two resumes, which
	// was #91's apparatus for a set of threads that could each ask for one; the
	// two callers are `accept_current_line` and `finish_cancelled_line` and
	// neither is reachable from inside the other, so what a second call means now
	// is "nothing to do".
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	loop.quiesce();
	EXPECT_TRUE(loop.quiesced());
	loop.assert_quiesced();
	loop.quiesce();
	EXPECT_TRUE(loop.quiesced()) << "a second park is a no-op, not a second park";
	loop.assert_quiesced();

	loop.resume_after_execution();
	EXPECT_FALSE(loop.quiesced()) << "one resume undoes both calls";
	EXPECT_FALSE(loop.scheduler().group_parked(group_index(fiber_group::emitters)));
}

TEST(UiLoopSignals, ASigintRunsTheInterruptActionOnlyWhileTheShellStillOwesIt) {
	// #241. The hub hears a SIGINT the running command already answered - the
	// line abandoned, or the INT trap run - and hands it to the first turn back at
	// the prompt. Cancelling for it painted `^C` and a prompt a second time. The
	// shell's own pending flag is what tells the two apart, and the event still
	// reaches the editor either way: only the cancel is gated.
	for (const bool owed : {true, false}) {
		fake_tty tty;
		fake_shell shell;
		lesh::testing::fake_knowledge knowledge;
		knowledge.interrupt_owed = owed;
		loop_options options = pipe_options();
		options.interrupt_action = "count_interrupts";
		event_loop loop{tty.fds(), options};
		registry& reg = context_of(loop.editor()).actions();
		ASSERT_EQ(lesh_action_register(&reg, "count_interrupts", &counting_action, nullptr),
		          LESH_OK);
		loop.attach_shell(shell, nullptr, nullptr, &knowledge);
		loop.enter_read();

		const int before = g_action_runs.load();
		loop.signals().deliver(SIGINT);
		const turn_result result = loop.turn(50);
		EXPECT_EQ(result.events, 1u) << "owed=" << owed;
		EXPECT_EQ(g_action_runs.load() - before, owed ? 1 : 0) << "owed=" << owed;
		loop.leave_read();
	}
}

TEST(UiLoopSignals, AnInterruptAmongTheKeysStandsWhereItWasTyped) {
	// #544. What is read later was typed behind the Ctrl-C: with all of it read
	// first, `f`, Ctrl-C, `ls` Enter was the line `fls`, and the interrupt its own.
	constexpr int kKeys = 4000;
	int left = 0;
	for (int round = 0; left < 3 && round < 1000; ++round) {
		fake_tty tty;
		event_loop loop{tty.fds(), pipe_options()};
		loop.enter_read();
		tty.type(std::string(kKeys, 'a'));
		const auto unread = [&tty] {
			int n = 0;
			(void)::ioctl(tty.fds().input, FIONREAD, &n);
			return n;
		};
		std::thread presser{[&] {
			while (unread() == kKeys) {}
			loop.signals().deliver(SIGINT);
			left = unread();
		}};
		const turn_result result = loop.turn(1000);
		presser.join();
		// The byte being read as the signal comes is on neither side.
		if (left >= 3) {
			EXPECT_LE(result.events, static_cast<std::size_t>(kKeys - left + 2)) << "left " << left;
			EXPECT_EQ(buffer_of(loop).size(), result.events - 1);
		}
		loop.leave_read();
	}
	EXPECT_GE(left, 3) << "no signal came during a read";
}

TEST(UiLoopSignals, AnInterruptEndsASequenceThatHadBegun) {
	// #544. The flush took the rest of it: `ls` typed next must not be that rest.
	for (const std::string_view begun : {"\x1b[", "\x1b[1;5", "\x1bO", "\xe2\x82", "\x18", "\x1b" "5"}) {
		fake_tty tty;
		loop_options options = pipe_options();
		options.interrupt_action = "count_interrupts";
		event_loop loop{tty.fds(), options};
		ASSERT_EQ(lesh_action_register(&context_of(loop.editor()).actions(), "count_interrupts",
		                               &counting_action, nullptr),
		          LESH_OK);
		loop.enter_read();
		tty.type(begun);
		loop.turn(0);
		loop.signals().deliver(SIGINT);
		tty.type("ls");
		const turn_result result = loop.turn(50);
		EXPECT_GE(result.events, 3u);
		EXPECT_TRUE(buffer_of(loop).ends_with("ls")) << ::testing::PrintToString(begun) << ": " << buffer_of(loop);
	}
}

TEST(UiLoopSignals, AnEscBehindAnInterruptIsTheNextLines) {
	// #546. The Esc still waits for more when the cancelled line goes to the shell,
	// and went with the terminal. One typed before the Ctrl-C goes with its line.
	for (const bool before : {false, true}) {
		fake_tty tty;
		fake_shell shell;
		loop_options options = pipe_options();
		options.interrupt_action = "ask_cancel";
		event_loop loop{tty.fds(), options};
		loop.attach_shell(shell);
		ASSERT_EQ(lesh_action_register(&context_of(loop.editor()).actions(), "count_escs",
		                               &counting_action, nullptr),
		          LESH_OK);
		ASSERT_EQ(lesh_action_register(&context_of(loop.editor()).actions(), "ask_cancel",
		                               &cancelling_action, nullptr),
		          LESH_OK);
		std::string esc;
		ASSERT_TRUE(parse_key_notation("<Esc>", esc));
		context_of(loop.editor()).keymaps().find(keymap_registry::emacs)->bind(esc, "count_escs");
		loop.enter_read();
		tty.type("ab");
		loop.turn(50);
		const int escs = g_action_runs.load();
		int cancels = 0;
		shell.on_execute = [&] { ++cancels; };
		if (before) {
			tty.type("\x1b");
			loop.turn(50);
			ASSERT_EQ(g_action_runs.load(), escs) << "the Esc did not wait";
			loop.signals().deliver(SIGINT);
			loop.turn(50);
			ASSERT_EQ(cancels, 1);
		} else {
			loop.signals().deliver(SIGINT);
			tty.type("\x1b");
		}
		ASSERT_TRUE(turn_until(loop, [&] { return cancels == 1; }));
		const int at_cancel = g_action_runs.load();
		(void)turn_until(loop, [&] { return g_action_runs.load() != at_cancel; }, 60);
		EXPECT_EQ(g_action_runs.load() - at_cancel, before ? 0 : 1) << "before=" << before;
		tty.type("cd");
		EXPECT_TRUE(turn_until(loop, [&] { return buffer_of(loop) == "cd"; })) << buffer_of(loop);
		loop.leave_read();
	}
}

TEST(UiLoopQuiesce, ASignalArrivingDuringExecutionIsNotLost) {
	// #201 moved the mechanism and kept the fact. The loop used to be blocked in a
	// second poll over the `shell` and `signal` topics for the whole execution and
	// pushed what arrived onto `_deferred`; now nothing polls while `execute` runs,
	// and what holds the signal is the self-pipe byte the handler wrote. Either
	// way the next ordinary turn delivers it: nothing is dropped because the
	// editor was not there to receive it.
	fake_tty tty;
	fake_shell shell;

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();

	// Delivered from inside `execute`, which is the window where the editor does
	// not exist as far as the terminal is concerned.
	shell.on_execute = [&] { loop.signals().deliver(SIGINT); };

	loop.accept_current_line();

	const turn_result result = loop.turn(0);
	EXPECT_EQ(result.events, 1u);
}

// ===========================================================================
// The timer topic
// ===========================================================================

TEST(UiLoopTimers, AnArmedTimerDispatchesItsAction) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	// THE STATE'S OWN REGISTRY, which is what the session attaches and what a
	// keystroke reaches (#144). It matters here since #168: an expiry is a
	// `timer_fired` EVENT and `step` dispatches it through `context_of(state)`, so
	// a timer armed on some other registry is a timer whose action nothing can
	// find - which is the same thing a key bound to an unregistered name is.
	registry& reg = context_of(loop.editor()).actions();
	ASSERT_EQ(lesh_action_register(&reg, "tick", &counting_action, nullptr), LESH_OK);

	std::uint64_t id = 0;
	ASSERT_EQ(lesh_timer_start(&reg, 5, "tick", &id), LESH_OK);
	EXPECT_NE(id, 0u);

	loop.attach_registry(reg);
	loop.enter_read();

	const int before = g_action_runs.load();
	ASSERT_TRUE(turn_until(loop, [&] { return g_action_runs.load() > before; }));
	EXPECT_GE(loop.timer_dispatches(), 1u);

	EXPECT_EQ(lesh_timer_stop(&reg, id), LESH_OK);
	EXPECT_EQ(lesh_timer_stop(&reg, id), LESH_ERR_NOTFOUND) << "an id is stopped once";
}

TEST(UiLoopTimers, TheTimeoutIsTheMinimumDeadlineAndMinusOneWhenNothingWaits) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	registry& reg = context_of(loop.editor()).actions();
	loop.attach_registry(reg);
	loop.enter_read();

	// Unarmed, the mechanism costs nothing: the loop blocks.
	EXPECT_EQ(loop.poll_timeout_ms(), -1);

	std::uint64_t id = 0;
	ASSERT_EQ(lesh_timer_start(&reg, 1000, "tick", &id), LESH_OK);
	loop.turn(0);  // the arm is an effect, taken at the top of a turn
	const int timeout = loop.poll_timeout_ms();
	EXPECT_GT(timeout, 0);
	EXPECT_LE(timeout, 1001);
}

// AN INTERVAL PAST WHAT THE CLOCK CAN HOLD IS "NOT SOON", never "now" (the
// ui review). `lesh_timer_start` takes any non-zero `uint64_t`; converted straight
// into `milliseconds` - signed - `UINT64_MAX` read as -1 and the timer came due
// on every turn, with a zero poll timeout: a spun core. A month's interval
// overflowed the `int` the timeout is returned in. Both clamp instead.
TEST(UiLoopTimers, AnIntervalPastTheClocksRangeNeitherFiresNowNorOverflowsTheTimeout) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	registry& reg = context_of(loop.editor()).actions();
	ASSERT_EQ(lesh_action_register(&reg, "tick", &counting_action, nullptr), LESH_OK);
	loop.attach_registry(reg);
	loop.enter_read();

	for (const std::uint64_t interval :
	     {std::numeric_limits<std::uint64_t>::max(), std::uint64_t{1} << 63,
	      std::uint64_t{30} * 24 * 60 * 60 * 1000}) {
		std::uint64_t id = 0;
		ASSERT_EQ(lesh_timer_start(&reg, interval, "tick", &id), LESH_OK);
		loop.turn(0);
		EXPECT_EQ(loop.timer_dispatches(), 0u) << interval;
		EXPECT_GT(loop.poll_timeout_ms(), 1000) << interval;
		ASSERT_EQ(lesh_timer_stop(&reg, id), LESH_OK);
		loop.turn(0);
	}
}

TEST(UiLoopTimers, ZeroIntervalAndABadNameAreRefused) {
	registry reg;
	std::uint64_t id = 0;
	EXPECT_EQ(lesh_timer_start(&reg, 0, "tick", &id), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_timer_start(&reg, 5, "NotSnakeCase", &id), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_timer_start(nullptr, 5, "tick", &id), LESH_ERR_INVAL);
	// Nothing was minted and nothing was queued: a refused arm leaves neither an
	// id behind nor an `arm_timer` for the host to act on (#168).
	EXPECT_TRUE(reg.armed_timers.empty());
	EXPECT_TRUE(reg.pending.empty());
}

TEST(UiLoopTimers, AnActionsExitOutcomeEndsTheLoop) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	registry& reg = context_of(loop.editor()).actions();
	ASSERT_EQ(lesh_action_register(&reg, "quit", &exiting_action, nullptr), LESH_OK);
	std::uint64_t id = 0;
	ASSERT_EQ(lesh_timer_start(&reg, 1, "quit", &id), LESH_OK);

	loop.attach_registry(reg);
	loop.enter_read();

	ASSERT_TRUE(turn_until(loop, [&] { return loop.exiting(); }));
	EXPECT_EQ(loop.exit_status(), 7);
}

// ===========================================================================
// Rendering
// ===========================================================================

TEST(UiLoopRender, TheLoopKeepsThePreviousSurfaceAndDiffsAgainstIt) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	loop.render();
	const std::string first = tty.painted();
	EXPECT_FALSE(first.empty()) << "the first render is a full paint";

	tty.type("a");
	loop.turn(50);
	const std::string second = tty.painted();
	EXPECT_FALSE(second.empty());
	// A one-character edit is a much smaller update than a repaint of the whole
	// surface - which is what keeping `previous` here buys.
	EXPECT_LT(second.size(), first.size());
}

TEST(UiLoopRender, AResizeForcesAFullRepaint) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	tty.type("hello");
	loop.turn(50);
	(void)tty.painted();

	// The size the pipe reports never changes, so drive the invalidation the way
	// a resize does: the previous surface is a different shape and cannot be
	// diffed against.
	loop.editor().columns = 40;
	loop.invalidate();
	loop.render();
	EXPECT_FALSE(tty.painted().empty());
}

// #185: a resize used to paint the new frame from wherever the cursor was - the
// end of the buffer - so every resize left one more copy of the prompt on
// screen. The repaint now walks up to the top of the frame the terminal is
// SHOWING, erases from there down, and paints. How far up that is is the whole
// question, and these four are its cases.
//
// THE ASSERTION IS THE PREFIX AND NOT THE WHOLE PAINT. What follows the erase is
// `paint`'s business and `LeshperBlitter` pins it byte for byte; what belongs to
// the loop is the count of rows, because only the loop knows what the terminal
// did to the old frame.

TEST(UiLoopRender, AResizeRepaintsFromTheTopOfTheReflowedFrame) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	// `> ` plus sixty cells is one row at eighty columns and two at forty, and
	// the cursor sits at the end of it either way - so a reflowing terminal has
	// put the frame's top one row above the cursor.
	tty.type(std::string(60, 'a'));
	loop.turn(50);
	ASSERT_EQ(buffer_of(loop).size(), 60u);
	(void)tty.painted();

	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	EXPECT_TRUE(narrower.starts_with("\r\x1b[1A\x1b[J"))
		<< "expected a walk up one row and an erase, got: " << narrower.substr(0, 16);

	// And back. The same input at eighty columns is one row again, so the cursor
	// is already on the frame's top row and there is no walk to do - only the
	// erase, which is what stops the two-row frame from outliving the one-row one.
	loop.editor().columns = 80;
	loop.render();
	const std::string wider = tty.painted();
	EXPECT_TRUE(wider.starts_with("\r\x1b[J"))
		<< "expected an erase with no cursor-up, got: " << wider.substr(0, 16);
	EXPECT_FALSE(wider.starts_with("\r\x1b[1A"));
}

TEST(UiLoopRender, RowsAfterAHardNewlineDoNotMergeIntoTheOneBeforeThem) {
	// The reason the start row is a RE-LAYOUT and not arithmetic on the old row
	// count. Sixty-two cells and twelve cells are two rows at eighty columns; if
	// the reflow model simply rewrapped seventy-four cells it would make two rows
	// at forty as well, and the repaint would land one row short of the frame's
	// top. `lay_out` starts a new row at a U+000A at either width, so the answer
	// is three rows and the walk is two.
	loop_options options = pipe_options();
	options.continuation = "..";
	fake_tty tty;
	event_loop loop{tty.fds(), options};
	loop.enter_read();

	state& s = loop.editor();
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                 std::string(60, 'a') + "\n" + std::string(10, 'b'));
	s.cursor = s.buffer.end_position();
	s.gen.bump();
	loop.render();
	(void)tty.painted();

	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	EXPECT_TRUE(narrower.starts_with("\r\x1b[2A\x1b[J"))
		<< "expected a walk up two rows, got: " << narrower.substr(0, 16);
}

TEST(UiLoopRender, ATerminalThatDoesNotReflowKeepsTheRowCountItAlreadyHad) {
	// xterm and Terminal.app leave the rows where they were, so the frame's top
	// is as far up as the picture we painted says - the count from BEFORE the
	// resize, which for a one-row frame is no rows at all.
	loop_options options = pipe_options();
	options.assume_reflow = false;
	fake_tty tty;
	event_loop loop{tty.fds(), options};
	loop.enter_read();
	tty.type(std::string(60, 'a'));
	loop.turn(50);
	ASSERT_EQ(buffer_of(loop).size(), 60u);
	(void)tty.painted();

	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	EXPECT_TRUE(narrower.starts_with("\r\x1b[J"))
		<< "expected the unreflowed row count, got: " << narrower.substr(0, 16);
	EXPECT_FALSE(narrower.starts_with("\r\x1b[1A"));
}

TEST(UiLoopRender, AResizeRepaintsTheSoftRowsThroughTheWrapAndNeverMovesBetweenThem) {
	// #189, and the half of #185 that its fix left open. The walk back up to the
	// frame's top assumes the terminal reflowed the frame as ONE soft-wrapped
	// logical line - but the paint moved between every pair of rows with `\r`
	// and `ESC[B`, which makes each of them a hard line of its own. So the two
	// models disagreed: a shrink clipped every row separately and left fragments,
	// and a grow never rejoined them and left the old top row behind.
	//
	// `> ` plus a hundred cells is soft-wrapped at every width here - two rows at
	// eighty, three at forty - so EVERY row below the top is a continuation, and
	// any vertical move at all in the paint is a soft row painted as a hard one.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	tty.type(std::string(100, 'a'));
	loop.turn(50);
	ASSERT_EQ(buffer_of(loop).size(), 100u);
	(void)tty.painted();

	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	// Three rows at forty, and the cursor is on the last of them - so the frame
	// the terminal is showing starts two rows up.
	EXPECT_TRUE(narrower.starts_with("\r\x1b[2A\x1b[J"))
		<< "expected a walk up two rows and an erase, got: " << narrower.substr(0, 16);
	EXPECT_EQ(narrower.find("\x1b[1B"), std::string::npos)
		<< "a soft row was reached by moving to it: " << narrower;
	EXPECT_EQ(narrower.find("\x1b[B"), std::string::npos) << narrower;

	// AND BACK, which is the case the ticket's screenshots are of. Two rows
	// again, the second of them soft, and still not one move between them.
	loop.editor().columns = 80;
	loop.render();
	const std::string wider = tty.painted();
	EXPECT_TRUE(wider.starts_with("\r\x1b[1A\x1b[J"))
		<< "expected a walk up one row, got: " << wider.substr(0, 16);
	EXPECT_EQ(wider.find("\x1b[1B"), std::string::npos)
		<< "a soft row was reached by moving to it: " << wider;
	EXPECT_EQ(wider.find("\x1b[B"), std::string::npos) << wider;
	EXPECT_NE(wider.find(std::string(100, 'a')), std::string::npos)
		<< "the buffer must reach the wire as one unbroken run of cells";
}

TEST(UiLoopRender, ARepaintStillMovesToARowThatBeginsAfterAHardNewline) {
	// The other side of #189: a hard newline is a line of its own to the
	// terminal at every width, so the row it starts is POSITIONED to. Sixty
	// cells wrap at forty columns and the `b` line does not, which puts one of
	// each in the same paint.
	loop_options options = pipe_options();
	options.continuation = "..";
	fake_tty tty;
	event_loop loop{tty.fds(), options};
	loop.enter_read();

	state& s = loop.editor();
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                 std::string(60, 'a') + "\n" + std::string(10, 'b'));
	s.cursor = s.buffer.end_position();
	s.gen.bump();
	loop.render();
	(void)tty.painted();

	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	// Exactly one vertical move: none into the soft row, one into the row the
	// newline starts.
	std::size_t moves = 0;
	for (std::size_t at = narrower.find("\x1b[1B"); at != std::string::npos;
	     at = narrower.find("\x1b[1B", at + 1))
		++moves;
	EXPECT_EQ(moves, 1u) << narrower;
}

TEST(UiLoopRender, TheFirstPaintOfAReadErasesNothing) {
	// The other half of the contract: with no previous frame the cursor really is
	// at the surface's origin and the rows below it are not ours. An ESC[J here
	// would erase whatever the last command printed.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	loop.render();
	const std::string first = tty.painted();
	EXPECT_FALSE(first.empty());
	EXPECT_EQ(first.find("\x1b[J"), std::string::npos) << first;
}

// ===========================================================================
// Synchronized output (#411)
// ===========================================================================
//
// Every frame between `CSI ? 2026 h` and `CSI ? 2026 l`, in its own buffer,
// once a terminal has said it takes the bracket. A pipe is never asked, so the
// cases here say yes for it with `assume_synchronized_output` - the bench's
// seam; the asking and the answer are `UiPty`'s.

namespace {

constexpr std::string_view kSyncBegin = "\x1b[?2026h";
constexpr std::string_view kSyncEnd = "\x1b[?2026l";

std::size_t occurrences(std::string_view haystack, std::string_view needle) {
	std::size_t count = 0;
	for (std::size_t at = haystack.find(needle); at != std::string_view::npos;
	     at = haystack.find(needle, at + needle.size()))
		++count;
	return count;
}

// One bracket, around all of it: the begin is the first byte, the end the last.
::testing::AssertionResult one_bracket(std::string_view painted) {
	if (occurrences(painted, kSyncBegin) != 1 || occurrences(painted, kSyncEnd) != 1
	    || !painted.starts_with(kSyncBegin) || !painted.ends_with(kSyncEnd))
		return ::testing::AssertionFailure() << "not one bracket around the frame: "
		                                     << ::testing::PrintToString(std::string{painted});
	return ::testing::AssertionSuccess();
}

} // namespace

TEST(UiLoopSynchronizedOutput, NoMarkersUntilTheTerminalSaysItTakesThem) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();
	loop.render();
	tty.type("abc");
	loop.turn(50);
	const std::string painted = tty.painted();
	ASSERT_FALSE(painted.empty());
	EXPECT_EQ(painted.find("\x1b[?2026"), std::string::npos) << painted;
	EXPECT_FALSE(loop.tty().synchronized().on()) << "a pipe is never asked, so never answers";
}

TEST(UiLoopSynchronizedOutput, EveryKindOfFrameIsOneBracket) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.tty().assume_synchronized_output(true);
	loop.enter_read();

	// The first paint of a read (`paint_into`).
	loop.render();
	EXPECT_TRUE(one_bracket(tty.painted())) << "the first paint";

	// A keystroke's diff (`update_into`).
	tty.type("a");
	loop.turn(50);
	EXPECT_TRUE(one_bracket(tty.painted())) << "a keystroke";

	// A repaint over a frame still on screen (`paint_from`): a resize.
	tty.type(std::string(60, 'b'));
	loop.turn(50);
	(void)tty.painted();
	loop.editor().columns = 40;
	loop.render();
	const std::string narrower = tty.painted();
	EXPECT_TRUE(one_bracket(narrower)) << "a resize";
	EXPECT_TRUE(narrower.starts_with(std::string{kSyncBegin} + "\r\x1b[1A\x1b[J"))
		<< "the walk up and the erase are inside the bracket";

	// A forced repaint (`invalidate`, the clear-screen's and a function's path).
	loop.invalidate();
	loop.render();
	EXPECT_TRUE(one_bracket(tty.painted())) << "a forced repaint";
}

TEST(UiLoopSynchronizedOutput, AFrameThatWritesNothingWritesNoMarkers) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.tty().assume_synchronized_output(true);
	loop.enter_read();
	loop.render();
	ASSERT_TRUE(one_bracket(tty.painted()));
	// Nothing changed: no cells, no cursor, and so no bracket either.
	loop.render();
	EXPECT_EQ(tty.painted(), "");
}

TEST(UiLoopSynchronizedOutput, AClearScreenAndTheFrameOnItAreOneUpdate) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.tty().assume_synchronized_output(true);
	loop.enter_read();
	tty.type("abc");
	loop.turn(50);
	(void)tty.painted();
	tty.type("\x0c");  // Ctrl-L, `clear_screen`
	loop.turn(50);
	const std::string painted = tty.painted();
	EXPECT_TRUE(one_bracket(painted));
	EXPECT_TRUE(painted.starts_with(std::string{kSyncBegin} + "\x1b[H\x1b[2J"))
		<< "the home and erase lead the frame painted on the cleared screen: " << painted;
	EXPECT_NE(painted.find("abc"), std::string::npos) << painted;
}

TEST(UiLoopSynchronizedOutput, AnAcceptedLineLeavesNoBracketOpen) {
	fake_tty tty;
	fake_shell shell;
	event_loop loop{tty.fds(), pipe_options()};
	loop.tty().assume_synchronized_output(true);
	loop.attach_shell(shell);
	loop.enter_read();
	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_accept", &accepting_action, nullptr),
	          LESH_OK);
	keymap* map = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(map, nullptr);
	std::string encoded;
	ASSERT_TRUE(parse_key_notation("<C-a>", encoded));
	map->bind(encoded, "ask_accept");
	std::string wire;
	shell.on_execute = [&] { wire = tty.painted(); };

	// The keys and the accept in one read: frames cut short by the accept.
	tty.type("echo hi\x01");
	loop.turn(50);
	ASSERT_EQ(shell.executed, "echo hi");
	// What the command was handed: every begin has its end, in order, and the
	// last end comes before the line's newline.
	ASSERT_GE(occurrences(wire, kSyncBegin), 1u) << wire;
	EXPECT_EQ(occurrences(wire, kSyncBegin), occurrences(wire, kSyncEnd)) << wire;
	std::size_t at = 0;
	for (std::size_t begin = wire.find(kSyncBegin); begin != std::string::npos;
	     begin = wire.find(kSyncBegin, at)) {
		const std::size_t end = wire.find(kSyncEnd, begin);
		ASSERT_NE(end, std::string::npos) << wire;
		const std::size_t next = wire.find(kSyncBegin, begin + 1);
		EXPECT_TRUE(next == std::string::npos || end < next) << "nested brackets: " << wire;
		at = end;
	}
	EXPECT_LT(wire.rfind(kSyncEnd), wire.rfind("\r\n")) << wire;
}

// ===========================================================================
// The theme's variable overrides (#216)
// ===========================================================================
//
// STAGE 2 OF THE PALETTE UNIFICATION, and the assertions are about the WIRE
// rather than about a table, because the wire is the only place the whole chain
// is visible: the shell's variable, the grammar, the bind, the layout's pen, the
// blitter's SGR. A test that read the table back would agree with the overlay
// about everything except whether any of it reached the terminal.
//
// THE PENS ARE READ AS `38;5;<slot>`, which is what an indexed colour is on the
// wire and what the default theme has been since #215; a truecolor override is
// `38;2;<r>;<g>;<b>`, and the one case that asserts it says so at a terminal
// that can do it.

namespace {

// A loop with a registry, a shell, a knowledge and one span in one interned
// style - the smallest thing that can paint a themed cell.
//
// The word is four cells wide and the span covers all of it, so the pen the
// theme resolves is on the wire immediately before the text: what each case
// below asserts is one `38;...` run and the letters after it.
class themed_line {
public:
	explicit themed_line(std::string_view style_name, bool truecolor = false) {
		registry& reg = make(truecolor);
		const std::string name{style_name};
		[&] { ASSERT_EQ(lesh_style_intern(&reg, name.c_str(), &_id), LESH_OK); }();
		start(reg);
	}

	// The span in a LITERAL pen (#310) rather than a semantic name.
	themed_line(std::uint32_t fg, std::uint32_t bg, std::uint32_t attrs) {
		registry& reg = make(false);
		[&] { ASSERT_EQ(lesh_style_intern_pen(&reg, fg, bg, attrs, &_id), LESH_OK); }();
		start(reg);
	}

private:
	registry& make(bool truecolor) {
		loop_options options = pipe_options();
		if (truecolor)
			options.capabilities.colors = color_depth::truecolor;
		_loop = std::make_unique<event_loop>(_tty.fds(), options);
		return context_of(_loop->editor()).actions();
	}

	void start(registry& reg) {
		_loop->attach_registry(reg);
		// The fourth argument is the whole of #216's seam on this side.
		_loop->attach_shell(_shell, nullptr, nullptr, &knowledge);
		_loop->enter_read();

		state& s = _loop->editor();
		s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
		                 std::string("word"));
		s.cursor = s.buffer.end_position();
		lesh::tl::vector<decoration_span> spans{decoration_span{0, 4, _id}};
		lesh::tl::vector<virtual_text> texts;
		s.marks.apply("test", spans, texts);
		s.gen.bump();
	}

public:
	// One FULL repaint's bytes. Invalidated first on purpose: a theme change moves
	// no text, so the update the differ would emit is the pen and nothing else -
	// correct, and a needlessly indirect thing to assert on. What comes back here
	// is the whole picture every time.
	[[nodiscard]] std::string repaint() {
		_loop->invalidate();
		_loop->render();
		return _tty.painted();
	}

	[[nodiscard]] std::uint32_t id() const noexcept { return _id; }
	[[nodiscard]] std::size_t parses() const noexcept {
		return _loop->theme_specs_parsed();
	}
	[[nodiscard]] event_loop& loop() noexcept { return *_loop; }

	// The terminal's OSC 10/11 answer, read as the startup query's would be.
	void answer_colors(std::string_view reply) {
		_loop->expect_terminal_colors();
		_tty.type(reply);
		(void)_loop->turn(0);
	}

	lesh::testing::fake_knowledge knowledge;

private:
	fake_tty _tty;
	fake_shell _shell;
	std::unique_ptr<event_loop> _loop;
	std::uint32_t _id = 0;
};

// The wire form of a palette slot, which is the only colour the default theme
// ever asks for (#215).
std::string slot(unsigned index) { return "38;5;" + std::to_string(index); }

} // namespace

TEST(UiLoopTheme, AVariableTakesOverThePenOnTheNextRepaint) {
	// The headline. `keyword` defaults to slot 5 (theme.h) and the user says
	// blue, which is slot 4 - and the next repaint is where it lands, with no
	// reload verb, because the read is live.
	themed_line line{"keyword"};
	const std::string before = line.repaint();
	EXPECT_NE(before.find(slot(5)), std::string::npos)
		<< "the default pen did not reach the wire: " << before;

	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "blue");
	const std::string after = line.repaint();
	EXPECT_NE(after.find(slot(4)), std::string::npos)
		<< "the override did not reach the wire: " << after;
	EXPECT_EQ(after.find(slot(5)), std::string::npos)
		<< "the default pen survived the override: " << after;
}

TEST(UiLoopTheme, TheNameIsDerivedFromTheInternedIdAndNothingIsCurated) {
	// The rule, on the two shapes that make it a rule rather than a list: a dot
	// becomes an underscore, and a name NOBODY hard-wired - a plugin's own
	// vocabulary, which theme.h has no row for - is themeable exactly like a
	// built-in one. A curated table of themeable names would have failed the
	// second half of this by construction.
	themed_line dotted{"command.unknown"};
	dotted.knowledge.set_variable("LESH_COLOR_COMMAND_UNKNOWN", "cyan");
	EXPECT_NE(dotted.repaint().find(slot(6)), std::string::npos);

	themed_line plugin{"rainbow.sparkle"};
	// Unthemed to begin with: theme.h has no row, so the span paints as ordinary
	// text and no colour parameter is emitted for it at all.
	EXPECT_EQ(plugin.repaint().find("38;"), std::string::npos)
		<< "an id the default table does not know arrived coloured";
	plugin.knowledge.set_variable("LESH_COLOR_RAINBOW_SPARKLE", "yellow");
	EXPECT_NE(plugin.repaint().find(slot(3)), std::string::npos)
		<< "a plugin's own style id was not themeable";
}

TEST(UiLoopTheme, ALiteralPenSurvivesEveryOverride) {
	// #310: a literal pen has no name, so no `LESH_COLOR_*` variable names it -
	// not even `LESH_COLOR_`, which is what its empty name would derive to - and
	// the variables that do exist recolour only their own ids.
	themed_line line{LESH_COLOR_INDEXED | 6, LESH_COLOR_DEFAULT, LESH_ATTR_BOLD};
	const std::string before = line.repaint();
	ASSERT_NE(before.find(slot(6)), std::string::npos) << "the literal pen did not reach the wire: " << before;

	line.knowledge.set_variable("LESH_COLOR_", "red");
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "red");
	const std::string after = line.repaint();
	EXPECT_NE(after.find(slot(6)), std::string::npos) << "a theme recoloured a literal pen: " << after;
	EXPECT_EQ(after.find(slot(1)), std::string::npos) << after;
	EXPECT_EQ(line.parses(), 0u) << "a literal pen's row read a variable";
}

TEST(UiLoopTheme, UnsettingRestoresTheDefaultPen) {
	// `unset LESH_COLOR_KEYWORD` is the documented way back, and the way back is
	// to the DEFAULT and not to nothing: slot 5 again, which is what a user who
	// tried a colour and changed their mind expects.
	themed_line line{"keyword"};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "blue");
	ASSERT_NE(line.repaint().find(slot(4)), std::string::npos);

	line.knowledge.unset_variable("LESH_COLOR_KEYWORD");
	const std::string restored = line.repaint();
	EXPECT_NE(restored.find(slot(5)), std::string::npos)
		<< "the default pen did not come back: " << restored;
	EXPECT_EQ(restored.find(slot(4)), std::string::npos) << restored;
}

TEST(UiLoopTheme, UnsettingANameWithNoDefaultRestoresTheOverDegradation) {
	// The case `style_table::unbind` exists for, and the one a "restore the
	// default pen" that only ever called `bind` would get wrong. A plugin's
	// `rainbow.sparkle` has no default pen; what it has is theme.h's degradation -
	// the id is unknown and `over` hands the caller's own pen straight back - and
	// an unset has to get all the way back to THAT, not to a black or a
	// terminal-default that would have been our invention.
	themed_line line{"rainbow.sparkle"};
	line.knowledge.set_variable("LESH_COLOR_RAINBOW_SPARKLE", "red");
	ASSERT_NE(line.repaint().find(slot(1)), std::string::npos);

	line.knowledge.unset_variable("LESH_COLOR_RAINBOW_SPARKLE");
	const std::string restored = line.repaint();
	EXPECT_EQ(restored.find("38;"), std::string::npos)
		<< "an unset plugin style kept a colour of its own: " << restored;
}

TEST(UiLoopTheme, AnInvalidSpecIsRefusedWholeAndSilentlyAndTheDefaultStands) {
	// `style_grammar` is strict on purpose (its header says why), so the WHOLE
	// spec is refused rather than the good half of it kept: `blue.blod` does not
	// leave the pen blue. The default stands, nothing is printed, and it stands
	// on every subsequent repaint too - the raw value is remembered, so the parse
	// happens once.
	//
	// AND IT IS PARSED ONCE. The raw value is remembered whether it parsed or not,
	// so a typo left in `~/.leshrc` costs one parse and then nothing - and this is
	// the only instrument that can see that. Neither the picture nor an allocation
	// count can: `parse_style` is `constexpr`, touches no heap, and re-assigning a
	// warm string does not either. Hence the counter on the loop.
	themed_line line{"keyword"};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "blue.blod");
	const std::size_t before = line.parses();
	for (int i = 0; i < 5; ++i) {
		const std::string painted = line.repaint();
		EXPECT_NE(painted.find(slot(5)), std::string::npos)
			<< "repaint " << i << " lost the default: " << painted;
		EXPECT_EQ(painted.find(slot(4)), std::string::npos)
			<< "repaint " << i << " kept the good half of a refused spec: " << painted;
	}
	EXPECT_EQ(line.parses(), before + 1) << "a refused spec was re-parsed every repaint";

	// And a spec that becomes valid is picked up: the refusal is remembered, not
	// latched. One more parse, for the one more change.
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "blue.bold");
	EXPECT_NE(line.repaint().find(slot(4)), std::string::npos);
	EXPECT_EQ(line.parses(), before + 2);
}

TEST(UiLoopTheme, AValueHeldConstantIsNotReParsedEither) {
	// The same rule on the ordinary path, which is the one that decides whether
	// "read live" is affordable: the variable is set once in `~/.leshrc` and then
	// never changes, and every repaint for the rest of the session is a lookup and
	// a `string_view` compare. `allocation_tests.cpp` pins that this costs no heap;
	// this pins that it does no work.
	themed_line line{"keyword"};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "blue");
	ASSERT_NE(line.repaint().find(slot(4)), std::string::npos);
	const std::size_t after_first = line.parses();

	for (int i = 0; i < 20; ++i)
		(void)line.repaint();
	EXPECT_EQ(line.parses(), after_first)
		<< "an unchanged value was re-parsed on every repaint";

	// An UNSET does no parsing at all either - there is nothing to parse, and the
	// default is a pen already held beside the derived name.
	line.knowledge.unset_variable("LESH_COLOR_KEYWORD");
	ASSERT_NE(line.repaint().find(slot(5)), std::string::npos);
	(void)line.repaint();
	EXPECT_EQ(line.parses(), after_first);
}

TEST(UiLoopTheme, AnEmptySpecIsNotInvalidAndPaintsPlainText) {
	// The distinction the overlay must not flatten. An UNSET variable restores the
	// default; an EMPTY one is the grammar's legal "no styling" (style_grammar.h),
	// which is the user's "uncolor this" - a bound row that paints ordinary text.
	// Reading empty as unset would have made that unsayable.
	themed_line line{"keyword"};
	ASSERT_NE(line.repaint().find(slot(5)), std::string::npos);

	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "");
	const std::string plain = line.repaint();
	EXPECT_EQ(plain.find("38;"), std::string::npos)
		<< "an empty spec painted a colour: " << plain;
	EXPECT_NE(plain.find("word"), std::string::npos) << "the text itself went missing";

	// Unset from there, and the default is back - which is what says the two are
	// different states rather than two spellings of one.
	line.knowledge.unset_variable("LESH_COLOR_KEYWORD");
	EXPECT_NE(line.repaint().find(slot(5)), std::string::npos);
}

TEST(UiLoopTheme, ATruecolorSpecBindsAtFullPrecision) {
	// #97's other half, and #215's note that a CONFIGURED theme may still author
	// an exact colour where a default may not. The overlay does not quantize and
	// does not resolve: it binds what the grammar parsed, and the blitter decides
	// what the terminal gets - which at a truecolor terminal is the triple, byte
	// for byte.
	themed_line line{"keyword", /*truecolor=*/true};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "#89dceb");
	const std::string painted = line.repaint();
	EXPECT_NE(painted.find("38;2;137;220;235"), std::string::npos)
		<< "the truecolor spec did not survive to the wire: " << painted;
}

TEST(UiLoopTheme, ALoopWithNoKnowledgeAttachedPaintsTheDefaultsAndAsksNothing) {
	// The null case, which is every test that drives a bare loop and every
	// embedder that has no shell. `attach_shell`'s fourth argument is defaulted, so
	// nothing that predates #216 changed - and the theme is exactly what #215
	// shipped.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	registry& reg = context_of(loop.editor()).actions();
	std::uint32_t id = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "keyword", &id), LESH_OK);
	loop.attach_registry(reg);
	fake_shell shell;
	loop.attach_shell(shell);
	loop.enter_read();

	state& s = loop.editor();
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                 std::string("word"));
	s.cursor = s.buffer.end_position();
	lesh::tl::vector<decoration_span> spans{decoration_span{0, 4, id}};
	lesh::tl::vector<virtual_text> texts;
	s.marks.apply("test", spans, texts);
	s.gen.bump();

	loop.render();
	EXPECT_NE(tty.painted().find(slot(5)), std::string::npos);
	EXPECT_EQ(loop.shell_knowledge_read(), nullptr);
}

// ===========================================================================
// The completion menu wears the file palette (#229)
// ===========================================================================
//
// The seam under test is `render()`'s per-paint resolve: `LS_COLORS` off the
// SHELL's variables through `shell_knowledge` - never `getenv` - into #228's
// cached palette, handed to the layout for exactly one paint. The menu is
// poked into the state directly, `themed_line`-style: what a completer fills
// it with is `UiComplete*`'s business, and what a filled menu PAINTS is this
// one's.

namespace {

// A loop with a knowledge and a menu already open: `word` selected (the bar),
// a directory and an ordinary FILE unselected (the two file-shaped rows), and
// a `word` candidate whose NAME is file-shaped (`beta.txt`) - the
// discriminator for the hard rule that a genuine non-file candidate never
// wears the file palette, however file-like its name looks.
class menued_line {
public:
	menued_line() {
		_loop = std::make_unique<event_loop>(_tty.fds(), pipe_options());
		_loop->attach_shell(_shell, nullptr, nullptr, &knowledge);
		_loop->enter_read();

		state& s = _loop->editor();
		s.pager.candidates.push_back(pager_candidate{"word", pager_kind::word});
		s.pager.candidates.push_back(pager_candidate{"adir", pager_kind::directory});
		s.pager.candidates.push_back(pager_candidate{"beta.txt", pager_kind::word});
		s.pager.candidates.push_back(pager_candidate{"afile.tar", pager_kind::file});
		s.pager.open = true;
		s.gen.bump();
	}

	[[nodiscard]] std::string repaint() {
		_loop->invalidate();
		_loop->render();
		return _tty.painted();
	}

	lesh::testing::fake_knowledge knowledge;

private:
	fake_tty _tty;
	fake_shell _shell;
	std::unique_ptr<event_loop> _loop;
};

} // namespace

TEST(UiLoopFilePalette, ACraftedLsColorsColoursTheFileRowsAndOnlyThose) {
	menued_line line;
	line.knowledge.set_variable("LS_COLORS", "di=38;5;123:*.txt=38;5;99:*.tar=38;5;101");
	const std::string painted = line.repaint();
	// The pen change lands immediately before the name it colours, which is the
	// blitter's one way of saying whose colour it is.
	EXPECT_NE(painted.find("38;5;123madir"), std::string::npos)
		<< "the directory did not wear the crafted `di`: " << painted;
	EXPECT_NE(painted.find("38;5;101mafile.tar"), std::string::npos)
		<< "an ordinary file did not wear its extension entry: " << painted;
	EXPECT_EQ(painted.find("38;5;99"), std::string::npos)
		<< "a word candidate wore the file palette because its NAME looked like a file: "
		<< painted;
}

TEST(UiLoopFilePalette, UnsetVariablesWearTheGatedIndexDefaults) {
	// #229's acceptance row: no LS_COLORS, no LSCOLORS, a COLORTERM the gate
	// believes - and the directory wears the built-in `di`, `01;34`, which the
	// blitter spells bold plus slot 4. INDEX 4, never an RGB blue: the defaults
	// name slots in the user's own palette (#181, #224).
	menued_line line;
	line.knowledge.set_variable("COLORTERM", "truecolor");
	const std::string painted = line.repaint();
	EXPECT_NE(painted.find("38;5;4madir"), std::string::npos)
		<< "the default `di` did not reach the wire: " << painted;
}

TEST(UiLoopFilePalette, AGateThatRefusesPaintsThePlainMenuLsWouldPrint) {
	// Nothing set at all - no LS_COLORS, no LSCOLORS, no TERM, no COLORTERM on
	// the SHELL's side. `ls` on these inputs prints plain, and the menu matches
	// it rather than inventing colour the gate refused.
	menued_line line;
	const std::string painted = line.repaint();
	EXPECT_EQ(painted.find("38;"), std::string::npos)
		<< "a refused gate still coloured the menu: " << painted;
	EXPECT_NE(painted.find("adir"), std::string::npos) << "the menu itself went missing";
}

// ===========================================================================
// Running (#134's sequencing; ONE call since #201)
// ===========================================================================

namespace {

std::thread::id g_action_thread{};

int32_t stopping_action(lesh_editor*, const lesh_invocation*, void* self) {
	g_action_thread = std::this_thread::get_id();
	static_cast<event_loop*>(self)->request_stop();
	return LESH_OK;
}

} // namespace

TEST(UiLoopRun, RunTurnsOnTheCallingThreadUntilRequestStop) {
	// WHAT REPLACED `start()`/`stop()`/`running()`. There is no loop thread and
	// nothing to join: `run()` turns on the caller's thread - which in a real
	// session is main - and leaves when `request_stop` has been set, which is what
	// Ctrl-D, an `exit` and a hangup all do. The action below stands in for all
	// three, and records the thread it ran on to say which one that is.
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};

	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_stop", &stopping_action, &loop),
	          LESH_OK);
	keymap* map = context.keymaps().find(keymap_registry::emacs);
	ASSERT_NE(map, nullptr);
	std::string encoded;
	ASSERT_TRUE(parse_key_notation("<C-a>", encoded));
	map->bind(encoded, "ask_stop");

	g_action_thread = std::thread::id{};
	// In the pipe before the first poll, so `run` reads it on its first turn
	// rather than blocking for a key that would never come.
	tty.type("\x01");
	loop.run();

	EXPECT_EQ(g_action_thread, std::this_thread::get_id());
	// `run` left the read on its way out, which is what every exit path owes the
	// terminal - and the prompt it painted before the first poll is proof it got
	// as far as a turn at all.
	// The prompt's trailing space is an ESC[K and a move rather than a byte, so
	// what is asserted is the character the prompt starts with.
	EXPECT_NE(tty.painted().find('>'), std::string::npos);
}

// ===========================================================================
// The terminal (tty.h)
// ===========================================================================

namespace {

// A real pty pair. Only the tests that are ABOUT termios open one; everything
// else runs on pipes, and nothing anywhere touches the process's own terminal.
class pty_pair {
	// `enter_raw` ignores both, as a shell with a terminal does.
	lesh::testing::saved_disposition _ttin{SIGTTIN};
	lesh::testing::saved_disposition _ttou{SIGTTOU};

public:
	pty_pair() {
		if (::openpty(&_master, &_slave, nullptr, nullptr, nullptr) != 0) {
			_master = -1;
			_slave = -1;
			return;
		}
		::fcntl(_master, F_SETFL, O_NONBLOCK);
		::fcntl(_master, F_SETFD, FD_CLOEXEC); // no child keeps the pty open (#443)
	}
	~pty_pair() {
		// Drain the master before closing the slave. Closing a terminal
		// descriptor with output still queued waits for it to go out, and that
		// wait was 600 ms per test until this loop was here.
		drain();
		if (_slave >= 0)
			::close(_slave);
		if (_master >= 0)
			::close(_master);
	}

	// Everything the slave side has written since the last call.
	std::string drain() const {
		std::string all;
		char chunk[512];
		for (;;) {
			const ssize_t n = ::read(_master, chunk, sizeof(chunk));
			if (n <= 0)
				break;
			all.append(chunk, static_cast<std::size_t>(n));
		}
		return all;
	}

	pty_pair(const pty_pair&) = delete;
	pty_pair& operator=(const pty_pair&) = delete;

	[[nodiscard]] bool ok() const { return _master >= 0 && _slave >= 0; }
	[[nodiscard]] int slave() const { return _slave; }
	[[nodiscard]] int master() const { return _master; }
	void close_master() {
		::close(_master);
		_master = -1;
	}

private:
	int _master = -1;
	int _slave = -1;
};

} // namespace

TEST(UiLoopTerminal, AZeroWinsizeFallsBackToEightyByTwentyFour) {
	// #128's trap 12: a zero in either axis is "no answer", not a zero-sized
	// screen, and a layout at zero columns is not a picture.
	pty_pair pty;
	ASSERT_TRUE(pty.ok());

	struct winsize zero{};
	ASSERT_EQ(::ioctl(pty.slave(), TIOCSWINSZ, &zero), 0);
	EXPECT_EQ(query_terminal_size(pty.slave()), kFallbackTerminalSize);

	struct winsize real{};
	real.ws_col = 120;
	real.ws_row = 40;
	ASSERT_EQ(::ioctl(pty.slave(), TIOCSWINSZ, &real), 0);
	EXPECT_EQ(query_terminal_size(pty.slave()), (terminal_size{120, 40}));

	// A pipe and a closed descriptor answer the same way rather than failing.
	EXPECT_EQ(query_terminal_size(-1), kFallbackTerminalSize);
}

TEST(UiLoopTerminal, RawModeIsEnteredAndRestoredWithoutEchoInBetween) {
	pty_pair pty;
	ASSERT_TRUE(pty.ok());

	struct termios before{};
	ASSERT_EQ(::tcgetattr(pty.slave(), &before), 0);

	{
		terminal tty{pty.slave()};
		ASSERT_TRUE(tty.is_terminal());
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_TRUE(tty.raw());

		struct termios during{};
		ASSERT_EQ(::tcgetattr(pty.slave(), &during), 0);
		EXPECT_EQ(during.c_lflag & ICANON, 0u);
		EXPECT_EQ(during.c_lflag & ECHO, 0u);
		// ISIG STAYS ON: Ctrl-C must reach us as SIGINT so #98's `cancel-line`
		// runs off a signal event.
		EXPECT_NE(during.c_lflag & ISIG, 0u);
		EXPECT_EQ(during.c_lflag & NOFLSH, before.c_lflag & NOFLSH);
		// And Ctrl-Z and Ctrl-\\ as keys (#483).
		EXPECT_EQ(during.c_cc[VINTR], before.c_cc[VINTR]);
		EXPECT_EQ(during.c_cc[VSUSP], static_cast<cc_t>(_POSIX_VDISABLE));
		EXPECT_EQ(during.c_cc[VQUIT], static_cast<cc_t>(_POSIX_VDISABLE));
	}

	// The destructor restored: the failure this guards against is an early
	// return leaving a terminal nobody can type into.
	struct termios after{};
	ASSERT_EQ(::tcgetattr(pty.slave(), &after), 0);
	EXPECT_NE(after.c_lflag & ICANON, 0u);
	EXPECT_NE(after.c_lflag & ECHO, 0u);
	EXPECT_EQ(after.c_lflag & ICANON, before.c_lflag & ICANON);
	EXPECT_EQ(after.c_cc[VSUSP], before.c_cc[VSUSP]);
	EXPECT_EQ(after.c_cc[VQUIT], before.c_cc[VQUIT]);
}

TEST(UiLoopTerminal, EnteringRawKeepsWhateverAChildLeftBehind) {
	// fish's `term_copy_modes`: a `stty` change a user made in one command is
	// still there for the next one; only the bits the editor needs are forced.
	pty_pair pty;
	ASSERT_TRUE(pty.ok());

	struct termios child_left{};
	ASSERT_EQ(::tcgetattr(pty.slave(), &child_left), 0);
	child_left.c_cc[VERASE] = 0x08;  // the child chose backspace-as-BS
	ASSERT_EQ(::tcsetattr(pty.slave(), TCSANOW, &child_left), 0);

	terminal tty{pty.slave()};
	ASSERT_TRUE(tty.enter_raw());

	struct termios during{};
	ASSERT_EQ(::tcgetattr(pty.slave(), &during), 0);
	EXPECT_EQ(during.c_cc[VERASE], 0x08);
}

TEST(UiLoopTerminal, AReadOfTheRawTerminalNeverWaitsForAKey) {
	// #443: a Ctrl-C throws the queued input away, so a poll that said "readable"
	// promises no byte. The read after it must come back, and a turn that finds
	// nothing must not take that for a hangup, which the closed master still is.
	pty_pair pty;
	ASSERT_TRUE(pty.ok());
	event_loop loop{loop_fds{pty.slave(), pty.slave()}, loop_options{}};
	ASSERT_TRUE(loop.tty().enter_raw());
	struct termios during{};
	ASSERT_EQ(::tcgetattr(pty.slave(), &during), 0);
	ASSERT_EQ(during.c_cc[VMIN], 0);  // or the read below would wait for good

	ASSERT_EQ(::write(pty.master(), "x", 1), 1);
	struct pollfd one{pty.slave(), POLLIN, 0};
	ASSERT_EQ(::poll(&one, 1, 5000), 1);
	ASSERT_EQ(::tcflush(pty.slave(), TCIFLUSH), 0);
	char key = 0;
	EXPECT_EQ(::read(pty.slave(), &key, 1), 0);
	(void)loop.turn(0);
	EXPECT_FALSE(loop.exiting());

	pty.close_master();
	(void)loop.turn(1000);
	EXPECT_TRUE(loop.exiting());
}

TEST(UiLoopTerminal, BracketedPasteIsTurnedOnWithRawAndOffWithCooked) {
	pty_pair pty;
	ASSERT_TRUE(pty.ok());

	terminal tty{pty.slave()};
	ASSERT_TRUE(tty.enter_raw());
	EXPECT_NE(pty.drain().find(kBracketedPasteOn), std::string::npos);

	ASSERT_TRUE(tty.leave_raw());
	EXPECT_NE(pty.drain().find(kBracketedPasteOff), std::string::npos);
}

#if defined(__APPLE__)
TEST(UiLoopTerminal, LineEditingComesBackOnlyOverAQueueThatCannotWrap) {
	// #500: with 1,024 bytes since the queue was last empty macOS spoils it, and
	// one write can bring it there between the shell's look and its switch.
	for (const auto& [behind, editing] : {std::pair{0, true}, {100, true}, {300, false}}) {
		SCOPED_TRACE(behind);
		pty_pair pty;
		ASSERT_TRUE(pty.ok());
		terminal tty{pty.slave()};
		ASSERT_TRUE(tty.enter_raw());
		const std::string typed(static_cast<std::size_t>(behind) + 1, 'x');
		ASSERT_EQ(::write(pty.master(), typed.data(), typed.size()), static_cast<ssize_t>(typed.size()));
		char key = 0;
		ASSERT_EQ(::read(pty.slave(), &key, 1), 1);
		tty.note_read(1);
		ASSERT_TRUE(tty.leave_raw(true));
		EXPECT_EQ(tty.line_editing_withheld(), !editing);
		struct termios now{};
		ASSERT_EQ(::tcgetattr(pty.slave(), &now), 0);
		EXPECT_EQ((now.c_lflag & ICANON) != 0, editing);
	}
}
#endif

TEST(UiLoopTerminal, SetForegroundPgrpOnSomethingThatIsNotATtyAnswersNoTty) {
	// fish #6573's case: job control without a controlling terminal. Not a
	// failure - the editor runs, it just has nobody to hand to.
	int fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(fds), 0);
	EXPECT_EQ(set_foreground_pgrp(fds[0], ::getpgrp()), tty_transfer::no_tty);
	EXPECT_EQ(set_foreground_pgrp(-1, ::getpgrp()), tty_transfer::no_tty);
	EXPECT_FALSE(owns_terminal(fds[0]));
	::close(fds[0]);
	::close(fds[1]);
}

TEST(UiLoopTerminal, TheExitRestoreDoesNothingWhenTheTerminalIsNotOurs) {
	// fish `restore_term_mode`: restore only `if (getpgrp() == tcgetpgrp(...))`.
	// Without the check we steal the terminal from whoever has it (#7060).
	pty_pair pty;
	ASSERT_TRUE(pty.ok());

	disarm_exit_restore();
	EXPECT_FALSE(exit_restore_armed());

	{
		terminal tty{pty.slave()};
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_TRUE(exit_restore_armed());

		// This pty is not our controlling terminal, so `tcgetpgrp` on it does not
		// answer our process group and the restore declines - which is precisely
		// the guard, exercised.
		struct termios during{};
		ASSERT_EQ(::tcgetattr(pty.slave(), &during), 0);
		restore_terminal_for_exit();
		struct termios after{};
		ASSERT_EQ(::tcgetattr(pty.slave(), &after), 0);
		EXPECT_EQ(during.c_lflag, after.c_lflag);
	}
	disarm_exit_restore();
	EXPECT_FALSE(exit_restore_armed());
}

// ===========================================================================
// The fork-child discipline (substrate/fork_guard.h, substrate/log.h)
// ===========================================================================

TEST(UiLoopForkGuard, TheGuardCountsAllocationsBetweenForkAndExec) {
	lesh::install_fork_child_detection();
	// The parent is not a forked child, and the flag is consulted only by debug
	// assertions - never by the signal handler, which compares getpid().
	EXPECT_FALSE(lesh::is_forked_child());

	lesh::fork_child_guard guard;
	EXPECT_EQ(guard.allocations_since_entry(), 0u);
#ifdef LESH_ENABLE_ASSERTS
	// One arena allocation is visible to the guard, which is what makes the
	// assertion in its destructor mean something rather than always passing.
	lesh::tl::buffer_pool arena{256};
	char* scratch_bytes = nullptr;
	(void)arena.allocate(16, scratch_bytes);
	EXPECT_GT(guard.allocations_since_entry(), 0u);
#endif
	// Released before the (notional) execve, so the destructor stops checking.
	guard.exec_reached();
}

TEST(UiLoopForkGuard, LogSafeFormatsWithoutAllocatingOrCallingVsnprintf) {
	const lesh::testing::temp_path scratch;
	const std::string path = scratch.file("log");

	log::settings settings;
	settings.enabled = ~0ull >> 9;
	settings.log_path = path;
	settings.log_path_explicit = true;
	log::options with;
	with.interactive = false;
	ASSERT_TRUE(log::configure(settings, with));

	LESH_LOG_SAFE("exec failed: ", "no such file", " errno=", 2);
	LESH_LOG_SAFE("negative=", -9223372036854775807LL - 1);

	log::shutdown();

	std::ifstream file{path};
	std::stringstream all;
	all << file.rdbuf();
	const std::string text = all.str();
	EXPECT_NE(text.find("exec failed: no such file errno=2"), std::string::npos);
	EXPECT_NE(text.find("negative=-9223372036854775808"), std::string::npos);
}

// ===========================================================================
// Replay: a recorded byte log through the identical path (N-3, #128's test
// contract)
// ===========================================================================

namespace {

// A recorded session's bytes: typing, an arrow key, a multibyte character, a
// bracketed paste, and a backspace. What a byte log off a real terminal looks
// like, written down rather than captured, so the fixture cannot drift.
constexpr std::string_view kRecordedByteLog =
	"echo \xC3\xA9\x1b[D\x1b[C\x7f"
	"\x1b[200~ | wc -l\x1b[201~"
	"x";

// Feeds `bytes` through a loop in chunks of `chunk` and answers the state it
// produced. The loop is the one under test, over a pipe - the identical path a
// real terminal takes, which is the whole point of the core being a function
// over descriptors.
state replay_through_the_loop(std::string_view bytes, std::size_t chunk) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	loop.enter_read();

	for (std::size_t at = 0; at < bytes.size(); at += chunk) {
		tty.type(bytes.substr(at, chunk));
		loop.turn(50);
	}
	// One more turn past the escape timeout, so a trailing ambiguous ESC
	// resolves the way it would after a pause at a real keyboard.
	std::this_thread::sleep_for(default_escape_timeout + std::chrono::milliseconds{10});
	loop.turn(0);
	return loop.editor();
}

} // namespace

TEST(UiLoopReplay, ARecordedByteLogReproducesTheSameStateAtEveryReadBoundary) {
	// N-3's property, asked of the LOOP rather than of the editor: the same
	// bytes produce an EQUAL state - equal by the operator `state` carries over
	// every field, which exists for exactly this - no matter how the kernel
	// happened to split them across reads.
	//
	// The read boundary is the variable because it is the one the loop
	// introduces. #111's decoder holds partial prefixes and #129's turn feeds
	// them; a bug in either shows up as a codepoint split across two reads
	// becoming two characters, or a paste marker split across two reads becoming
	// literal text.
	const state whole = replay_through_the_loop(kRecordedByteLog, kRecordedByteLog.size());
	// Left, Right, then DEL: the backspace lands on the multibyte cluster and
	// takes it whole - F-3's invariant, visible here as one deletion rather than
	// a stranded continuation byte.
	EXPECT_EQ(std::string{whole.buffer.text()}, "echo  | wc -lx");

	for (std::size_t chunk : {1u, 2u, 3u, 5u, 8u, 13u}) {
		const state again = replay_through_the_loop(kRecordedByteLog, chunk);
		EXPECT_TRUE(again == whole) << "read boundary every " << chunk << " bytes";
	}
}

TEST(UiLoopReplay, TheEventCategoryRecordsWhatTheLoopDrained) {
	// #120's structured sink is the replay file, and #129 owes it every input
	// the loop drained. The writer is `log_event` at the entrance of `step`, so
	// what this asserts is that the loop's topics all deliver THROUGH that
	// entrance rather than around it.
	const lesh::testing::temp_path scratch;
	const std::string replay = scratch.file("replay.jsonl");

	log::settings settings;
	settings.enabled = ~0ull >> 9;
	settings.log_path = scratch.file("log");
	settings.log_path_explicit = true;
	settings.replay_path = replay;
	log::options with;
	with.interactive = false;
	ASSERT_TRUE(log::configure(settings, with));

	{
		fake_tty tty;
		event_loop loop{tty.fds(), pipe_options()};
		loop.enter_read();
		tty.type("ab");
		loop.turn(50);
		loop.signals().deliver(SIGWINCH);
		loop.turn(50);
		loop.signals().deliver(SIGINT);
		loop.turn(50);
	}
	log::shutdown();

	std::ifstream file{replay};
	std::stringstream all;
	all << file.rdbuf();
	const std::string text = all.str();

	EXPECT_NE(text.find("\"kind\":\"key\""), std::string::npos);
	EXPECT_NE(text.find("\"kind\":\"resize\""), std::string::npos);
	EXPECT_NE(text.find("\"kind\":\"signal\""), std::string::npos);
}

TEST(UiLoopTerminal, FatalRestoreHandlersAreInstalledOnlyOverTheDefault) {
	// #98 decision 5's last exit path. The rule that matters is the one about
	// NOT installing: ASan owns SIGSEGV and SIGBUS under the sanitized gate, and
	// its report is worth more than a restored terminal after a segfault.
	lesh::testing::saved_disposition segv{SIGSEGV};
	lesh::testing::saved_disposition bus{SIGBUS};
	lesh::testing::saved_disposition ill{SIGILL};
	lesh::testing::saved_disposition fpe{SIGFPE};
	lesh::testing::saved_disposition abrt{SIGABRT};

	ill.default_action();
	fpe.default_action();
	abrt.default_action();
	// Somebody else's handler, which must survive untouched.
	segv.ignore();

	const int installed = install_fatal_restore_handlers();
	EXPECT_GE(installed, 3) << "SIGILL, SIGFPE and SIGABRT were at the default";

	struct sigaction current{};
	ASSERT_EQ(::sigaction(SIGSEGV, nullptr, &current), 0);
	EXPECT_EQ(current.sa_handler, SIG_IGN) << "a handler somebody else owns is left alone";

	// LESH_ASSERT dies through abort(), which is why SIGABRT is on the list at
	// all: it IS #98's "assert-and-die path".
	ASSERT_EQ(::sigaction(SIGABRT, nullptr, &current), 0);
	EXPECT_NE(current.sa_handler, SIG_DFL);
	EXPECT_NE(current.sa_handler, SIG_IGN);

	// Installed twice, nothing is at SIG_DFL any more, so nothing is taken.
	EXPECT_EQ(install_fatal_restore_handlers(), 0);
}

// #500: read a byte at a time, and still one edit and one repaint for what is
// there - text, a character's bytes, the sequence of a key that only edits -
// up to the key that may start something, behind which nothing is read.
TEST(UiLoop, WhatIsTypedUpToAnAcceptIsOneTurnAndOneRepaint) {
	fake_tty tty;
	fake_shell shell;
	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_shell(shell);
	loop.enter_read();
	editing_context& context = context_of(loop.editor());
	ASSERT_EQ(lesh_action_register(&context.actions(), "ask_accept", &accepting_action, nullptr),
	          LESH_OK);
	std::string encoded;
	ASSERT_TRUE(parse_key_notation("<C-a>", encoded));
	context.keymaps().find(keymap_registry::emacs)->bind(encoded, "ask_accept");
	const std::string text = std::string(4096, 'x') + "\xc3\xa9";
	tty.type(text + "\x1b[D\x1b[C");
	const turn_result held = loop.turn(50);
	EXPECT_EQ(held.events, 4099u);
	EXPECT_TRUE(held.rendered);
	EXPECT_EQ(buffer_of(loop), text);
	EXPECT_TRUE(loop.turn(0).timed_out);
	tty.type("y\x01next\x01");
	(void)loop.turn(50);
	EXPECT_EQ(shell.executed, text + "y");
	EXPECT_EQ(buffer_of(loop), "");
	(void)loop.turn(50);
	EXPECT_EQ(shell.executed, "next");
}

// ===========================================================================
// The watch topic (#195) - §8's fd-readable hook, and the loop's sixth topic
// ===========================================================================
//
// THE LOOP KNOWS NOTHING ABOUT WHAT IS ON THE OTHER END, which is why these
// tests use a plain pipe. The one shipped user is the history's directory watch
// (inotify on Linux, a kqueue on macOS) and its own tests are in
// `ui_history_stale_tests.cpp`; what is being tested HERE is the contract the
// loop holds up: poll the fd, run the hook on the loop thread when it is
// readable, run it never otherwise, and count the turn as a drained topic.

namespace {

struct watch_probe {
	int fd = -1;
	std::size_t runs = 0;

	// Consumes what made the fd readable, which is the topic's rule: a hook that
	// leaves its descriptor readable turns the poll into a spin.
	static void on_readable(void* userdata) {
		auto* self = static_cast<watch_probe*>(userdata);
		++self->runs;
		char drained[64];
		while (::read(self->fd, drained, sizeof(drained)) > 0) {
		}
	}
};

} // namespace

TEST(UiLoopWatch, AReadableWatchFdRunsTheHookOnTheLoopThread) {
	fake_tty tty;
	int pipe_fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(pipe_fds), 0);
	ASSERT_EQ(::fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK), 0);

	watch_probe probe;
	probe.fd = pipe_fds[0];

	event_loop loop{tty.fds(), pipe_options()};
	EXPECT_TRUE(loop.attach_watch(pipe_fds[0], &watch_probe::on_readable, &probe));
	EXPECT_EQ(loop.watch_fd(&probe), pipe_fds[0]);
	EXPECT_EQ(loop.watch_count(), 1u);
	loop.enter_read();

	// Nothing on the pipe: the topic exists and stays quiet.
	const turn_result quiet = loop.turn(0);
	EXPECT_EQ(probe.runs, 0u);
	EXPECT_EQ(loop.watch_drains(), 0u);
	EXPECT_EQ(quiet.topics_drained, 0u);

	ASSERT_EQ(::write(pipe_fds[1], "x", 1), 1);
	ASSERT_TRUE(turn_until(loop, [&] { return probe.runs > 0; }));
	EXPECT_EQ(loop.watch_drains(), 1u);

	// AND THE HOOK CONSUMED IT, so the next turn is quiet again. Without that
	// the loop would spin at 100% on a level-triggered descriptor - the failure
	// mode this topic's contract is entirely about.
	const std::size_t after = probe.runs;
	loop.turn(0);
	EXPECT_EQ(probe.runs, after);

	loop.detach_watch(&probe);
	EXPECT_EQ(loop.watch_fd(&probe), -1);
	EXPECT_EQ(loop.watch_count(), 0u);
	::close(pipe_fds[0]);
	::close(pipe_fds[1]);
}

TEST(UiLoopWatch, ADetachedWatchIsNeverPolled) {
	// The loop must not hold on to a descriptor it was told to forget: a history
	// destroyed before the session would otherwise leave the loop polling a
	// closed fd, which `poll` reports as POLLNVAL forever.
	fake_tty tty;
	int pipe_fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(pipe_fds), 0);

	watch_probe probe;
	probe.fd = pipe_fds[0];

	event_loop loop{tty.fds(), pipe_options()};
	loop.attach_watch(pipe_fds[0], &watch_probe::on_readable, &probe);
	loop.detach_watch(&probe);
	loop.enter_read();

	ASSERT_EQ(::write(pipe_fds[1], "x", 1), 1);
	for (int i = 0; i < 5; ++i)
		loop.turn(0);
	EXPECT_EQ(probe.runs, 0u);
	EXPECT_EQ(loop.watch_drains(), 0u);

	::close(pipe_fds[0]);
	::close(pipe_fds[1]);
}

TEST(UiLoopWatch, AnFdWithNoHookIsNotATopic) {
	// Both or neither (`attach_watch`): a descriptor with nothing to consume it
	// is the spin above with no way out, so the attachment refuses rather than
	// half-arming.
	fake_tty tty;
	int pipe_fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(pipe_fds), 0);

	event_loop loop{tty.fds(), pipe_options()};
	EXPECT_FALSE(loop.attach_watch(pipe_fds[0], nullptr, nullptr));
	EXPECT_EQ(loop.watch_fd(nullptr), -1);

	EXPECT_FALSE(loop.attach_watch(-1, &watch_probe::on_readable, nullptr));
	EXPECT_EQ(loop.watch_fd(nullptr), -1);
	EXPECT_EQ(loop.watch_count(), 0u);

	::close(pipe_fds[0]);
	::close(pipe_fds[1]);
}

// --- the topic as a list of consumers (#247) ---------------------------------
//
// The history's directory watch was the topic's only descriptor until the git
// prompt cache and the completion caches queued behind it. Each consumer owns its
// own `file_watch` - a drain says what kind of thing changed and never which
// entry, so one shared kernel instance could not say WHOSE change it was - and
// the topic holds one registration per consumer, keyed by the consumer's own
// address.

namespace {

struct watch_pipe {
	int fds[2] = {-1, -1};
	watch_probe probe;

	watch_pipe() {
		EXPECT_EQ(::pipe(fds), 0);
		EXPECT_EQ(::fcntl(fds[0], F_SETFL, O_NONBLOCK), 0);
		probe.fd = fds[0];
	}
	~watch_pipe() {
		::close(fds[0]);
		::close(fds[1]);
	}
	watch_pipe(const watch_pipe&) = delete;
	watch_pipe& operator=(const watch_pipe&) = delete;

	void ring() const { EXPECT_EQ(::write(fds[1], "x", 1), 1); }
};

} // namespace

TEST(UiLoopWatch, EachConsumerIsDrainedOnlyForItsOwnDescriptor) {
	fake_tty tty;
	watch_pipe history, git, completion;

	event_loop loop{tty.fds(), pipe_options()};
	ASSERT_TRUE(loop.attach_watch(history.fds[0], &watch_probe::on_readable, &history.probe));
	ASSERT_TRUE(loop.attach_watch(git.fds[0], &watch_probe::on_readable, &git.probe));
	ASSERT_TRUE(
		loop.attach_watch(completion.fds[0], &watch_probe::on_readable, &completion.probe));
	EXPECT_EQ(loop.watch_count(), 3u);
	loop.enter_read();

	git.ring();
	ASSERT_TRUE(turn_until(loop, [&] { return git.probe.runs > 0; }));
	EXPECT_EQ(git.probe.runs, 1u);
	EXPECT_EQ(history.probe.runs, 0u);
	EXPECT_EQ(completion.probe.runs, 0u);

	// Two at once: both hooks, in one turn, once each.
	history.ring();
	completion.ring();
	ASSERT_TRUE(turn_until(loop, [&] {
		return history.probe.runs > 0 && completion.probe.runs > 0;
	}));
	EXPECT_EQ(history.probe.runs, 1u);
	EXPECT_EQ(completion.probe.runs, 1u);
	EXPECT_EQ(git.probe.runs, 1u);
	EXPECT_EQ(loop.watch_drains(), 3u);

	loop.detach_watch(&history.probe);
	loop.detach_watch(&git.probe);
	loop.detach_watch(&completion.probe);
}

TEST(UiLoopWatch, AttachingAgainRetargetsTheConsumersOwnSlot) {
	// A consumer that re-opens its `file_watch` - the git cache on `cd` into a
	// different repository - may be handed a different descriptor. Attaching with
	// the same consumer replaces its registration; it never takes a second slot,
	// and the old descriptor is never polled again.
	fake_tty tty;
	watch_pipe before, after;

	event_loop loop{tty.fds(), pipe_options()};
	ASSERT_TRUE(loop.attach_watch(before.fds[0], &watch_probe::on_readable, &before.probe));
	// The same consumer identity, a new descriptor. The probe whose `fd` the hook
	// drains is `after`'s, so the consumer key is `before.probe`'s address but
	// the hook reads `after`'s pipe through a second probe pointing at it.
	before.probe.fd = after.fds[0];
	ASSERT_TRUE(loop.attach_watch(after.fds[0], &watch_probe::on_readable, &before.probe));
	EXPECT_EQ(loop.watch_count(), 1u);
	EXPECT_EQ(loop.watch_fd(&before.probe), after.fds[0]);
	loop.enter_read();

	before.ring();
	for (int i = 0; i < 5; ++i)
		loop.turn(0);
	EXPECT_EQ(before.probe.runs, 0u) << "the old descriptor was still polled";

	after.ring();
	ASSERT_TRUE(turn_until(loop, [&] { return before.probe.runs > 0; }));
	loop.detach_watch(&before.probe);
}

TEST(UiLoopWatch, AFullTopicRefusesAndKeepsEveryoneItHas) {
	fake_tty tty;
	std::array<watch_pipe, event_loop::kMaxWatches + 1> pipes;

	event_loop loop{tty.fds(), pipe_options()};
	for (std::size_t i = 0; i < event_loop::kMaxWatches; ++i)
		ASSERT_TRUE(
			loop.attach_watch(pipes[i].fds[0], &watch_probe::on_readable, &pipes[i].probe));
	watch_pipe& extra = pipes[event_loop::kMaxWatches];
	EXPECT_FALSE(loop.attach_watch(extra.fds[0], &watch_probe::on_readable, &extra.probe));
	EXPECT_EQ(loop.watch_count(), event_loop::kMaxWatches);
	EXPECT_EQ(loop.watch_fd(&extra.probe), -1);

	// And a freed slot is reused.
	loop.detach_watch(&pipes[1].probe);
	EXPECT_TRUE(loop.attach_watch(extra.fds[0], &watch_probe::on_readable, &extra.probe));
	loop.enter_read();
	extra.ring();
	ASSERT_TRUE(turn_until(loop, [&] { return extra.probe.runs > 0; }));
	EXPECT_EQ(pipes[1].probe.runs, 0u);

	for (watch_pipe& one : pipes)
		loop.detach_watch(&one.probe);
	EXPECT_EQ(loop.watch_count(), 0u);
}

namespace {

// A consumer whose hook detaches ANOTHER consumer - the teardown order a session
// cannot promise, since hooks run in slot order and either may go first.
struct detaching_probe {
	watch_probe own;
	event_loop* loop = nullptr;
	const void* victim = nullptr;

	static void on_readable(void* userdata) {
		auto* self = static_cast<detaching_probe*>(userdata);
		watch_probe::on_readable(&self->own);
		self->loop->detach_watch(self->victim);
	}
};

} // namespace

TEST(UiLoopWatch, AHookThatDetachesALaterConsumerStopsItsDrainInTheSameTurn) {
	fake_tty tty;
	watch_pipe first, second;

	event_loop loop{tty.fds(), pipe_options()};
	detaching_probe killer;
	killer.own.fd = first.fds[0];
	killer.loop = &loop;
	killer.victim = &second.probe;
	ASSERT_TRUE(loop.attach_watch(first.fds[0], &detaching_probe::on_readable, &killer));
	ASSERT_TRUE(loop.attach_watch(second.fds[0], &watch_probe::on_readable, &second.probe));
	loop.enter_read();

	// Both readable before the turn, so one poll reports both.
	first.ring();
	second.ring();
	ASSERT_TRUE(turn_until(loop, [&] { return killer.own.runs > 0; }));
	EXPECT_EQ(second.probe.runs, 0u)
		<< "a hook ran for a consumer an earlier hook in the same turn had detached";
	EXPECT_EQ(loop.watch_count(), 1u);
	loop.detach_watch(&killer);
}

// ===========================================================================
// EXECUTION: ON A FIBER, OR ON THE HOST'S OWN STACK (#208)
// ===========================================================================
//
// BOTH MODES ARE FIRST-CLASS AND BOTH ARE TESTED, which is the owner's
// requirement on this ticket rather than a nicety. Every case below runs twice,
// once per `execution_mode`, and the ones that differ say what differs and why.
//
// THE SHELL IN THESE TESTS REALLY FORKS AND REALLY WAITS, through
// `event_loop::await_child` - which is the same function
// `cooperation::wait_child` reaches one indirect call away. A `fake_shell` that
// returns without waiting cannot exercise any of this: the park only happens at a
// wait, and the loop only stays alive because something parked.
//
// AND THE FORK IS ON THE FIBER STACK in `on_a_fiber` mode, under ASan, which is
// the first-contact risk #202 flagged. That it is a plain test here rather than a
// separate experiment is the finding.

namespace {

loop_options pipe_options_with(execution_mode how) {
	loop_options options = pipe_options();
	options.execution = how;
	return options;
}

const char* name_of(execution_mode how) {
	return how == execution_mode::on_a_fiber ? "on_a_fiber" : "inline_";
}

// A shell that forks a child, awaits it through the host's verb, and reports what
// it saw while it was in there.
class awaiting_shell : public shell_side {
public:
	event_loop* loop = nullptr;
	// How long the child lives. Long enough that the host is certain to reach its
	// poll before the SIGCHLD arrives, short enough not to make the suite slow.
	unsigned child_ms = 40;
	// A second child that is NEVER awaited, forked first and exiting at once - the
	// background job whose zombie must survive this command.
	bool fork_an_unawaited_child = false;
	// Bytes typed into the test's own tty from inside the command, which is the
	// only way a single-threaded test can type "while a command runs".
	std::string type_during;
	fake_tty* tty = nullptr;

	pid_t awaited = -1;
	pid_t unawaited = -1;
	pid_t reaped = -1;
	int wait_status = 0;
	std::size_t executes = 0;
	phase phase_inside = phase::editing;
	bool on_a_fiber_inside = false;
	std::size_t watch_drains_before = 0;

	std::int32_t execute(std::string_view) override {
		++executes;
		phase_inside = loop->session_phase();
		on_a_fiber_inside = loop->scheduler().current() != nullptr;
		watch_drains_before = loop->watch_drains();
		if (tty != nullptr && !type_during.empty())
			tty->type(type_during);
		if (fork_an_unawaited_child) {
			unawaited = ::fork();
			if (unawaited == 0)
				::_exit(4);
			// Given a moment to become a zombie, so that a sweep reaping `-1`
			// would certainly have taken it.
			::usleep(5 * 1000);
		}
		awaited = ::fork();
		if (awaited == 0) {
			::usleep(child_ms * 1000);
			::_exit(9);
		}
		// A HEAP BLOCK WHOSE ONLY POINTER IS THIS FRAME, held across the wait -
		// which is what the real executor's frames are, and what makes
		// LeakSanitizer the judge of #211 §4.1: a fiber abandoned here has its
		// stack unmapped without unwinding, so this block loses its last reference
		// and is reported at process exit. Freed on the way out of every other
		// case, which is every other case in this file.
		const auto held = std::make_unique<std::vector<char>>(4096, 'x');
		reaped = loop->await_child(awaited, 0, &wait_status);
		return WIFEXITED(wait_status) && !held->empty() ? WEXITSTATUS(wait_status) : -1;
	}

	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST(UiLoopExecution, BothModesRunTheLineWaitForTheChildAndReportItsStatus) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		loop.enter_read();

		const std::optional<std::int32_t> status = loop.accept_current_line();

		ASSERT_TRUE(status.has_value()) << name_of(how);
		EXPECT_EQ(*status, 9) << name_of(how) << ": the child's exit status";
		EXPECT_EQ(shell.executes, 1u) << name_of(how);
		EXPECT_EQ(shell.reaped, shell.awaited)
			<< name_of(how) << ": the wait answered with the pid it was given";
		EXPECT_TRUE(WIFEXITED(shell.wait_status)) << name_of(how);
		EXPECT_EQ(WEXITSTATUS(shell.wait_status), 9) << name_of(how);
		// PHASE IS STILL WRITTEN AT THE TWO HOST PLACES, and a command sees
		// `executing` from inside itself whichever stack it is on.
		EXPECT_EQ(shell.phase_inside, phase::executing) << name_of(how);
		EXPECT_EQ(loop.session_phase(), phase::editing)
			<< name_of(how) << ": and `editing` again on the way out";
		// AND THE WAITER TABLE IS EMPTY AGAIN. An entry left behind would be a
		// pointer into a frame that has returned.
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, TheExecutionFiberIsNeverAbandonedWhenThePollFailsMidCommand) {
	// #211 §4.1. `turn` used to answer a fatal poll error by setting `_exiting` and
	// returning, and `run_the_line`'s `while (... && !_exiting)` then handed control
	// back to `accept_current_line` with the execution fiber suspended INSIDE
	// `execute`. `~scheduler` unmaps a parked stack without unwinding it, so what
	// went with it was the executor's frames, its open redirection descriptors, its
	// child - and the executing flag, never lowered. LeakSanitizer is the judge of
	// the first of those and is why this case lives in the sanitized gate.
	//
	// THE FAILURE IS INJECTED because it cannot be provoked: `poll` reports a closed
	// descriptor as POLLNVAL in `revents`, not as -1. One failure is the realistic
	// shape - the descriptor that went is the watch or an interest, and the turns
	// that follow poll the self-pipe alone.
	const every_hub_disposition guards;
	guards.child().default_action();

	fake_tty tty;
	signal_hub hub;
	awaiting_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	shell.loop = &loop;
	loop.enter_read();

	loop.fail_next_polls(1);
	const std::optional<std::int32_t> status = loop.accept_current_line();

	// THE COMMAND FINISHED ANYWAY. The child still exits and SIGCHLD still rings
	// the self-pipe, so the wait ends and the status comes back down the slot.
	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(*status, 9);
	EXPECT_EQ(shell.reaped, shell.awaited) << "and the child was reaped, not orphaned";
	EXPECT_TRUE(WIFEXITED(shell.wait_status));
	EXPECT_EQ(loop.awaited(), 0u) << "the waiter table is empty again";

	// AND THE FIBER IS BACK ON ITS INBOX, which is the assertion `~event_loop`
	// carries and the whole of what the leak gate is about to check.
	EXPECT_TRUE(loop.has_execution_fiber());
	EXPECT_FALSE(loop.has_execution_fiber_mid_command());

	// THEN IT LEAVES. A terminal that has gone is not a terminal to paint a fresh
	// prompt onto.
	EXPECT_TRUE(loop.exiting());

	loop.leave_read();
	hub.uninstall();
}

namespace {

// THE HISTORY, RECORDED THE WAY `session::execute` RECORDS IT (#211 §2.4): the
// entry goes in as PENDING before the command runs and is resolved with its exit
// status after. What is under test is the window between those two, which #208
// opened and `store.h` used to deny existed.
class recording_shell : public shell_side {
public:
	event_loop* loop = nullptr;
	lesh::ui::history::store* history = nullptr;
	std::string directory;

	std::size_t watch_drains_inside = 0;
	bool pending_was_visible_inside = false;
	std::size_t entries_visible_inside = 0;

	std::int32_t execute(std::string_view line) override {
		history->add(line, "/nowhere", true);

		// A SIBLING SHELL TOUCHES THE DATA DIRECTORY. The watch is on the
		// directory - a `rename` over a file never fires on that file - so any
		// creation in it makes the descriptor readable, which is exactly the
		// spurious wake `drain_watch` calls the common case.
		{
			std::ofstream sibling{directory + "/history.data.tmp.sibling"};
			sibling << 'x';
		}

		const pid_t child = ::fork();
		if (child == 0) {
			::usleep(40 * 1000);
			::_exit(7);
		}
		int status = 0;
		(void)loop->await_child(child, 0, &status);

		// WHAT THE WATCH DID WHILE WE WERE PARKED, and what a walk taken at this
		// instant - after the drain, before the resolve - can see.
		watch_drains_inside = loop->watch_drains();
		history->for_each_merged_newest_first(
			[&](const lesh::ui::history::merged_entry& one) {
				++entries_visible_inside;
				const std::string_view text{
					reinterpret_cast<const char*>(one.what.cmd.data()), one.what.cmd.size()};
				if (text == line)
					pending_was_visible_inside = true;
				return true;
			});

		history->resolve_pending(7);
		return 7;
	}

	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST(UiLoopExecution, TheHistoryWatchFiresBetweenAddPendingAndResolvePending) {
	// #211 §2.4. `store.h` claimed the loop polls nothing while it is inside
	// `shell_side::execute`; #208 made that false, and this is the window it
	// opened - `drain_watch`, and the `publish` and Tier 1 remap behind it,
	// landing between `add(pending)` and `resolve_pending`.
	//
	// The invariant that replaced the claim is the second assertion: `publish`
	// excludes pending items from every view it builds, so however many views the
	// drain rebuilds in that window, the command being recorded is in none of them.
	const every_hub_disposition guards;
	guards.child().default_action();

	lesh::testing::temp_path scratch;
	lesh::ui::history::store history;
	(void)history.open(scratch.dir());
	if (history.watch_fd() < 0)
		GTEST_SKIP() << "this data directory gives out no notification descriptor";

	// One older entry, resolved, so the walk inside the command has something to
	// find and "saw nothing at all" cannot pass for "saw no pending item".
	history.add("echo older", "/nowhere", true);
	history.resolve_pending(0);

	fake_tty tty;
	signal_hub hub;
	recording_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	loop.attach_watch(
		history.watch_fd(),
		[](void* userdata) { static_cast<lesh::ui::history::store*>(userdata)->drain_watch(); },
		&history);
	shell.loop = &loop;
	shell.history = &history;
	shell.directory = scratch.dir();
	loop.enter_read();

	tty.type("echo pending");
	(void)loop.turn(0);
	const std::optional<std::int32_t> status = loop.accept_current_line();

	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(*status, 7);
	// THE WINDOW IS REAL: the watch fired while the command was running.
	EXPECT_GE(shell.watch_drains_inside, 1u)
		<< "the watch topic is polled during a command since #208";
	// AND NOTHING IN IT COULD SEE THE PENDING ITEM.
	EXPECT_GE(shell.entries_visible_inside, 1u) << "the walk did run over something";
	EXPECT_FALSE(shell.pending_was_visible_inside)
		<< "publish excludes pending items from every view it builds";

	// And the resolve is what puts it in.
	bool resolved_is_visible = false;
	history.for_each_merged_newest_first([&](const lesh::ui::history::merged_entry& one) {
		const std::string_view text{reinterpret_cast<const char*>(one.what.cmd.data()),
		                            one.what.cmd.size()};
		if (text == "echo pending")
			resolved_is_visible = true;
		return true;
	});
	EXPECT_TRUE(resolved_is_visible);

	loop.detach_watch(&history);
	loop.leave_read();
	hub.uninstall();
}

TEST(UiLoopExecution, TheModeDecidesWhetherThereIsAFiberAtAll) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		loop.enter_read();

		// NOTHING IS SPAWNED UNTIL A LINE IS ACCEPTED, in either mode: a loop that
		// only ever edits reserves no execution stack.
		EXPECT_FALSE(loop.has_execution_fiber()) << name_of(how);

		(void)loop.accept_current_line();

		if (how == execution_mode::on_a_fiber) {
			EXPECT_TRUE(loop.has_execution_fiber());
			EXPECT_TRUE(shell.on_a_fiber_inside)
				<< "`execute` ran on a fiber, so `current()` is not null inside it";
			// TWO SLICES AT LEAST FOR ONE LINE, and that is the park made visible:
			// one slice runs down to the wait, another resumes it after the wake.
			EXPECT_GE(loop.execution_slices(), 2u)
				<< "one slice would mean the wait never parked";
		} else {
			EXPECT_FALSE(loop.has_execution_fiber());
			EXPECT_EQ(loop.execution_slices(), 0u);
			EXPECT_FALSE(shell.on_a_fiber_inside)
				<< "`current()` must be null throughout the inline path";
		}

		// A SECOND LINE REUSES THE FIBER. It is spawned once and parks on its
		// inbox between commands; a second one would be a second 8 MB reserve and
		// a second thing to drain at shutdown.
		const std::size_t fibers = loop.scheduler().fiber_count();
		(void)loop.accept_current_line();
		EXPECT_EQ(loop.scheduler().fiber_count(), fibers) << name_of(how);
		EXPECT_EQ(shell.executes, 2u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, OnAFiberTheLoopIsALIVEWhileACommandRunsAndInlineItIsNot) {
	// THE WHOLE POINT OF THE TICKET, and the one observable that separates the two
	// modes at a glance: the `watch` topic. The child makes the watched descriptor
	// readable and then takes its time dying, so a loop that is turning during the
	// command drains it DURING the command and a loop that is blocked in a
	// `waitpid` drains it only afterwards.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int watch_fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(watch_fds), 0);
		ASSERT_EQ(::fcntl(watch_fds[0], F_SETFL, O_NONBLOCK), 0);
		watch_probe probe;
		probe.fd = watch_fds[0];

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		loop.attach_watch(watch_fds[0], &watch_probe::on_readable, &probe);
		shell.loop = &loop;
		// The write happens in the child, AFTER the fork, so the byte is there
		// while the parent is inside its wait.
		const int notify_fd = watch_fds[1];
		shell.child_ms = 60;
		shell.loop = &loop;
		loop.enter_read();

		// One byte written by the test just before the accept is enough: what is
		// under test is WHEN the loop notices it, not who wrote it.
		const char one = 'x';
		ASSERT_EQ(::write(notify_fd, &one, 1), 1);

		(void)loop.accept_current_line();

		if (how == execution_mode::on_a_fiber) {
			EXPECT_GE(probe.runs, 1u)
				<< "the loop polled the watch topic while the command was running";
			EXPECT_GE(loop.watch_drains(), 1u);
		} else {
			EXPECT_EQ(probe.runs, 0u)
				<< "the inline path blocks in `waitpid`: nothing polls anything";
			EXPECT_EQ(loop.watch_drains(), 0u);
			// AND IT IS NOT LOST - the first ordinary turn afterwards drains it,
			// which is exactly what happened before this ticket existed.
			(void)loop.turn(0);
			EXPECT_GE(probe.runs, 1u);
		}

		loop.detach_watch(&probe);
		loop.leave_read();
		hub.uninstall();
		::close(watch_fds[0]);
		::close(watch_fds[1]);
	}
}

TEST(UiLoopExecution, TheTtyTopicIsOutOfTheTurnWhileACommandRuns) {
	// Point 4: the terminal is the child's. A loop that read it would earn a
	// SIGTTIN in a real session, and the bytes it took would be the command's
	// input rather than the editor's. So they are LEFT IN THE DESCRIPTOR, and the
	// first turn after the command picks them up - which is the same thing that
	// happened when nothing polled at all.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.tty = &tty;
		shell.type_during = "ab";
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_EQ(buffer_of(loop), "")
			<< name_of(how) << ": nothing typed during the command reached the editor";
		const turn_result after = loop.turn(0);
		// TWO KEYSTROKES AND THE CHILD'S OWN SIGCHLD, which is three events and
		// not two: the SIGCHLD that ended the wait reaches the editor on this turn
		// exactly as it did before this ticket, when the byte simply stayed in the
		// self-pipe for the length of the command.
		EXPECT_GE(after.events, 2u)
			<< name_of(how) << ": and both bytes were still in the descriptor";
		EXPECT_EQ(buffer_of(loop), "ab") << name_of(how);

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, TheTimerTopicIsOutOfTheTurnWhileACommandRuns) {
	// The other half of point 4, and the reason is not symmetry: a timer expiring
	// during a command would dispatch an ACTION into an editor that is not on
	// screen and whose terminal belongs to the child.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.child_ms = 60;

		registry& reg = context_of(loop.editor()).actions();
		loop.attach_registry(reg);
		g_action_runs.store(0, std::memory_order_relaxed);
		ASSERT_EQ(lesh_action_register(&reg, "tick", &counting_action, nullptr), LESH_OK);
		std::uint64_t id = 0;
		ASSERT_EQ(lesh_timer_start(&reg, 1, "tick", &id), LESH_OK);
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_EQ(loop.timer_dispatches(), 0u)
			<< name_of(how) << ": a 1 ms timer must not fire inside a 60 ms command";
		// ARMED THROUGHOUT, not disarmed: the very next turn fires it.
		ASSERT_TRUE(turn_until(loop, [&] { return loop.timer_dispatches() > 0; }));

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, ASignalDeliveredDuringACommandIsReplayedWhenTheEditorIsBack) {
	// #201's fact, kept through a change of mechanism for the second time. The
	// byte used to sit in the self-pipe for the whole command; now the command's
	// own turns consume it - it is what ends the foreground wait - so the NUMBER
	// is held and the first ordinary turn makes the same event of it.
	//
	// WHAT MUST NOT HAPPEN is the event being dispatched during the command: a
	// SIGINT turned into `cancel_line` there would call `execute` from inside
	// `execute`. `executes == 1` is that assertion.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		loop.enter_read();

		// Delivered to the hub the way the handler delivers it, with no signal
		// raised at the process: the child's own SIGCHLD is the other byte in
		// there, and both have to come out of one drain.
		hub.deliver(SIGINT);

		(void)loop.accept_current_line();
		EXPECT_EQ(shell.executes, 1u)
			<< name_of(how) << ": the deferred SIGINT must not re-enter `execute`";

		const turn_result after = loop.turn(0);
		EXPECT_GE(after.events, 1u)
			<< name_of(how) << ": the signal reaches the editor once it exists again";

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, OnlyAwaitedPidsAreEverReaped) {
	// Point 5, and it is what keeps this ticket free of job-control consequences: a
	// sweep that reaped `-1` would take the `&` child the script has not waited
	// for yet, and `wait` would then answer 127 for a job it started. So the
	// unawaited child is STILL A ZOMBIE when the command is over, and this test is
	// the one that can prove it - it reaps it itself.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.fork_an_unawaited_child = true;
		shell.child_ms = 60;
		loop.enter_read();

		(void)loop.accept_current_line();

		ASSERT_GT(shell.unawaited, 0);
		int leftover = 0;
		EXPECT_EQ(::waitpid(shell.unawaited, &leftover, WNOHANG), shell.unawaited)
			<< name_of(how) << ": the loop reaped a pid nobody had awaited";
		EXPECT_TRUE(WIFEXITED(leftover));
		EXPECT_EQ(WEXITSTATUS(leftover), 4);

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, WithNoSIGCHLDToWakeItTheWaitIsTakenInline) {
	// The park is paid for by exactly one wake, and that wake is the hub's
	// self-pipe byte. `reassert`'s rule 3 leaves an inherited SIG_IGN and a
	// `trap '' CHLD` alone - both legitimate, both meaning nothing will ever ring
	// the pipe again - so `await_child` asks the kernel first and blocks on its own
	// if the answer is no. Without this the shell hangs on `trap '' CHLD; sleep 1`.
	const every_hub_disposition guards;
	guards.child().ignore();   // what a parent that ignored SIGCHLD hands us

	fake_tty tty;
	signal_hub hub;
	awaiting_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	// Rule 3: the newest ignore stands, so the hub did NOT take SIGCHLD.
	ASSERT_FALSE(hub.catches(SIGCHLD));
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	shell.loop = &loop;
	loop.enter_read();

	const std::optional<std::int32_t> status = loop.accept_current_line();

	ASSERT_TRUE(status.has_value());
	EXPECT_TRUE(loop.has_execution_fiber()) << "still on the fiber - only the WAIT differs";
	// ONE SLICE, because the wait never parked: the fiber ran the whole command in
	// the slice it was given.
	EXPECT_EQ(loop.execution_slices(), 1u);
	EXPECT_EQ(loop.awaited(), 0u);

	loop.leave_read();
	hub.uninstall();
}

TEST(UiLoopExecution, AndTheHubKnowsWhetherItHoldsASignal) {
	// `catches` is asked of the KERNEL, which is the only side that knows: a
	// `trap` inside the command that is running now has already replaced the
	// disposition and the reassert on the way out has not happened yet.
	const every_hub_disposition guards;
	guards.child().default_action();

	signal_hub hub;
	EXPECT_FALSE(hub.catches(SIGCHLD)) << "nothing installed yet";
	ASSERT_TRUE(hub.install());
	EXPECT_TRUE(hub.catches(SIGCHLD));
	EXPECT_TRUE(hub.catches(SIGINT));
	// The IGNORED set is never the hub's to hold: its SIG_IGN was only "better
	// than the default".
	EXPECT_FALSE(hub.catches(SIGTSTP));
	// And a `trap` typed a moment ago takes it away, which is the case this
	// function exists for.
	install_handler(SIGCHLD, trap_style_handler);
	EXPECT_FALSE(hub.catches(SIGCHLD));

	hub.uninstall();
}

TEST(UiLoopExecution, ACancelledLineTakesTheSameDoorAsAnAcceptedOne) {
	// `finish_cancelled_line` delivers an EMPTY line through the same `execute`,
	// on the same path, because an INT trap body is arbitrary shell code and may
	// fork - so it must fork from wherever an ordinary command forks.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		awaiting_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		loop.enter_read();

		loop.finish_cancelled_line();

		EXPECT_EQ(shell.executes, 1u) << name_of(how);
		EXPECT_EQ(shell.phase_inside, phase::executing) << name_of(how);
		EXPECT_EQ(loop.exit_status(), 9) << name_of(how) << ": the status is kept";
		EXPECT_EQ(loop.session_phase(), phase::editing) << name_of(how);
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);
		if (how == execution_mode::on_a_fiber)
			EXPECT_GE(loop.execution_slices(), 2u);

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, APortCallNeverParksBecauseThereIsNoFiberUnderIt) {
	// `port_call` stays a direct call (point 3): the execution fiber is parked in
	// `recv` whenever an action runs, so an action's shell code runs on the HOST's
	// stack and every wait under it is a blocking `::waitpid` - `current() == null`
	// throughout, with no branch anywhere saying so.
	const every_hub_disposition guards;
	guards.child().default_action();

	fake_tty tty;
	signal_hub hub;
	awaiting_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	shell.loop = &loop;
	loop.enter_read();

	// One accepted line first, so the fiber exists and is parked on its inbox.
	(void)loop.accept_current_line();
	ASSERT_TRUE(loop.has_execution_fiber());
	const std::size_t slices = loop.execution_slices();

	// A wait taken from the host, through the same verb the runtime reaches.
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(5);
	int status = 0;
	EXPECT_EQ(loop.await_child(child, 0, &status), child);
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 5);
	EXPECT_EQ(loop.execution_slices(), slices)
		<< "the execution fiber was not resumed for a wait that was not its own";
	EXPECT_EQ(loop.awaited(), 0u);

	loop.leave_read();
	hub.uninstall();
}

// ===========================================================================
// THE INPUT WAIT (#209, phase 2b of #145)
// ===========================================================================
//
// `await_readable` is `await_child`'s sibling, so these are that block's cases
// read across: the same two modes, the same "the table is empty again", the same
// watch-topic observable for "the loop is ALIVE". What is new is the shape of
// the answer - readiness rather than a status - and the three descriptor kinds
// the seam promises something about: a pipe that becomes readable later, a
// regular file that is readable already, and a descriptor the host cannot ask
// about at all.

namespace {

// A shell that awaits a descriptor through the host's verb and then reads it.
//
// THE BYTE COMES FROM A FORKED CHILD, which is the only way a single-threaded
// test can make a descriptor readable WHILE the awaiting side is parked - the
// same trick `awaiting_shell` uses to make a child exit mid-command.
class reading_shell : public shell_side {
public:
	event_loop* loop = nullptr;
	int read_fd = -1;
	int write_fd = -1;
	// How long before the byte appears. Zero means "it is already there", which
	// is the path where the await must not park at all.
	unsigned byte_after_ms = 40;
	bool write_from_a_child = true;

	pid_t writer = -1;
	char got = '\0';
	ssize_t read_answer = -2;
	bool on_a_fiber_inside = false;
	std::size_t slices_at_the_await = 0;

	std::int32_t execute(std::string_view) override {
		on_a_fiber_inside = loop->scheduler().current() != nullptr;
		if (write_from_a_child) {
			writer = ::fork();
			if (writer == 0) {
				::usleep(byte_after_ms * 1000);
				const char one = 'x';
				[[maybe_unused]] const ssize_t wrote = ::write(write_fd, &one, 1);
				::_exit(0);
			}
		}
		slices_at_the_await = loop->execution_slices();
		loop->await_readable(read_fd);
		// AND THE READ AFTER IT DOES NOT BLOCK, which is the whole promise of the
		// verb: this test would hang rather than fail if it did.
		read_answer = ::read(read_fd, &got, 1);
		if (writer > 0) {
			int ignored = 0;
			(void)loop->await_child(writer, 0, &ignored);
		}
		return 0;
	}

	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST(UiLoopExecution, BothModesAwaitADescriptorAndTheReadAfterItDoesNotBlock) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int pipe_fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(pipe_fds), 0);

		fake_tty tty;
		signal_hub hub;
		reading_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.read_fd = pipe_fds[0];
		shell.write_fd = pipe_fds[1];
		loop.enter_read();

		// EMPTY BEFORE, so the count afterwards is evidence rather than a constant.
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		(void)loop.accept_current_line();

		EXPECT_EQ(shell.read_answer, 1) << name_of(how) << ": the read did not get its byte";
		EXPECT_EQ(shell.got, 'x') << name_of(how);
		// AND THE TABLE IS EMPTY AGAIN. An entry left behind would be a pointer
		// into a frame that has returned.
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		if (how == execution_mode::on_a_fiber) {
			EXPECT_TRUE(shell.on_a_fiber_inside) << "`execute` ran on a fiber";
			// TWO SLICES AT LEAST, AND THAT IS THE PARK MADE VISIBLE: the byte is
			// 40 ms away, so the await cannot answer inside the slice that asked.
			EXPECT_GE(loop.execution_slices(), shell.slices_at_the_await + 1)
				<< "one slice for the whole command would mean the await never parked";
		} else {
			EXPECT_FALSE(loop.has_execution_fiber()) << name_of(how);
			EXPECT_FALSE(shell.on_a_fiber_inside) << name_of(how);
		}

		loop.leave_read();
		hub.uninstall();
		::close(pipe_fds[0]);
		::close(pipe_fds[1]);
	}
}

TEST(UiLoopExecution, ADescriptorThatIsREADYALREADYNeverParks) {
	// The common case by a long way - the second byte of a line, a regular file,
	// a pipe with the rest of the line still in it - and it must not cost a
	// switch. `await_readable`'s enlist asks once on the spot and completes the
	// slot there, so `block_or_park`'s loop returns without parking: exactly the
	// "completing from inside enlist is legal" property #208 built the primitive
	// around.
	//
	// ONE SLICE FOR THE WHOLE COMMAND is what says so. The fiber body's `recv`,
	// the `execute`, the `send` and the park on the next `recv` are all inside a
	// single resume unless something in the middle of them parks.
	const every_hub_disposition guards;
	guards.child().default_action();

	int pipe_fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(pipe_fds), 0);
	const char one = 'x';
	ASSERT_EQ(::write(pipe_fds[1], &one, 1), 1);

	fake_tty tty;
	signal_hub hub;
	reading_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	shell.loop = &loop;
	shell.read_fd = pipe_fds[0];
	shell.write_fd = pipe_fds[1];
	shell.write_from_a_child = false;

	loop.enter_read();
	(void)loop.accept_current_line();

	EXPECT_EQ(shell.read_answer, 1);
	EXPECT_EQ(shell.got, 'x');
	EXPECT_EQ(loop.execution_slices(), 1u)
		<< "a descriptor that was readable already cost a park";
	EXPECT_EQ(loop.awaited(), 0u);

	loop.leave_read();
	hub.uninstall();
	::close(pipe_fds[0]);
	::close(pipe_fds[1]);
}

TEST(UiLoopExecution, ARegularFileIsAlwaysReadableAndAClosedOneIsNeverWaitedOn) {
	// The two descriptor kinds the seam promises something about beside a pipe,
	// and they are one test because they share the answer: DO NOT PARK.
	//
	// A regular file is always readable, so `read x < file` behaves exactly as it
	// did. A CLOSED descriptor - `read x 0<&-` - is what the answer has to be
	// deliberate about: `poll` reports POLLNVAL, which is not a readable bit, and
	// a host that waited for one would wait for ever on a shell that used to
	// report an error and carry on.
	const every_hub_disposition guards;
	guards.child().default_action();

	const lesh::testing::temp_path dir;
	const std::string path = dir.file("input");
	{
		std::ofstream out{path};
		out << "from-a-file\n";
	}
	for (const bool a_file : {true, false}) {
		fake_tty tty;
		signal_hub hub;
		reading_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.write_from_a_child = false;
		loop.enter_read();

		// MINTED LAST, AFTER EVERYTHING ELSE HAS TAKEN ITS DESCRIPTORS, and that is
		// not fussiness - it cost this test an hour. A closed descriptor is a
		// NUMBER, and the pipes a `fake_tty` and a `signal_hub` open are handed the
		// lowest free one: a number closed before they were constructed is one of
		// THEIRS by the time it is awaited, and the await then waits for ever on a
		// perfectly open pipe nobody is going to write to.
		int fd = -1;
		if (a_file) {
			fd = ::open(path.c_str(), O_RDONLY);
			ASSERT_GE(fd, 0);
		} else {
			int pipe_fds[2] = {-1, -1};
			ASSERT_EQ(::pipe(pipe_fds), 0);
			fd = pipe_fds[0];
			::close(pipe_fds[0]);
			::close(pipe_fds[1]);
		}
		shell.read_fd = fd;

		// The assertion is that this RETURNS. A park with nothing to wake it would
		// hang the suite, which is the failure mode worth having here.
		(void)loop.accept_current_line();

		const char* which = a_file ? "a regular file" : "a closed descriptor";
		EXPECT_EQ(loop.awaited(), 0u) << which;
		EXPECT_EQ(loop.execution_slices(), 1u) << which << ": it parked";
		if (a_file) {
			EXPECT_EQ(shell.got, 'f') << "the file's first byte";
			::close(fd);
		} else {
			EXPECT_EQ(shell.read_answer, -1) << "a closed descriptor still answers EBADF";
		}

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, OnAFiberTheLoopIsALIVEWhileAREADWaitsAndInlineItIsNot) {
	// THE VISIBLE RESULT OF THE TICKET, asserted with the same observable
	// `OnAFiberTheLoopIsALIVEWhileACommandRuns...` uses: an interactive `read`
	// used to freeze the loop for as long as a user was willing to think, and on
	// a fiber it does not.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int pipe_fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(pipe_fds), 0);
		int watch_fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(watch_fds), 0);
		ASSERT_EQ(::fcntl(watch_fds[0], F_SETFL, O_NONBLOCK), 0);
		watch_probe probe;
		probe.fd = watch_fds[0];

		fake_tty tty;
		signal_hub hub;
		reading_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		loop.attach_watch(watch_fds[0], &watch_probe::on_readable, &probe);
		shell.loop = &loop;
		shell.read_fd = pipe_fds[0];
		shell.write_fd = pipe_fds[1];
		shell.byte_after_ms = 60;
		loop.enter_read();

		const char one = 'w';
		ASSERT_EQ(::write(watch_fds[1], &one, 1), 1);

		(void)loop.accept_current_line();

		if (how == execution_mode::on_a_fiber) {
			EXPECT_GE(probe.runs, 1u)
				<< "the loop polled the watch topic while a `read` was waiting";
		} else {
			EXPECT_EQ(probe.runs, 0u)
				<< "the inline path blocks in `::read`: nothing polls anything";
			// AND IT IS NOT LOST, which is what makes the inline path a mode and
			// not a bug: the first ordinary turn afterwards drains it.
			(void)loop.turn(0);
			EXPECT_GE(probe.runs, 1u);
		}

		loop.detach_watch(&probe);
		loop.leave_read();
		hub.uninstall();
		::close(pipe_fds[0]);
		::close(pipe_fds[1]);
		::close(watch_fds[0]);
		::close(watch_fds[1]);
	}
}

// ===========================================================================
// THE TIMED WAIT (#179)
// ===========================================================================
//
// `await_deadline` is the third entry in the same table, so these are the input
// wait's cases read across once more: both modes wait and the table is empty
// afterwards, the loop is ALIVE on a fiber and not inline, and - the half that
// is new - a caught signal ends the wait early, which is how Ctrl-C reaches a
// `tail -f` between two looks.

namespace {

class sleeping_shell : public shell_side {
public:
	event_loop* loop = nullptr;
	int ms = 60;
	// A child that sends this process SIGINT after `signal_after_ms` and then
	// waits to be killed - so the only signal that can end the wait is that one,
	// and not the SIGCHLD its exit would ring.
	bool signal_from_a_child = false;
	unsigned signal_after_ms = 40;
	// #217: the descriptors that may end the wait early, and a child that writes
	// a byte to `write_fd` after `byte_after_ms` - or, with `close_after_ms`
	// instead, closes the READ end it inherited, so the parent's `wake` holds a
	// write end whose last reader goes away.
	std::array<int, 2> wake{-1, -1};
	int write_fd = -1;
	bool byte_from_a_child = false;
	unsigned byte_after_ms = 40;

	pid_t sender = -1;
	double waited_ms = 0;
	bool on_a_fiber_inside = false;
	std::size_t slices_at_the_await = 0;
	std::size_t awaited_inside = 0;

	std::int32_t execute(std::string_view) override {
		on_a_fiber_inside = loop->scheduler().current() != nullptr;
		if (signal_from_a_child) {
			const pid_t parent = ::getpid();
			sender = ::fork();
			if (sender == 0) {
				::usleep(signal_after_ms * 1000);
				(void)::kill(parent, SIGINT);
				for (;;)
					::pause();
			}
		}
		pid_t writer = -1;
		if (byte_from_a_child) {
			writer = ::fork();
			if (writer == 0) {
				::usleep(byte_after_ms * 1000);
				const char one = 'x';
				[[maybe_unused]] const ssize_t wrote = ::write(write_fd, &one, 1);
				::_exit(0);
			}
		}
		slices_at_the_await = loop->execution_slices();
		const auto began = std::chrono::steady_clock::now();
		loop->await_deadline(ms, wake);
		waited_ms = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - began).count();
		awaited_inside = loop->awaited();
		if (writer > 0) {
			int ignored = 0;
			(void)::waitpid(writer, &ignored, 0);
		}
		if (sender > 0) {
			(void)::kill(sender, SIGKILL);
			int ignored = 0;
			(void)::waitpid(sender, &ignored, 0);
		}
		return 0;
	}

	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST(UiLoopExecution, BothModesAwaitADeadlineAndItLastsAsLongAsAsked) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.ms = 60;
		loop.enter_read();

		(void)loop.accept_current_line();

		// AT LEAST THE INTERVAL: a turn whose poll timeout ignored the entry's due
		// instant would block until some other topic spoke - here, never - and a
		// wait completed on the spot would be ~0 ms.
		EXPECT_GE(shell.waited_ms, 59.0) << name_of(how);
		EXPECT_LT(shell.waited_ms, 2000.0) << name_of(how) << ": the deadline was not kept";
		EXPECT_EQ(shell.awaited_inside, 0u) << name_of(how) << ": an entry outlived its wait";
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		if (how == execution_mode::on_a_fiber) {
			EXPECT_TRUE(shell.on_a_fiber_inside);
			EXPECT_GE(loop.execution_slices(), shell.slices_at_the_await + 1)
				<< "one slice for the whole command would mean the await never parked";
		} else {
			EXPECT_FALSE(loop.has_execution_fiber()) << name_of(how);
			EXPECT_FALSE(shell.on_a_fiber_inside) << name_of(how);
		}

		loop.leave_read();
		hub.uninstall();
	}
}

TEST(UiLoopExecution, ACaughtSignalEndsADeadlineWaitEarlyInBothModes) {
	// THE NO-OP'S EINTR, IN THE LOOP'S WORDS. Inline, the wait is `poll` with no
	// descriptors, which no signal handler restarts; on the fiber, the hub's byte
	// is drained, counted, and the entry is over on that turn. Five seconds asked
	// for, SIGINT after 40 ms: anything near the five is a wait that ignored it.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.ms = 5000;
		shell.signal_from_a_child = true;
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_LT(shell.waited_ms, 2500.0)
			<< name_of(how) << ": SIGINT did not end the wait";
		EXPECT_GE(shell.waited_ms, 20.0)
			<< name_of(how) << ": the wait ended before anything could have ended it";
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
	}
}

// A TRAP'S SIGNAL IS NO BYTE IN THE HUB'S PIPE, and one that lands between the
// loop's last look and its poll leaves no EINTR either (#472). The descriptor the
// wait has is what it takes away, and both hosts poll that.
TEST(UiLoopExecution, ASignalBeforeAWaitEndsItInBothModes) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const lesh::testing::saved_disposition saved{SIGUSR1};
		saved.default_action();
		int ends[2] = {-1, -1};
		ASSERT_EQ(::pipe(ends), 0);
		fake_tty tty;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.ms = -1;
		shell.wake = {ends[0], -1};
		loop.enter_read();

		lesh::runtime::signal_state signals;
		signals.set_trap(SIGUSR1, ":");
		{
			const lesh::runtime::interruptible_wait wait{ends[0]};
			(void)::raise(SIGUSR1);
			(void)loop.accept_current_line();  // or for ever
			EXPECT_TRUE(wait.cut());
		}
		signals.reset(SIGUSR1);
		int signo = 0;
		EXPECT_TRUE(signals.take_pending(signo));
		// The pipe is back.
		char c = 0;
		ASSERT_EQ(::write(ends[1], "x", 1), 1);
		EXPECT_EQ(::read(ends[0], &c, 1), 1);
		loop.leave_read();
		::close(ends[0]);
		::close(ends[1]);
	}
}

// #217: THE TIMED WAIT THAT A DESCRIPTOR ENDS. `tail -f` on a watch parks on the
// watch's descriptor with no deadline at all, so these are the three ways such a
// wait has to end - the descriptor speaking, the output's reader going, and
// Ctrl-C - in both execution modes, because inline mode is the no-op's own
// `poll` and the fiber is the waiter table.
TEST(UiLoopExecution, ADescriptorEndsADeadlineWaitInBothModes) {
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		for (const int ms : {5000, -1}) {
			const every_hub_disposition guards;
			guards.child().default_action();

			int ends[2] = {-1, -1};
			ASSERT_EQ(::pipe(ends), 0);
			fake_tty tty;
			signal_hub hub;
			sleeping_shell shell;
			event_loop loop{tty.fds(), pipe_options_with(how)};
			ASSERT_TRUE(hub.install());
			loop.attach_signals(hub);
			loop.attach_shell(shell);
			shell.loop = &loop;
			shell.ms = ms;
			shell.wake = {-1, ends[0]};  // a skipped slot first: -1 is "none"
			shell.write_fd = ends[1];
			shell.byte_from_a_child = true;
			loop.enter_read();

			(void)loop.accept_current_line();

			EXPECT_LT(shell.waited_ms, 2500.0)
				<< name_of(how) << " ms=" << ms << ": the byte did not end the wait";
			EXPECT_GE(shell.waited_ms, 20.0)
				<< name_of(how) << " ms=" << ms << ": over before the byte could be there";
			EXPECT_EQ(shell.awaited_inside, 0u) << name_of(how);
			EXPECT_EQ(loop.awaited(), 0u) << name_of(how);
			if (how == execution_mode::on_a_fiber)
				EXPECT_GE(loop.execution_slices(), shell.slices_at_the_await + 1)
					<< "one slice for the whole command would mean the await never parked";

			loop.leave_read();
			hub.uninstall();
			::close(ends[0]);
			::close(ends[1]);
		}
	}
}

TEST(UiLoopExecution, AQuietDescriptorHoldsTheWaitToItsDeadlineInBothModes) {
	// The other half of the probe: a descriptor with nothing to say - an empty
	// pipe, and a write end whose reader is alive - must not end the wait, or a
	// `tail -f` on a quiet file would spin.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int ends[2] = {-1, -1};
		ASSERT_EQ(::pipe(ends), 0);
		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.ms = 80;
		shell.wake = {ends[0], ends[1]};
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_GE(shell.waited_ms, 79.0) << name_of(how) << ": a quiet descriptor ended the wait";
		EXPECT_LT(shell.waited_ms, 2000.0) << name_of(how) << ": the deadline was not kept";
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
		::close(ends[0]);
		::close(ends[1]);
	}
}

TEST(UiLoopExecution, AnOutputWhoseReaderGoesEndsAWaitWithNoDeadlineInBothModes) {
	// `tail -f quiet.log | head -1`: head has gone, nothing will ever be written,
	// and the follow must still end. The child holds the only other read end and
	// closes it at 40 ms by exiting.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int ends[2] = {-1, -1};
		ASSERT_EQ(::pipe(ends), 0);
		const pid_t reader = ::fork();
		ASSERT_GE(reader, 0);
		if (reader == 0) {
			::close(ends[1]);
			::usleep(40 * 1000);
			::_exit(0);
		}
		::close(ends[0]);

		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		shell.loop = &loop;
		shell.ms = -1;
		shell.wake = {ends[1], -1};
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_LT(shell.waited_ms, 2500.0) << name_of(how) << ": the gone reader did not end it";
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
		int ignored = 0;
		(void)::waitpid(reader, &ignored, 0);
		::close(ends[1]);
	}
}

TEST(UiLoopExecution, AnInterruptEndsADescriptorWaitWithNoDeadlineInBothModes) {
	// #242's rule for every input wait, kept for this one: Ctrl-C at a
	// `tail -f` on a quiet watched file ends the wait so the builtin can answer
	// 130. Nothing else could end it - no deadline, a pipe nobody writes.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int ends[2] = {-1, -1};
		ASSERT_EQ(::pipe(ends), 0);
		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		lesh::testing::fake_knowledge knowledge;
		knowledge.interrupt_abandons = true;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell, nullptr, nullptr, &knowledge);
		shell.loop = &loop;
		shell.ms = -1;
		shell.wake = {ends[0], -1};
		shell.signal_from_a_child = true;
		loop.enter_read();

		(void)loop.accept_current_line();

		EXPECT_LT(shell.waited_ms, 2500.0) << name_of(how) << ": SIGINT did not end the wait";
		EXPECT_GE(shell.waited_ms, 20.0) << name_of(how);
		EXPECT_EQ(loop.awaited(), 0u) << name_of(how);

		loop.leave_read();
		hub.uninstall();
		::close(ends[0]);
		::close(ends[1]);
	}
}

namespace {

// Awaits a pipe while a child sends SIGINT at 40 ms and writes a byte at 600 ms
// (#242) - so the wait ends at the signal only if the signal is what ended it.
class interrupted_reader : public shell_side {
public:
	event_loop* loop = nullptr;
	int read_fd = -1;
	int write_fd = -1;
	double waited_ms = 0;

	std::int32_t execute(std::string_view) override {
		const pid_t parent = ::getpid();
		const pid_t sender = ::fork();
		if (sender == 0) {
			::usleep(40 * 1000);
			(void)::kill(parent, SIGINT);
			::usleep(560 * 1000);
			const char one = 'x';
			[[maybe_unused]] const ssize_t wrote = ::write(write_fd, &one, 1);
			for (;;)
				::pause();
		}
		const auto began = std::chrono::steady_clock::now();
		loop->await_readable(read_fd);
		waited_ms = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - began).count();
		if (sender > 0)  // -1 would be every process of the user
			(void)::kill(sender, SIGKILL);
		int ignored = 0;
		(void)::waitpid(sender, &ignored, 0);
		return 0;
	}

	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST(UiLoopExecution, OnAFiberAnInputWaitEndsAtAnInterruptThatAbandonsTheCommandAndNoOther) {
	// #242: the `read` builtin can only answer a Ctrl-C if its fiber wakes to
	// look - and it must wake ONLY for that, because the verb answers nothing
	// and the fiber goes straight into `::read`. With the shell saying the
	// interrupt abandons the command, the wait ends at the signal; with it saying
	// not (an INT trap), the wait lasts until the byte. Inline there is no wait
	// to end: the read itself takes the EINTR, which is the builtin's own case.
	for (const bool abandons : {true, false}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(fds), 0);
		fake_tty tty;
		signal_hub hub;
		interrupted_reader shell;
		lesh::testing::fake_knowledge knowledge;
		knowledge.interrupt_abandons = abandons;
		event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell, nullptr, nullptr, &knowledge);
		shell.loop = &loop;
		shell.read_fd = fds[0];
		shell.write_fd = fds[1];
		loop.enter_read();

		(void)loop.accept_current_line();

		if (abandons)
			EXPECT_LT(shell.waited_ms, 400.0) << "the interrupt did not end the wait";
		else
			EXPECT_GE(shell.waited_ms, 400.0) << "a signal the command goes on through ended it";
		EXPECT_EQ(loop.awaited(), 0u);

		loop.leave_read();
		hub.uninstall();
		::close(fds[0]);
		::close(fds[1]);
	}
}

TEST(UiLoopExecution, OnAFiberTheLoopIsALIVEWhileADeadlineWaitsAndInlineItIsNot) {
	// What `tail -f` at an interactive prompt buys: the history watch - the
	// observable the other ALIVE cases use - is served while the command sleeps
	// between two looks.
	for (const execution_mode how : {execution_mode::on_a_fiber, execution_mode::inline_}) {
		const every_hub_disposition guards;
		guards.child().default_action();

		int watch_fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(watch_fds), 0);
		ASSERT_EQ(::fcntl(watch_fds[0], F_SETFL, O_NONBLOCK), 0);
		watch_probe probe;
		probe.fd = watch_fds[0];

		fake_tty tty;
		signal_hub hub;
		sleeping_shell shell;
		event_loop loop{tty.fds(), pipe_options_with(how)};
		ASSERT_TRUE(hub.install());
		loop.attach_signals(hub);
		loop.attach_shell(shell);
		loop.attach_watch(watch_fds[0], &watch_probe::on_readable, &probe);
		shell.loop = &loop;
		shell.ms = 60;
		loop.enter_read();

		const char one = 'w';
		ASSERT_EQ(::write(watch_fds[1], &one, 1), 1);

		(void)loop.accept_current_line();

		if (how == execution_mode::on_a_fiber) {
			EXPECT_GE(probe.runs, 1u)
				<< "the loop polled the watch topic while the deadline was pending";
		} else {
			EXPECT_EQ(probe.runs, 0u) << "the inline path sleeps in `poll`: nothing else runs";
			(void)loop.turn(0);
			EXPECT_GE(probe.runs, 1u);
		}

		loop.detach_watch(&probe);
		loop.leave_read();
		hub.uninstall();
		::close(watch_fds[0]);
		::close(watch_fds[1]);
	}
}

TEST(UiLoopExecution, AwaitingTheTTYPUTSITBACKInThePollSetWithoutMakingItATopic) {
	// POINT 2 OF THE TICKET, and the reason an interest is not a topic. #208 took
	// the tty topic out of the turn during `executing` - the bytes belong to the
	// command, not to an editor that is not on screen - and `await_readable(0)`
	// puts the same descriptor back for the length of one `read`.
	//
	// TWO ASSERTIONS, and the second is the one that could go wrong: the byte
	// reaches the COMMAND's own read, and the editor never saw it. A host that
	// re-armed the topic instead would decode the keystroke into the buffer and
	// the builtin would then block for ever on input somebody else had eaten.
	const every_hub_disposition guards;
	guards.child().default_action();

	fake_tty tty;
	signal_hub hub;
	reading_shell shell;
	event_loop loop{tty.fds(), pipe_options_with(execution_mode::on_a_fiber)};
	ASSERT_TRUE(hub.install());
	loop.attach_signals(hub);
	loop.attach_shell(shell);
	shell.loop = &loop;
	shell.read_fd = tty.fds().input;
	shell.write_from_a_child = false;
	loop.enter_read();

	// TYPED BEFORE THE ACCEPT rather than during it, because the point is not the
	// timing: a byte in the descriptor while the phase is `executing` is a byte
	// the editor must not take, whenever it arrived.
	tty.type("k");

	(void)loop.accept_current_line();

	EXPECT_EQ(shell.read_answer, 1) << "the command's own read did not get the byte";
	EXPECT_EQ(shell.got, 'k');
	EXPECT_EQ(loop.awaited(), 0u);
	EXPECT_TRUE(buffer_of(loop).empty())
		<< "the loop decoded a keystroke that belonged to the command: "
		<< buffer_of(loop);

	loop.leave_read();
	hub.uninstall();
}

// ===========================================================================
// Idle work (#356): after the frame, one step per slice, never in a command
// ===========================================================================

namespace {

// A job of `steps` steps that records the editor's buffer at each one.
struct idle_job {
	int steps = 3;
	int ran = 0;
	std::vector<std::string> buffers;
	const event_loop* loop = nullptr;

	static bool step(void* self) {
		idle_job& job = *static_cast<idle_job*>(self);
		++job.ran;
		if (job.loop != nullptr)
			job.buffers.emplace_back(job.loop->editor().buffer.text());
		return job.ran >= job.steps;
	}
};

} // namespace

TEST(UiLoopIdle, NothingRunsUntilAFrameIsOut) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	idle_job job;
	loop.set_idle_work(&idle_job::step, &job);
	loop.owe_idle_work();
	loop.enter_read();
	EXPECT_EQ(loop.idle_fiber(), nullptr) << "a fiber before there was a frame";

	// A turn with no frame in it gives the work nothing.
	(void)loop.turn(0);
	EXPECT_EQ(job.ran, 0);
	EXPECT_EQ(loop.idle_fiber(), nullptr);

	// The prompt, painted as `run` paints it: the work is woken, not yet run.
	loop.render();
	EXPECT_EQ(job.ran, 0) << "idle work ran before the prompt was on the screen";
	ASSERT_NE(loop.idle_fiber(), nullptr);

	// And the next turn's slices are its first steps.
	(void)loop.turn(0);
	EXPECT_GE(job.ran, 1);
	loop.leave_read();
}

TEST(UiLoopIdle, AKeyTypedMidWorkIsHandledBetweenTwoSteps) {
	fake_tty tty;
	event_loop loop{tty.fds(), pipe_options()};
	idle_job job;
	job.loop = &loop;
	loop.set_idle_work(&idle_job::step, &job);
	loop.owe_idle_work();
	loop.enter_read();
	job.steps = 5;
	loop.render();  // the prompt
	// One step in each of a turn's two slices, the leading and the trailing.
	(void)loop.turn(0);
	ASSERT_EQ(job.ran, 2);

	// A key typed mid-job is read after the leading step and handled before the
	// trailing one: it waited for one step, not for the rest of the job.
	tty.type("g");
	(void)loop.turn(0);
	EXPECT_EQ(buffer_of(loop), "g");
	EXPECT_EQ(job.ran, 4);

	(void)loop.turn(0);
	EXPECT_EQ(job.ran, 5);
	EXPECT_FALSE(loop.idle_work_owed());
	EXPECT_EQ(job.buffers, (std::vector<std::string>{"", "", "", "g", "g"}));

	// Done: the fiber parks, the poll may block again, and nothing steps on.
	EXPECT_TRUE(loop.idle_fiber()->parked());
	EXPECT_EQ(loop.poll_timeout_ms(), -1) << "finished idle work still holds the poll open";
	tty.type("h");
	(void)loop.turn(30);
	EXPECT_EQ(job.ran, 5);
	loop.leave_read();
}

TEST(UiLoopIdle, WorkOwedInsideACommandWaitsForTheNextFrame) {
	fake_tty tty;
	fake_shell shell;
	event_loop loop{tty.fds(), pipe_options()};
	idle_job job;
	job.steps = 1;
	loop.set_idle_work(&idle_job::step, &job);
	loop.attach_shell(shell);
	int ran_during_command = -1;
	shell.on_execute = [&] {
		ran_during_command = job.ran;
		loop.owe_idle_work();
	};
	loop.enter_read();
	(void)loop.turn(0);
	EXPECT_EQ(loop.idle_fiber(), nullptr) << "nothing was owed, nothing to spawn";

	tty.type("true");
	(void)loop.turn(0);
	(void)loop.accept_current_line();
	EXPECT_EQ(ran_during_command, 0);
	EXPECT_EQ(job.ran, 0) << "a step ran before the prompt after the command";
	EXPECT_TRUE(loop.idle_work_owed());

	// The prompt comes back on the next frame, and the step after it.
	for (int i = 0; i < 4 && job.ran == 0; ++i)
		(void)loop.turn(0);
	EXPECT_EQ(job.ran, 1);
	EXPECT_FALSE(loop.idle_work_owed());
	loop.leave_read();
}

// ---------------------------------------------------------------------------
// STORED ONCE (#381 follow-up, the hard rule): links, derivation and
// quantization are resolved when an input changes, into the pens a paint
// indexes. Keys and repaints resolve nothing; one assignment resolves once.
// ---------------------------------------------------------------------------

TEST(UiLoopTheme, ADerivedThemeResolvesOnceAndRepaintsResolveNothing) {
	themed_line line{"keyword", /*truecolor=*/true};
	line.knowledge.generation_known = true;
	// A heavily derived theme: chains through links and other roles.
	line.knowledge.set_variable("LESH_COLOR_UI_FLOAT", "+#1e1e2e");
	line.knowledge.set_variable("LESH_COLOR_UI_MENU_SELECTION", "+lighten(ui.float.bg,0.12)");
	line.knowledge.set_variable("LESH_COLOR_UI_HINT", "mix(ui.menu.selection.bg,#ffffff,0.5)");
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "lighten(ui.menu.selection.bg,0)");
	const std::string first = line.repaint();
	EXPECT_NE(first.find("38;2;60;60;78"), std::string::npos) << "the derived pen: " << first;

	const std::uint64_t resolved = line.loop().theme_resolutions();
	const int reads = line.knowledge.variable_reads;
	for (int i = 0; i < 50; ++i)
		(void)line.repaint();
	EXPECT_EQ(line.loop().theme_resolutions(), resolved) << "a repaint resolved the theme";
	EXPECT_EQ(line.knowledge.variable_reads, reads) << "a repaint read a variable";

	line.knowledge.set_variable("LESH_COLOR_UI_FLOAT", "+#000000");
	(void)line.repaint();
	EXPECT_EQ(line.loop().theme_resolutions(), resolved + 1) << "one assignment, one resolution";
	for (int i = 0; i < 10; ++i)
		(void)line.repaint();
	EXPECT_EQ(line.loop().theme_resolutions(), resolved + 1);
}

// THE ADAPTIVE DEFAULT (owner, 2026-12-21): today's palette pens until a
// truecolor terminal answers its colours, then the card derived from them -
// resolved once, at the answer, and never by a repaint.
TEST(UiLoopTheme, TheDefaultFloatIsDerivedFromTheAnswerOnceAndRepaintsResolveNothing) {
	themed_line line{"ui.float", /*truecolor=*/true};
	line.knowledge.generation_known = true;
	const std::string before = line.repaint();
	EXPECT_NE(before.find("48;5;8"), std::string::npos) << "no answer: today's palette 8: " << before;
	const std::uint64_t resolved = line.loop().theme_resolutions();
	line.answer_colors("\x1b]10;rgb:cdcd/d6d6/f4f4\x1b\\\x1b]11;rgb:1e1e/1e1e/2e2e\x07");
	EXPECT_EQ(line.loop().theme_resolutions(), resolved + 1) << "the answer, once";
	const std::string after = line.repaint();
	EXPECT_NE(after.find("48;2;44;44;61"), std::string::npos) << "elevate(bg,0.06) of #1e1e2e: " << after;
	for (int i = 0; i < 20; ++i)
		(void)line.repaint();
	EXPECT_EQ(line.loop().theme_resolutions(), resolved + 1) << "a repaint resolved the theme";
	// The one-line flip, and unsetting it.
	line.knowledge.set_variable("LESH_COLOR_UI_FLOAT", "+elevate(bg,-0.06)");
	EXPECT_EQ(line.repaint().find("48;2;44;44;61"), std::string::npos);
	line.knowledge.unset_variable("LESH_COLOR_UI_FLOAT");
	EXPECT_NE(line.repaint().find("48;2;44;44;61"), std::string::npos) << "unset: the default card again";
}

TEST(UiLoopTheme, At256ColoursTheDefaultStaysTodaysWhateverTheAnswer) {
	themed_line line{"ui.float", /*truecolor=*/false};
	line.answer_colors("\x1b]10;rgb:cdcd/d6d6/f4f4\x07\x1b]11;rgb:1e1e/1e1e/2e2e\x07");
	const std::string painted = line.repaint();
	EXPECT_NE(painted.find("48;5;8"), std::string::npos) << painted;
}

TEST(UiLoopTheme, AComponentRoleWearsItsLinkUntilItIsSetAndAgainWhenUnset) {
	// `popup.hint` links to `panel.hint`, which links to `ui.hint`.
	themed_line line{"popup.hint"};
	line.knowledge.set_variable("LESH_COLOR_UI_HINT", "blue");
	EXPECT_NE(line.repaint().find(slot(4)), std::string::npos) << "the generic role did not reach the component";
	line.knowledge.set_variable("LESH_COLOR_PANEL_HINT", "green");
	EXPECT_NE(line.repaint().find(slot(2)), std::string::npos) << "the middle link did not win";
	line.knowledge.set_variable("LESH_COLOR_POPUP_HINT", "red");
	const std::string own = line.repaint();
	EXPECT_NE(own.find(slot(1)), std::string::npos) << "the explicit pen did not win: " << own;
	line.knowledge.unset_variable("LESH_COLOR_POPUP_HINT");
	line.knowledge.unset_variable("LESH_COLOR_PANEL_HINT");
	EXPECT_NE(line.repaint().find(slot(4)), std::string::npos) << "unsetting did not restore the link";
}

TEST(UiLoopTheme, WithoutTruecolorADerivedColourIsQuantizedOnce) {
	themed_line line{"keyword"};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "lighten(#1e1e2e,0.12)");
	const std::string painted = line.repaint();
	const unsigned index = quantize_to_256(60, 60, 78);
	EXPECT_NE(painted.find(slot(index)), std::string::npos) << "expected slot " << index << ": " << painted;
	EXPECT_EQ(painted.find("38;2;"), std::string::npos) << painted;
}

TEST(UiLoopTheme, ADerivationFromAnUnknownTerminalColourKeepsItsFallback) {
	// `bg` is the terminal's, unknown until OSC 11 is answered: the item
	// before it stands.
	themed_line line{"keyword"};
	line.knowledge.set_variable("LESH_COLOR_KEYWORD", "6.lighten(bg,0.12)");
	EXPECT_NE(line.repaint().find(slot(6)), std::string::npos);
}
