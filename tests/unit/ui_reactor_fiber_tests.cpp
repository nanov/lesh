#include "fiber/scheduler.h"
#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "ui/loop.h"
#include "ui/reactor_call.h"
#include "ui/reactors.h"
#include "ui/shell_side.h"

#include "ui_fakes.h"

#include <gtest/gtest.h>

#include <sys/wait.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh;
using namespace lesh::leshper;
using namespace lesh::ui;
using lesh::testing::fake_tty;

// THE REACTOR FIBERS (#202, step 1d of #145). What `ui_workers_tests.cpp` was.
//
// The suite it replaces was a CONCURRENCY suite: fourteen lines of gates and
// condition variables at the top, a standing rule that not one sleep appears in
// the file, and two tests whose honest assertion was "park_all returns" because
// their subject was a compute that never ends on its own. None of that is here,
// and its absence is the ticket: cancellation, supersede and ownership are the
// same four properties, asserted on a single thread where the scheduler decides
// when each side runs. Every test below is a sequence, not a race - there is
// nothing to wait for and nothing that can pass by luck.
//
// WHAT REPLACED THE GATE is the reactor's own cancellation poll. A `walker`
// below polls once per unit of work, and since #202 a poll is also a YIELD - so
// `units` is exactly how many slices a compute takes, and a test says "get this
// reactor mid-walk" by taking one turn.

namespace {

// A loop over a pipe, with the terminal management off - there is nothing to
// manage, and leaving it on would put `tcsetpgrp` in the path of every test.
loop_options pipe_options() {
	loop_options options;
	options.manage_terminal = false;
	options.prompt = "> ";
	// The fiber-facing suite wants a slice that never checks in to be a failure
	// rather than a log line (#198): `abort_` is what `lesh_tests` asks for.
	options.watchdog = fiber::watchdog_action::abort_;
	return options;
}

std::string buffer_of(const event_loop& loop) {
	return std::string{loop.editor().buffer.text()};
}

// ---------------------------------------------------------------------------
// The reactor under test
// ---------------------------------------------------------------------------

// A reactor whose length is a parameter and whose every unit of work polls.
//
// This is every real reactor's shape: the highlighter polls every `kPollEvery`
// tokens and at every `simple_command`, the autosuggester polls between history
// entries, and `classify_command` polls immediately before each `$PATH` stat. A
// unit here is one of those, so `units` is the walk's length in yields.
struct walker {
	std::size_t units = 1;

	std::size_t started = 0;      // computes entered
	std::size_t finished = 0;     // computes that ran to the end
	std::size_t gave_up = 0;      // computes that saw the poll and abandoned
	std::size_t polls = 0;        // polls across every compute
	std::size_t polls_when_it_gave_up = 0;
	std::vector<std::uint64_t> generations;   // one per compute entered
	std::vector<std::string> buffers;         // ditto
};

std::string buffer_of(const lesh_request* request) {
	std::size_t length = 0;
	if (lesh_request_buffer_length(request, &length) != LESH_OK)
		return {};
	std::string text(length, '\0');
	std::size_t written = 0;
	if (lesh_request_buffer(request, text.data(), text.size(), &written) != LESH_OK)
		return {};
	text.resize(written);
	return text;
}

std::int32_t walk(lesh_request* request, void* userdata) {
	auto& self = *static_cast<walker*>(userdata);
	++self.started;
	std::uint64_t gen = 0;
	lesh_request_generation(request, &gen);
	self.generations.push_back(gen);
	self.buffers.push_back(buffer_of(request));

	for (std::size_t unit = 0; unit < self.units; ++unit) {
		++self.polls;
		std::int32_t superseded = 0;
		if (lesh_request_superseded(request, &superseded) != LESH_OK)
			return LESH_ERR_INVAL;
		if (superseded != 0) {
			++self.gave_up;
			self.polls_when_it_gave_up = self.polls;
			return LESH_ERR_SUPERSEDED;
		}
	}

	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	if (length > 0)
		lesh_emit_span(request, 0, length, LESH_STYLE_NONE + 1);
	++self.finished;
	return LESH_OK;
}

// What the ABI answered from inside the fiber, so a test can assert that a token
// minted on a fiber's stack is a live one.
struct seen_snapshot {
	std::size_t calls = 0;
	std::string buffer;
	std::size_t cursor = 0;
	std::uint64_t generation = 0;
	std::uint32_t event_kind = 0;
	std::int32_t selection_active = -1;
	std::int32_t buffer_status = LESH_ERR_INVAL;
	std::int32_t cursor_status = LESH_ERR_INVAL;
	std::int32_t generation_status = LESH_ERR_INVAL;
	bool token_was_live = false;
};

std::int32_t report_the_snapshot(lesh_request* request, void* userdata) {
	auto& seen = *static_cast<seen_snapshot*>(userdata);
	++seen.calls;
	seen.token_was_live = token_is_live(request);
	std::size_t length = 0;
	seen.buffer_status = lesh_request_buffer_length(request, &length);
	seen.buffer = buffer_of(request);
	seen.cursor_status = lesh_request_cursor(request, &seen.cursor);
	seen.generation_status = lesh_request_generation(request, &seen.generation);
	lesh_request_event_kind(request, &seen.event_kind);
	std::size_t start = 0;
	std::size_t end = 0;
	lesh_request_selection(request, &start, &end, &seen.selection_active);
	return LESH_OK;
}

// --- The shell side (A-5), faked, exactly as the loop suite fakes it --------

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

// A loop with a registry, ready to have reactors registered into it. Bundled
// because every test below wants the same four lines - and because of the
// declaration order, which is load-bearing rather than tidy.
struct driven {
	fake_tty tty;
	registry reg;
	// DECLARED BEFORE THE LOOP, SO IT IS DESTROYED AFTER IT, and this is the one
	// ownership rule the fibers add. `~event_loop` runs every emitter out to its
	// next cancellation poll (see `drain_emitters`), and that poll is a READ of the
	// reactor's userdata - so a reactor context that died first would be read after
	// its lifetime ended, which is a stack-use-after-scope ASan catches at once.
	// `ui/session.cpp` orders `_highlighter` and `_autosuggester` before `_loop`
	// for exactly this reason; a test that got it wrong found the rule.
	std::vector<std::unique_ptr<walker>> walkers;
	event_loop loop{tty.fds(), pipe_options()};

	driven() { loop.attach_registry(reg); }

	// A `walk` reactor of `units` units, owned here.
	walker& reactor(const char* name, std::uint32_t mask, std::size_t units = 1) {
		walkers.push_back(std::make_unique<walker>());
		walker& made = *walkers.back();
		made.units = units;
		EXPECT_EQ(lesh_reactor_register(&reg, name, mask, &walk, &made), LESH_OK);
		return made;
	}

	void start() { loop.enter_read(); }

	// Turns until `predicate` holds or the budget runs out. BOUNDED RATHER THAN A
	// WAIT: everything here runs on this thread, so the budget is a failure
	// deadline and never a synchronisation one.
	template <typename Predicate>
	bool turn_until(Predicate predicate, int budget = 200) {
		for (int i = 0; i < budget; ++i) {
			if (predicate())
				return true;
			loop.turn(0);
		}
		return predicate();
	}
};

} // namespace

// ===========================================================================
// One fiber per reactor
// ===========================================================================

TEST(UiReactorFiber, EachRegisteredReactorGetsOneLongLivedFiberInTheEmittersGroup) {
	driven d;
	walker& one = d.reactor("one", LESH_EVENT_BUFFER_CHANGED);
	walker& two = d.reactor("two", LESH_EVENT_BUFFER_CHANGED);
	(void)one;
	(void)two;
	d.start();

	// The dispatch table - and therefore the fibers - is built on the first
	// notification, which is the first keystroke that changes anything.
	EXPECT_EQ(d.loop.lanes(), 0u);
	d.tty.type("a");
	d.loop.turn(0);

	EXPECT_EQ(d.loop.lanes(), 2u);
	EXPECT_EQ(d.loop.scheduler().fiber_count(), 2u);
	for (const char* name : {"one", "two"}) {
		EXPECT_GE(d.loop.reactor_slices(name), 1u) << name << " never ran";
		EXPECT_EQ(d.loop.reactor_computes(name), 1u) << name;
	}
	// Both are in `emitters`, which is the group `quiesce` parks with one store.
	EXPECT_FALSE(d.loop.scheduler().group_parked(group_index(fiber_group::emitters)));
	EXPECT_EQ(d.loop.session_phase(), phase::editing);
}

TEST(UiReactorFiber, TheFiberIsTheSameOneAcrossEveryKeystrokeAndEveryTableRebuild) {
	// LONG-LIVED, which is the whole shape: `for(;;){ recv; compute; apply }`. A
	// fiber per event would be a stack per keystroke, and #145's inventory says
	// "one long-lived fiber each, none spawned per event".
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED);
	d.start();

	for (int i = 0; i < 8; ++i) {
		d.tty.type("x");
		d.loop.turn(0);
	}
	EXPECT_EQ(d.loop.lanes(), 1u);
	EXPECT_EQ(probe.started, 8u);

	// A second reactor registering bumps the registry's generation and rebuilds the
	// table; the first reactor's fiber is not respawned.
	walker& later = d.reactor("later", LESH_EVENT_BUFFER_CHANGED);
	d.tty.type("y");
	d.loop.turn(0);
	EXPECT_EQ(d.loop.lanes(), 2u);
	EXPECT_EQ(probe.started, 9u);
	EXPECT_EQ(later.started, 1u);
}

TEST(UiReactorFiber, TheTokenIsLiveOnTheFiberAndCarriesTheSnapshotAndNothingElse) {
	// The reporter's userdata outlives the loop for the reason `driven::walkers`
	// exists: `~event_loop` drains the emitters, which reads it.
	seen_snapshot seen;
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "reporter", LESH_EVENT_BUFFER_CHANGED,
	                                &report_the_snapshot, &seen),
	          LESH_OK);
	d.start();
	d.tty.type("echo hi");
	d.loop.turn(0);

	ASSERT_EQ(seen.calls, 1u) << "the reactor never ran on its fiber";
	// The accessors answering at all is the assertion: they refuse a token whose
	// owning thread is not the caller's, so this is the ABI's own liveness rule
	// agreeing that a fiber's stack is still this thread.
	EXPECT_TRUE(seen.token_was_live);
	EXPECT_EQ(seen.buffer_status, LESH_OK);
	EXPECT_EQ(seen.cursor_status, LESH_OK);
	EXPECT_EQ(seen.generation_status, LESH_OK);
	EXPECT_EQ(seen.buffer, "echo hi");
	EXPECT_EQ(seen.cursor, 7u);
	EXPECT_EQ(seen.generation, d.loop.editor().gen.value());
	EXPECT_EQ(seen.event_kind & LESH_EVENT_BUFFER_CHANGED, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(seen.selection_active, 0) << "there is no selection model until #96";
}

// ===========================================================================
// Latest wins: the send IS the cancellation
// ===========================================================================

TEST(UiReactorFiber, TheLatestNotificationWinsAndTheOnesBetweenAreDropped) {
	// #90's rule, and #198's slot as the mechanism: "if something is waiting then
	// we drop it, as we need only the latest". Three keystrokes in one turn are
	// three sends into a capacity-one conflating slot, so the reactor computes ONCE
	// and it computes for the newest line.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED);
	d.start();

	d.tty.type("abc");
	d.loop.turn(0);

	EXPECT_EQ(d.loop.reactor_sends("probe"), 3u);
	EXPECT_EQ(d.loop.reactor_superseded_sends("probe"), 2u)
		<< "two notifications should have been dropped where they waited";
	ASSERT_EQ(probe.started, 1u) << "three sends, one compute";
	EXPECT_EQ(probe.buffers.front(), "abc") << "and the compute is for the newest line";
	EXPECT_EQ(probe.generations.front(), d.loop.editor().gen.value());

	// AND IT LANDS ON THE NEXT TURN, which the record says in those words: a
	// reactor that polls has yielded, so the compute finishes in a LEADING slice
	// and the next turn is immediate because a runnable emitter is a zero timeout.
	// One further turn, not a wait.
	EXPECT_EQ(d.loop.applied_batches(), 0u);
	d.loop.turn(0);
	EXPECT_EQ(probe.finished, 1u);
	EXPECT_EQ(d.loop.applied_batches(), 1u);
	EXPECT_EQ(d.loop.reactor_sends("probe"), 3u) << "and nothing else was sent";
}

TEST(UiReactorFiber, AKeystrokeSupersedesAnInFlightWalkPartWayThroughIt) {
	// THE TEST THE OLD SUITE NEEDED TWO THREADS AND A GATE FOR. A walk of fifty
	// units yields at every one of them, so one turn puts the reactor mid-walk;
	// the next keystroke's send raises the flag its own poll is about to read.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 50);
	d.start();

	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);
	ASSERT_EQ(probe.finished, 0u) << "a fifty-unit walk cannot have finished in one slice";
	ASSERT_TRUE(d.loop.scheduler().runnable(group_mask(fiber_group::emitters)))
		<< "the walk yielded, so its fiber is still runnable";

	d.tty.type("b");
	d.loop.turn(0);

	EXPECT_EQ(probe.gave_up, 1u) << "the in-flight walk polled and abandoned";
	EXPECT_LT(probe.polls_when_it_gave_up, probe.units)
		<< "it should have given up part way through, not at the end";
	EXPECT_EQ(d.loop.reactor_abandoned("probe"), 1u)
		<< "and the batch it left behind was not applied";
	EXPECT_EQ(d.loop.applied_batches(), 0u);
	// And it went straight back for the newest line rather than stopping.
	ASSERT_EQ(probe.started, 2u);
	EXPECT_EQ(probe.buffers.back(), "ab");
}

TEST(UiReactorFiber, ACursorMoveDoesNotBumpTheGenerationAndCancelsNothing) {
	// Cancellation is the BUFFER-CHANGE generation bump and nothing else (#90's
	// rule, restated in #145's tick sketch). A cursor move reaches a reactor that
	// asked for `cursor_moved` and reaches this one not at all, so the walk in
	// flight is left alone.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 20);
	d.start();

	d.tty.type("hello");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);
	ASSERT_EQ(probe.finished, 0u);
	const std::uint64_t sends_before = d.loop.reactor_sends("probe");

	// <Left> is `backward_char`: the cursor moves, the buffer does not.
	d.tty.type("\x1b[D");
	ASSERT_TRUE(d.turn_until([&] { return probe.finished == 1u; }))
		<< "the walk was cancelled by a key that changed no bytes";

	EXPECT_EQ(d.loop.reactor_sends("probe"), sends_before) << "nothing was sent";
	EXPECT_EQ(probe.gave_up, 0u);
	EXPECT_EQ(probe.started, 1u) << "one walk, run to the end across many slices";
	EXPECT_EQ(d.loop.applied_batches(), 1u);
}

TEST(UiReactorFiber, DifferentReactorsAreDifferentSlotsAndDoNotDisplaceEachOther) {
	driven d;
	walker& typed = d.reactor("typed", LESH_EVENT_BUFFER_CHANGED);
	walker& moved = d.reactor("moved", LESH_EVENT_CURSOR_MOVED);
	d.start();

	// A typed character changes the buffer AND moves the cursor, so both hear.
	d.tty.type("ab");
	d.loop.turn(0);
	EXPECT_EQ(d.loop.reactor_sends("typed"), 2u);
	EXPECT_EQ(d.loop.reactor_sends("moved"), 2u);
	EXPECT_EQ(typed.started, 1u);
	EXPECT_EQ(moved.started, 1u);

	// A cursor move reaches one slot and not the other.
	d.tty.type("\x1b[D");
	ASSERT_TRUE(d.turn_until([&] { return moved.started == 2u; }));
	EXPECT_EQ(d.loop.reactor_sends("typed"), 2u) << "the buffer did not change";
	EXPECT_EQ(d.loop.reactor_sends("moved"), 3u);
	EXPECT_EQ(typed.started, 1u);
}

// ===========================================================================
// The tick: a slice before AND after the UI part
// ===========================================================================

TEST(UiReactorFiber, BothReactorsGetASliceBeforeAndAfterADispatchedKeyInOneTurn) {
	// The owner's ordering, counted. Two reactors, each mid-walk when the turn
	// begins, so the leading tick gives each one a slice; the key is then read and
	// dispatched, which sends into both slots; and the trailing tick gives each
	// another. Two slices per reactor in one turn, with a dispatch between them.
	driven d;
	walker& one = d.reactor("one", LESH_EVENT_BUFFER_CHANGED, 50);
	walker& two = d.reactor("two", LESH_EVENT_BUFFER_CHANGED, 50);
	d.start();

	// Turn one puts both mid-walk: the fibers are spawned, the key is dispatched,
	// and the trailing tick starts each walk, which yields at its first poll.
	d.tty.type("a");
	d.loop.turn(0);
	const std::size_t one_before = d.loop.reactor_slices("one");
	const std::size_t two_before = d.loop.reactor_slices("two");
	ASSERT_EQ(one_before, 1u);
	ASSERT_EQ(two_before, 1u);
	ASSERT_EQ(one.gave_up, 0u);

	d.tty.type("b");
	d.loop.turn(0);

	// EXACTLY TWO MORE EACH: one before the dispatch, one after. Not "at least" -
	// a turn that ticked once would read 1 and a turn that looped until quiet would
	// read 50, and both are different designs from the one the record describes.
	EXPECT_EQ(d.loop.reactor_slices("one") - one_before, 2u);
	EXPECT_EQ(d.loop.reactor_slices("two") - two_before, 2u);
	// The dispatch happened BETWEEN them, which is what the abandon proves: the
	// leading slice ran under the old line and the trailing one saw the new send.
	EXPECT_EQ(buffer_of(d.loop), "ab");
	EXPECT_EQ(one.gave_up, 1u);
	EXPECT_EQ(two.gave_up, 1u);
	EXPECT_EQ(one.started, 2u);
	EXPECT_EQ(two.started, 2u);
}

TEST(UiReactorFiber, AKeystrokeArrivingMidWalkIsDispatchedBeforeTheWalkFinishes) {
	// THE POINT OF THE YIELD, and the property #201 had to give up for one step:
	// "a reactor that walks `$PATH` holds the keystroke it was computed for until
	// it returns". It does not any more. The walk below is a thousand units long;
	// eight keystrokes are typed one turn at a time, and every one of them reaches
	// the editor while a walk is still in flight.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 1000);
	d.start();

	std::string expected;
	for (char c : std::string_view{"abcdefgh"}) {
		const char key[2] = {c, '\0'};
		d.tty.type(key);
		d.loop.turn(0);
		expected.push_back(c);
		// The keystroke landed on THIS turn, with a walk unfinished throughout.
		EXPECT_EQ(buffer_of(d.loop), expected);
		EXPECT_EQ(probe.finished, 0u) << "a thousand units cannot have finished";
	}

	// Eight keystrokes, eight walks started and seven abandoned mid-way; the
	// eighth is still in flight, and nothing has been applied because nothing has
	// been allowed to finish.
	EXPECT_EQ(probe.started, 8u);
	EXPECT_EQ(probe.gave_up, 7u);
	EXPECT_EQ(d.loop.applied_batches(), 0u);
	EXPECT_EQ(d.loop.reactor_abandoned("probe"), 7u);
	// And the poll yielded every time it was asked, which is what gave the loop
	// the thread back between keystrokes.
	EXPECT_EQ(d.loop.reactor_yields("probe"), probe.polls);

	// Left alone, the last walk finishes - across many turns, one slice each.
	ASSERT_TRUE(d.turn_until([&] { return probe.finished == 1u; }, 4000));
	EXPECT_EQ(d.loop.applied_batches(), 1u);
	EXPECT_EQ(buffer_of(d.loop), "abcdefgh");
}

TEST(UiReactorFiber, ARunnableReactorMakesThePollTimeoutZero) {
	// "If no new keys arrived, tick them" is `poll(0)` between slices. A loop with
	// a walk in flight must not sit in `poll` waiting for a deadline it does not
	// have - it owes work.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 50);
	d.start();

	EXPECT_EQ(d.loop.poll_timeout_ms(), -1) << "nothing to do: block";
	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_TRUE(d.loop.scheduler().runnable(group_mask(fiber_group::emitters)));
	EXPECT_EQ(d.loop.poll_timeout_ms(), 0);

	ASSERT_TRUE(d.turn_until([&] { return probe.finished == 1u; }));
	EXPECT_EQ(d.loop.poll_timeout_ms(), -1) << "the walk is done: block again";
}

// ===========================================================================
// The phase, and dying at accept
// ===========================================================================

TEST(UiReactorFiber, AtAcceptTheGroupIsParkedAndTheDeadLinesEmissionIsNeverApplied) {
	// F-22, and the owner's "cancel - park, something like that". The emitters do
	// not die at accept; they are superseded and their group's bit goes down, so
	// nothing computes for a line that has already run and nothing it had computed
	// is applied.
	fake_shell shell;
	driven d;
	d.loop.attach_shell(shell);
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 500);
	d.start();

	d.tty.type("echo hi");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);
	ASSERT_EQ(probe.finished, 0u) << "the walk must still be in flight at accept";
	ASSERT_EQ(d.loop.applied_batches(), 0u);

	bool parked_during_execute = false;
	phase phase_during_execute = phase::editing;
	shell.on_execute = [&] {
		parked_during_execute =
			d.loop.scheduler().group_parked(group_index(fiber_group::emitters));
		phase_during_execute = d.loop.session_phase();
	};

	const std::optional<std::int32_t> status = d.loop.accept_current_line();
	ASSERT_TRUE(status.has_value());
	EXPECT_EQ(shell.executed, "echo hi");

	EXPECT_TRUE(parked_during_execute) << "the emitters group was runnable during a fork";
	EXPECT_EQ(phase_during_execute, phase::executing);
	// And back, with the group runnable again.
	EXPECT_EQ(d.loop.session_phase(), phase::editing);
	EXPECT_FALSE(d.loop.scheduler().group_parked(group_index(fiber_group::emitters)));

	// The dead line's walk abandons at its next poll and applies nothing.
	ASSERT_TRUE(d.turn_until([&] { return probe.gave_up == 1u; }));
	EXPECT_EQ(d.loop.applied_batches(), 0u)
		<< "an emission computed for the line that just ran was applied";
	EXPECT_EQ(d.loop.reactor_abandoned("probe"), 1u);
}

TEST(UiReactorFiber, AfterResumeTheNextLinesFirstSendIsReceived) {
	// The other half of "cancel, park": the fibers are ALIVE. Nothing was killed
	// at accept, so the next line's first notification finds a receiver.
	fake_shell shell;
	driven d;
	d.loop.attach_shell(shell);
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED);
	d.start();

	d.tty.type("first");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);
	ASSERT_EQ(d.loop.lanes(), 1u);

	ASSERT_TRUE(d.loop.accept_current_line().has_value());
	ASSERT_EQ(buffer_of(d.loop), "");

	d.tty.type("second");
	ASSERT_TRUE(d.turn_until([&] { return probe.finished >= 1u; }))
		<< "the next line's first send never reached the fiber";
	EXPECT_EQ(d.loop.lanes(), 1u) << "and it is the same fiber";
	EXPECT_EQ(probe.buffers.back(), "second");
	EXPECT_GE(d.loop.applied_batches(), 1u);
}

TEST(UiReactorFiber, QuiesceIsIdempotentAndTakesThePhaseWithIt) {
	// The phase half of the same #203 change: one bit, and the phase is written
	// from it rather than counted alongside it.
	driven d;
	d.start();

	EXPECT_EQ(d.loop.session_phase(), phase::editing);
	d.loop.quiesce();
	EXPECT_TRUE(d.loop.quiesced());
	EXPECT_EQ(d.loop.session_phase(), phase::executing);
	d.loop.assert_quiesced();
	d.loop.quiesce();
	EXPECT_EQ(d.loop.session_phase(), phase::executing) << "a second park changes nothing";
	d.loop.assert_quiesced();

	d.loop.resume_after_execution();
	EXPECT_FALSE(d.loop.quiesced());
	EXPECT_EQ(d.loop.session_phase(), phase::editing);
	EXPECT_FALSE(d.loop.scheduler().group_parked(group_index(fiber_group::emitters)));
}

TEST(UiReactorFiber, AQuiescedLoopIsSafeToForkThrough) {
	// #91's requirement, and since #202 it is a much smaller claim than it was:
	// there are no helper threads left, so a lesh process is single-threaded and a
	// child born here inherits no lock at all. What is still worth executing is
	// that the child can READ everything the parent had - a fiber's stack is an
	// ordinary anonymous mapping, and the scheduler's bookkeeping is ordinary
	// memory - so a `( )` subshell reading its inherited state is not a hazard.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 500);
	d.start();
	d.tty.type("a line");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);

	d.loop.quiesce();
	d.loop.assert_quiesced();

	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		const bool as_expected =
			d.loop.quiesced()
			&& d.loop.scheduler().group_parked(group_index(fiber_group::emitters))
			&& d.loop.lanes() == 1u
			&& d.loop.reactor_computes("probe") == 1u
			&& !d.loop.scheduler().runnable(group_mask(fiber_group::emitters));
		::_exit(as_expected ? 0 : 1);
	}

	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);
	d.loop.resume_after_execution();
}

// ===========================================================================
// Ownership (ADR-0007)
// ===========================================================================

TEST(UiReactorFiber, ALoopDestroyedWithAWalkInFlightOwnsNothingAfterwards) {
	// THE LEAK GATE IS THE ASSERTION, and this test exists because the hazard is
	// real: `~scheduler` unmaps a parked fiber's stack WITHOUT unwinding it, and a
	// compute's stack owns the snapshot's buffer - `run_reactor_here` moved it into
	// the token and has not yet moved it back. `~event_loop` therefore supersedes
	// every emitter and runs it out to its next poll first, and ADR-0007's expected
	// leak count is exactly zero with no suppression.
	//
	// THE LINE IS LONGER THAN A SHORT STRING so the buffer at risk is a heap
	// block: libc++ keeps 22 bytes inside the object, and a leak of nothing would
	// be no evidence at all.
	walker probe;
	probe.units = 500;
	{
		driven d;
		ASSERT_EQ(lesh_reactor_register(&d.reg, "probe", LESH_EVENT_BUFFER_CHANGED, &walk,
		                                &probe),
		          LESH_OK);
		d.start();
		d.tty.type("git log --oneline --graph --decorate --all | head -40");
		d.loop.turn(0);
		ASSERT_EQ(probe.started, 1u);
		ASSERT_EQ(probe.finished, 0u) << "the walk must be in flight at destruction";
		ASSERT_GT(probe.buffers.front().size(), 22u);
	}
	// The drain ran it out rather than leaving it suspended: the walk gave up.
	EXPECT_EQ(probe.gave_up, 1u);
	EXPECT_EQ(probe.finished, 0u);
}

TEST(UiReactorFiber, ALoopDestroyedWhileParkedStillDrainsItsEmitters) {
	// A loop torn down mid-execution - which is what an `exit` inside a command
	// is - has its emitters group parked. The drain resumes it first, because a
	// parked group's fibers are not runnable and a tick would skip exactly the
	// fibers that need running out.
	walker probe;
	probe.units = 500;
	{
		driven d;
		ASSERT_EQ(lesh_reactor_register(&d.reg, "probe", LESH_EVENT_BUFFER_CHANGED, &walk,
		                                &probe),
		          LESH_OK);
		d.start();
		d.tty.type("a line long enough to be a heap allocation of its own");
		d.loop.turn(0);
		ASSERT_EQ(probe.started, 1u);
		d.loop.quiesce();
		ASSERT_TRUE(d.loop.scheduler().group_parked(group_index(fiber_group::emitters)));
		// No resume. The destructor has to get them out anyway.
	}
	EXPECT_EQ(probe.gave_up, 1u);
}

TEST(UiReactorFiber, ALoopWithNoReactorsSpawnsNoFibersAndMapsNoStacks) {
	// The smallest loop is still a working editor, and it costs no fiber and no
	// half-megabyte mapping - which is what keeps `event_loop` cheap enough for the
	// hundred of them the unit suite builds.
	driven d;
	d.start();
	d.tty.type("hello");
	d.loop.turn(0);
	EXPECT_EQ(buffer_of(d.loop), "hello");
	EXPECT_EQ(d.loop.lanes(), 0u);
	EXPECT_EQ(d.loop.scheduler().fiber_count(), 0u);
	EXPECT_FALSE(d.loop.scheduler().runnable());
}

// ===========================================================================
// The drop rule is still the applier's
// ===========================================================================

TEST(UiReactorFiber, ABatchComputedAgainstAnOlderGenerationIsStillDropped) {
	// N-4, unchanged and in the same place: `apply_batch` decides, and the fiber
	// path goes through the same `take_batch` every other path does. The editor is
	// moved on underneath a walk WITHOUT a notification, which is a thing no real
	// keystroke does - and is exactly why the generation rule exists behind the
	// supersede rather than instead of it.
	driven d;
	walker& probe = d.reactor("probe", LESH_EVENT_BUFFER_CHANGED, 8);
	d.start();

	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_EQ(probe.started, 1u);
	ASSERT_EQ(probe.finished, 0u);

	d.loop.editor().gen.bump();
	ASSERT_TRUE(d.turn_until([&] { return probe.finished == 1u; }));

	EXPECT_EQ(d.loop.reactor_abandoned("probe"), 0u) << "nothing superseded it";
	EXPECT_EQ(d.loop.dropped_batches(), 1u) << "the generation rule dropped it";
	EXPECT_EQ(d.loop.applied_batches(), 0u);
	EXPECT_TRUE(d.loop.editor().marks.layers().empty());
}

// ===========================================================================
// Overlays on the fiber path (#270)
// ===========================================================================

namespace {

// Walks `units` yielding polls and then boxes the request's whole buffer as an
// overlay. It IGNORES what the poll answers, on purpose: a reactor that never
// gives up is the case where only the loop stands between a stale box and the
// screen.
struct boxer {
	std::string prefix;
	std::size_t units = 1;
	std::size_t finished = 0;
};

std::int32_t box_the_buffer(lesh_request* request, void* userdata) {
	auto& self = *static_cast<boxer*>(userdata);
	for (std::size_t unit = 0; unit < self.units; ++unit) {
		std::int32_t ignored = 0;
		(void)lesh_request_superseded(request, &ignored);
	}
	const std::string text = self.prefix + buffer_of(request);
	++self.finished;
	return lesh_emit_overlay(request, 0, text.data(), text.size(), LESH_STYLE_NONE);
}

// The wire with its escape sequences taken out, so a box row whose border and
// text wear different pens reads as the characters it shows.
std::string without_escapes(std::string_view wire) {
	std::string out;
	for (std::size_t i = 0; i < wire.size(); ++i) {
		if (wire[i] != '\x1b') {
			out.push_back(wire[i]);
			continue;
		}
		if (i + 1 < wire.size() && wire[i + 1] == '[') {
			i += 2;
			while (i < wire.size() && !(wire[i] >= '@' && wire[i] <= '~'))
				++i;
		}
	}
	return out;
}

std::string shown_on(const event_loop& loop) {
	const overlay_decoration* const shown = visible_overlay(loop.editor());
	return shown == nullptr ? std::string{} : std::string{shown->text};
}

} // namespace

TEST(UiReactorFiber, AnOverlayComputedForALineTheUserLeftNeverPaints) {
	// SUPERSESSION through the real loop: the box for `a` is computed in full -
	// the reactor ignores its poll - while the user types `b`, and it must
	// never be what the editor shows nor what reaches the terminal.
	boxer box{"", 8};
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "boxer", LESH_EVENT_BUFFER_CHANGED,
	                                &box_the_buffer, &box), LESH_OK);
	d.start();

	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_EQ(box.finished, 0u) << "an eight-unit walk cannot have finished in one slice";
	d.tty.type("b");

	std::string wire;
	const bool landed = d.turn_until([&] {
		EXPECT_NE(shown_on(d.loop), "a") << "the stale box was shown";
		wire += d.tty.painted();
		return shown_on(d.loop) == "ab";
	});
	ASSERT_TRUE(landed) << "the box for the line as it is never arrived";
	EXPECT_GE(box.finished, 2u);
	d.loop.turn(0);
	wire = without_escapes(wire + d.tty.painted());
	EXPECT_EQ(wire.find("│ a │"), std::string::npos) << "the stale box reached the wire: " << wire;
	EXPECT_NE(wire.find("│ ab │"), std::string::npos) << "the current box never painted: " << wire;
}

TEST(UiReactorFiber, TheLaterRegistrationsOverlayWinsWhicheverFiberFinishesFirst) {
	// PRIORITY through the real loop. The early registration walks longer, so
	// its batch lands LAST - and the late registration's box is still the one
	// on screen, because priority is registration order and not arrival.
	boxer early{"early:", 12};
	boxer late{"late:", 1};
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "early_box", LESH_EVENT_BUFFER_CHANGED,
	                                &box_the_buffer, &early), LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&d.reg, "late_box", LESH_EVENT_BUFFER_CHANGED,
	                                &box_the_buffer, &late), LESH_OK);
	d.start();

	d.tty.type("q");
	ASSERT_TRUE(d.turn_until([&] { return early.finished == 1u && late.finished == 1u; }));
	EXPECT_EQ(shown_on(d.loop), "late:q");
}

// A box while the whole buffer is exactly `lesh`; on any other line, nothing.
std::int32_t box_on_lesh(lesh_request* request, void*) {
	char bytes[4];
	std::size_t length = 0;
	std::size_t got = 0;
	if (lesh_request_buffer_length(request, &length) != LESH_OK || length != sizeof bytes
	    || lesh_request_buffer(request, bytes, sizeof bytes, &got) != LESH_OK
	    || std::string_view{bytes, got} != "lesh")
		return LESH_OK;
	return lesh_emit_overlay(request, 0, "sample-box", 10, LESH_STYLE_NONE);
}

TEST(UiReactorFiber, ABoxShowsOverTheRealLoopAndOneMoreKeyTakesItAway) {
	// A producer on its own fiber: the whole buffer `lesh` shows its box, and the next keystroke
	// takes it off the screen on that keystroke's own paint - before the
	// reactor has even answered - because the box is bound to the generation.
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "box_on_lesh", LESH_EVENT_BUFFER_CHANGED,
	                                &box_on_lesh, nullptr), LESH_OK);
	d.start();

	d.tty.type("lesh");
	ASSERT_TRUE(d.turn_until([&] { return shown_on(d.loop) == "sample-box"; }))
		<< "the box never showed; buffer=" << buffer_of(d.loop);
	d.loop.turn(0);
	const std::string wire = d.tty.painted();
	EXPECT_NE(wire.find("sample-box"), std::string::npos) << wire;

	d.tty.type("x");
	ASSERT_TRUE(d.turn_until([&] { return buffer_of(d.loop) == "leshx"; }));
	EXPECT_EQ(visible_overlay(d.loop.editor()), nullptr);
	ASSERT_TRUE(d.turn_until([&] { return !d.loop.scheduler().runnable(); }));
	EXPECT_EQ(visible_overlay(d.loop.editor()), nullptr) << "the reactor's answer brought it back";
}

// ===========================================================================
// Reruns: `lesh_request_wake_in` and `lesh_reactor_wake` (#424)
// ===========================================================================

namespace {

// A reactor that asks to run again `frames_left` more times, `ask_ticks` out,
// and records what every compute was told.
struct animator {
	std::size_t frames_left = 0;
	std::uint64_t ask_ticks = 1;
	std::vector<std::uint32_t> kinds;
	std::vector<std::uint64_t> ticks;
};

std::int32_t animate(lesh_request* request, void* userdata) {
	auto& self = *static_cast<animator*>(userdata);
	std::uint32_t kind = 0;
	lesh_request_event_kind(request, &kind);
	self.kinds.push_back(kind);
	std::uint64_t tick = 0;
	lesh_request_tick(request, &tick);
	self.ticks.push_back(tick);
	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	if (length > 0)
		lesh_emit_span(request, 0, length, LESH_STYLE_NONE + 1);
	// An empty line is not animated: what the line's end leaves behind asks for
	// nothing, so a test can tell a rerun for the dead line from one it caused.
	if (self.frames_left > 0 && length > 0) {
		--self.frames_left;
		lesh_request_wake_in(request, self.ask_ticks);
	}
	return LESH_OK;
}

// Turns that WAIT for the loop's own deadline, capped so a test that would
// otherwise block for ever on a fake terminal fails instead.
template <typename Predicate>
bool turn_waiting_until(event_loop& loop, Predicate predicate, int budget = 100) {
	for (int i = 0; i < budget; ++i) {
		if (predicate())
			return true;
		int timeout = loop.poll_timeout_ms();
		if (timeout < 0 || timeout > 50)
			timeout = 50;
		loop.turn(timeout);
	}
	return predicate();
}

// A reactor that paints the whole line in one style after `units` polls.
struct painter {
	std::uint32_t style = 0;
	std::size_t units = 1;
	std::size_t finished = 0;
};

std::int32_t paint_after_a_walk(lesh_request* request, void* userdata) {
	auto& self = *static_cast<painter*>(userdata);
	for (std::size_t unit = 0; unit < self.units; ++unit) {
		std::int32_t superseded = 0;
		lesh_request_superseded(request, &superseded);
		if (superseded != 0)
			return LESH_ERR_SUPERSEDED;
	}
	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	lesh_emit_span(request, 0, length, self.style);
	++self.finished;
	return LESH_OK;
}

} // namespace

TEST(UiReactorFiber, AReactorThatAsksAgainRunsAgainOnTheSameLineWithTheTimerEvent) {
	animator anim;
	anim.frames_left = 3;
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "anim", LESH_EVENT_BUFFER_CHANGED, &animate, &anim),
	          LESH_OK);
	d.start();

	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_EQ(anim.kinds.size(), 1u);
	EXPECT_EQ(anim.kinds[0] & LESH_EVENT_BUFFER_CHANGED, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_NE(anim.ticks[0], 0u) << "the loop stamps the virtual clock on every request";
	EXPECT_NE(d.loop.reactor_wake_deadline(), 0u);
	EXPECT_GE(d.loop.poll_timeout_ms(), 0) << "a pending rerun is a deadline the poll waits on";

	ASSERT_TRUE(turn_waiting_until(d.loop, [&] { return anim.kinds.size() == 4u; }));
	EXPECT_EQ(d.loop.reactor_reruns("anim"), 3u);
	for (std::size_t i = 1; i < anim.kinds.size(); ++i) {
		EXPECT_EQ(anim.kinds[i], LESH_EVENT_TIMER) << "rerun " << i;
		EXPECT_GT(anim.ticks[i], anim.ticks[i - 1]) << "a rerun runs on a later tick";
	}

	// It stopped asking, and a reactor that asks nothing costs no wakeup.
	ASSERT_TRUE(d.turn_until([&] { return !d.loop.scheduler().runnable(); }));
	EXPECT_EQ(d.loop.reactor_wake_deadline(), 0u);
	EXPECT_EQ(d.loop.reactor_wake_at("anim"), 0u);
	EXPECT_EQ(d.loop.poll_timeout_ms(), -1);
	EXPECT_EQ(buffer_of(d.loop), "a") << "the same line throughout";
}

TEST(UiReactorFiber, AKeystrokeReplacesThePendingRerunAndTheNextComputeAsksAfresh) {
	animator anim;
	anim.frames_left = 1;
	anim.ask_ticks = 1000;  // ten seconds: the keystroke must come first
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "anim", LESH_EVENT_BUFFER_CHANGED, &animate, &anim),
	          LESH_OK);
	d.start();

	d.tty.type("a");
	d.loop.turn(0);
	ASSERT_NE(d.loop.reactor_wake_at("anim"), 0u);
	ASSERT_NE(d.loop.reactor_wake_deadline(), 0u);

	// The compute the keystroke starts asks nothing, and nothing is left pending.
	d.tty.type("b");
	ASSERT_TRUE(d.turn_until(
		[&] { return anim.kinds.size() == 2u && !d.loop.scheduler().runnable(); }));
	EXPECT_EQ(anim.kinds[1] & LESH_EVENT_BUFFER_CHANGED, LESH_EVENT_BUFFER_CHANGED);
	EXPECT_EQ(d.loop.reactor_wake_at("anim"), 0u);
	EXPECT_EQ(d.loop.reactor_wake_deadline(), 0u);
	EXPECT_EQ(d.loop.poll_timeout_ms(), -1);
	EXPECT_EQ(d.loop.reactor_reruns("anim"), 0u);
}

TEST(UiReactorFiber, AcceptDropsThePendingRerunAndAWakeDuringTheCommandWaitsForThePrompt) {
	fake_shell shell;
	animator anim;
	anim.frames_left = 100;
	driven d;
	d.loop.attach_shell(shell);
	ASSERT_EQ(lesh_reactor_register(&d.reg, "anim", LESH_EVENT_BUFFER_CHANGED, &animate, &anim),
	          LESH_OK);
	d.start();

	d.tty.type("echo");
	d.loop.turn(0);
	ASSERT_NE(d.loop.reactor_wake_deadline(), 0u);

	// The poll timeout is not asked here: inside `execute` the execution fiber
	// is the one running, and that alone makes it zero.
	std::uint64_t deadline_during = 1;
	std::uint64_t deadline_after_wake = 1;
	std::size_t computes_during = 0;
	shell.on_execute = [&] {
		deadline_during = d.loop.reactor_wake_deadline();
		computes_during = anim.kinds.size();
		EXPECT_EQ(lesh_reactor_wake(&d.reg, "anim"), LESH_OK);
		deadline_after_wake = d.loop.reactor_wake_deadline();
	};
	const std::size_t computes_before = anim.kinds.size();
	ASSERT_TRUE(d.loop.accept_current_line().has_value());

	EXPECT_EQ(deadline_during, 0u) << "the dead line's rerun outlived its accept";
	EXPECT_EQ(deadline_after_wake, 0u) << "a wake during a command was taken before the prompt";
	EXPECT_EQ(d.loop.reactor_reruns("anim"), 0u);
	EXPECT_EQ(computes_during, computes_before);

	// At the prompt the wake asked during the command runs, once, on the new
	// (empty) line - and the dead line's animation never comes back.
	ASSERT_TRUE(turn_waiting_until(d.loop, [&] { return d.loop.reactor_reruns("anim") == 1u; }));
	EXPECT_EQ(anim.kinds.back(), LESH_EVENT_TIMER);
	for (int i = 0; i < 3; ++i) {
		::usleep(20000);
		d.loop.turn(0);
	}
	EXPECT_EQ(d.loop.reactor_reruns("anim"), 1u);
	EXPECT_EQ(d.loop.reactor_wake_deadline(), 0u);
}

TEST(UiReactorFiber, AWakeRunsAReactorThatAskedNothingOnceWithTheTimerEvent) {
	animator anim;
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "anim", LESH_EVENT_BUFFER_CHANGED, &animate, &anim),
	          LESH_OK);
	d.start();
	d.tty.type("x");
	ASSERT_TRUE(d.turn_until(
		[&] { return anim.kinds.size() == 1u && !d.loop.scheduler().runnable(); }));
	EXPECT_EQ(d.loop.poll_timeout_ms(), -1);

	EXPECT_EQ(lesh_reactor_wake(&d.reg, "anim"), LESH_OK);
	EXPECT_EQ(lesh_reactor_wake(&d.reg, "anim"), LESH_OK) << "twice before the loop looks";
	EXPECT_EQ(d.loop.poll_timeout_ms(), 0) << "a wake not yet taken is work for this turn";
	d.loop.turn(0);
	ASSERT_EQ(anim.kinds.size(), 2u) << "two wakes are one rerun";
	EXPECT_EQ(anim.kinds[1], LESH_EVENT_TIMER);
	EXPECT_EQ(d.loop.reactor_reruns("anim"), 1u);
	ASSERT_TRUE(d.turn_until([&] { return !d.loop.scheduler().runnable(); }));
	EXPECT_EQ(d.loop.poll_timeout_ms(), -1);

	EXPECT_EQ(lesh_reactor_wake(&d.reg, "nobody"), LESH_ERR_NOTFOUND);
}

TEST(UiReactorFiber, TheLaterRegistrationsSpanWinsWhicheverBatchLandsFirst) {
	// #424's paint order through the real loop. The early registration walks
	// longer, so its batch lands LAST - and the late registration's span is
	// still the one painted, because layers are ranked, not stacked by arrival.
	painter early{1, 12};
	painter late{2, 1};
	driven d;
	ASSERT_EQ(lesh_reactor_register(&d.reg, "early_paint", LESH_EVENT_BUFFER_CHANGED,
	                                &paint_after_a_walk, &early),
	          LESH_OK);
	ASSERT_EQ(lesh_reactor_register(&d.reg, "late_paint", LESH_EVENT_BUFFER_CHANGED,
	                                &paint_after_a_walk, &late),
	          LESH_OK);
	d.start();

	d.tty.type("q");
	ASSERT_TRUE(d.turn_until([&] { return early.finished == 1u && late.finished == 1u; }));
	ASSERT_EQ(d.loop.editor().marks.spans().size(), 1u);
	EXPECT_EQ(d.loop.editor().marks.spans()[0].style_id, 2u)
		<< "the earlier registration's late batch painted over the later one";

	// A paint priority puts the early one above, whatever the order of arrival.
	ASSERT_EQ(lesh_reactor_set_paint_priority(&d.reg, "early_paint", 1), LESH_OK);
	std::int32_t read_back = 0;
	ASSERT_EQ(lesh_reactor_paint_priority(&d.reg, "early_paint", &read_back), LESH_OK);
	EXPECT_EQ(read_back, 1);
	d.tty.type("r");
	ASSERT_TRUE(d.turn_until([&] { return early.finished == 2u && late.finished == 2u; }));
	ASSERT_EQ(d.loop.editor().marks.spans().size(), 1u);
	EXPECT_EQ(d.loop.editor().marks.spans()[0].style_id, 1u);
	EXPECT_EQ(lesh_reactor_set_paint_priority(&d.reg, "nobody", 1), LESH_ERR_NOTFOUND);
}

TEST(UiReactorFiber, AnAcceptedLineIsNotLeftToAHeldBackHighlighter) {
	// #462. Both reactors have answered "a" and are held in the middle of a later
	// text when the line is accepted. The highlighter is run to its end for the
	// final text before the last frame; the other one is not waited for, and what
	// it said about "a" is gone.
	fake_shell shell;
	driven d;
	d.loop.attach_shell(shell);
	walker& highlighter = d.reactor("highlighter", LESH_EVENT_BUFFER_CHANGED);
	walker& other = d.reactor("other", LESH_EVENT_BUFFER_CHANGED);
	d.start();
	d.tty.type("a");
	ASSERT_TRUE(d.turn_until([&] { return d.loop.applied_batches() == 2u; }));

	highlighter.units = 1000;
	other.units = 1000;
	d.tty.type("b");
	d.loop.turn(0);
	ASSERT_EQ(highlighter.started, 2u);
	ASSERT_EQ(highlighter.finished, 1u) << "it must be held for this to be the case under test";
	d.tty.type("c");
	d.loop.turn(0);
	ASSERT_EQ(highlighter.finished, 1u);

	std::vector<std::string> said;
	shell.on_execute = [&] {
		for (const auto& layer : d.loop.editor().marks.layers())
			for (const auto& span : layer.spans)
				said.push_back(std::string{std::string_view{layer.reactor}} + ":"
				               + std::to_string(span.end));
	};
	ASSERT_TRUE(d.loop.accept_current_line().has_value());
	EXPECT_EQ(shell.executed, "abc");
	EXPECT_EQ(said, std::vector<std::string>{"highlighter:3"});
	EXPECT_EQ(highlighter.buffers.back(), "abc");
	EXPECT_EQ(other.finished, 1u);
}

TEST(UiReactorFiber, ACommandNobodyMayAskAboutStaysPlainInTheLastFrame) {
	// #462: not known is not "no such command", which is red.
	class slow_disk final : public lesh::leshper::host {
	public:
		[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
			++asked;
			return LESH_COMMAND_EXTERNAL;
		}
		[[nodiscard]] bool classify_command_at_once(std::string_view name,
		                                            std::uint32_t& kind) const override {
			kind = LESH_COMMAND_UNKNOWN;
			return name != "far";
		}
		[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
			return false;
		}
		mutable int asked = 0;
	};
	fake_shell shell;
	slow_disk disk;
	owned_highlighter highlighter;
	driven d;
	d.loop.attach_shell(shell, &disk);
	ASSERT_EQ(register_reactors(d.reg, highlighter.get()), 1u);
	d.start();
	d.tty.type("far 'x'; near");
	d.loop.turn(0);
	ASSERT_EQ(d.loop.applied_batches(), 0u) << "it yields at its first poll, and is held there";

	std::vector<std::string> said;
	shell.on_execute = [&] {
		for (const auto& span : d.loop.editor().marks.spans()) {
			char name[64];
			std::size_t length = 0;
			ASSERT_EQ(lesh_style_name(&d.reg, span.style_id, name, sizeof name, &length), LESH_OK);
			said.push_back(std::to_string(span.start) + "-" + std::to_string(span.end) + " "
			               + std::string{name, length});
		}
	};
	ASSERT_TRUE(d.loop.accept_current_line().has_value());
	EXPECT_EQ(said, (std::vector<std::string>{"4-7 string.single", "9-13 command.unknown"}));
	EXPECT_EQ(disk.asked, 0);
}
