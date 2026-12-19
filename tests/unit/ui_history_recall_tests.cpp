#include "ui/history/store.h"

#include "ui/editor_host.h"
#include "ui/history/blob.h"
#include "ui/history/locking.h"
#include "ui/history_search.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <poll.h>

using namespace lesh::ui::history;

// UP/DOWN'S WALK, FROM THE HOST'S SIDE (#253).
//
// The editor asks for the Nth entry of a walk; the host answers from ONE
// snapshot taken at the walk's first question and held until the line is
// edited or accepted. What is asserted here is that hold - a sibling's append
// that lands mid-walk is invisible to it and visible to the next one - that the
// order is #248's (own first) because it is literally the merge walk's, and that
// a step costs an entry rather than a store.

namespace {

void run_command(store& storage, std::string_view cmd) {
	if (storage.add(cmd, "/tmp") == add_status::rejected)
		return;
	storage.resolve_pending(0);
}

[[nodiscard]] open_report open_quietly(store& storage, const std::string& directory) {
	storage.set_automatic_vacuum(false);
	return storage.open(directory);
}

[[nodiscard]] std::vector<std::string> walk(const store& storage) {
	std::vector<std::string> out;
	static_cast<const lesh::ui::history_source&>(storage).for_each_newest_first(
		[&out](std::string_view entry) {
			out.emplace_back(entry);
			return true;
		});
	return out;
}

[[nodiscard]] std::vector<std::string> drain_cursor(lesh::ui::history_cursor& cursor) {
	std::vector<std::string> out;
	std::string_view entry;
	while (cursor.next(entry))
		out.emplace_back(entry);
	return out;
}

[[nodiscard]] bool contains(const std::vector<std::string>& in, std::string_view cmd) {
	for (const std::string& one : in)
		if (one == cmd)
			return true;
	return false;
}

[[nodiscard]] bool drain_until(store& storage, const std::function<bool()>& done) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (std::chrono::steady_clock::now() < deadline) {
		if (done())
			return true;
		struct ::pollfd waiting {};
		waiting.fd = storage.watch_fd();
		waiting.events = POLLIN;
		if (::poll(&waiting, 1, 20) > 0 && (waiting.revents & POLLIN) != 0)
			storage.drain_watch();
	}
	return done();
}

// The host's answer as text, or "<none>".
[[nodiscard]] std::string ask(lesh::ui::editor_host& host, std::size_t index, bool fresh) {
	lesh::leshper::history_entry answer{};
	if (!host.carry_out(lesh::leshper::want_history{{}, index, fresh}, answer))
		return "<none>";
	return std::string{answer.text, answer.length};
}

// A `history.data` of `count` records from three other sessions, newest first,
// written the way #248's bench writes its 100k: straight through `blob_writer`.
void write_blob(const std::string& dir, std::size_t count) {
	std::vector<std::string> cmds;
	cmds.reserve(count);
	for (std::size_t at = 0; at < count; ++at)
		cmds.push_back("cmd-" + std::to_string(at % 3) + "-" + std::to_string(at));
	std::vector<record> records;
	records.reserve(count);
	for (std::size_t at = 0; at < count; ++at)
		records.push_back(record{
			.cmd = {reinterpret_cast<const std::byte*>(cmds[at].data()), cmds[at].size()},
			.when = 1'700'000'000 + (count - at),
			.cwd = {},
			.exit_code = 0,
			.session_id = 1000 + at % 3,
		});
	blob_writer writer;
	const std::span<const std::byte> bytes = writer.build(records);
	std::ofstream out{dir + "/history.data", std::ios::binary | std::ios::trunc};
	out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

class walk_fixture : public ::testing::Test {
protected:
	void SetUp() override {
		test_hooks::reset_locking_state();
		test_hooks::set_now_override(_clock);
	}
	void TearDown() override {
		test_hooks::clear_now_override();
		test_hooks::reset_locking_state();
	}
	void tick() { test_hooks::set_now_override(++_clock); }

	lesh::testing::temp_path _temp;
	std::uint64_t _clock = 1'700'000'000;
};

class UiHistoryRecall : public walk_fixture {};

} // namespace

TEST_F(UiHistoryRecall, TheCursorYieldsExactlyTheMergeWalk) {
	// One stepping function under both, so this is the regression net for the
	// day someone gives one of them a tier the other does not have: every tier
	// is populated - own since the vacuum, own archive, sibling log, blob.
	const std::string dir = _temp.dir();
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);

	run_command(sibling, "theirs, vacuumed");
	tick();
	run_command(mine, "mine, archived");
	tick();
	ASSERT_EQ(mine.vacuum_now().status, vacuum_status::renamed);
	run_command(mine, "mine, live");
	tick();
	run_command(sibling, "theirs, logged");
	tick();
	run_command(sibling, "mine, live");   // a duplicate: shows once, as ours
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "theirs, logged"); }));

	const std::vector<std::string> expected = walk(mine);
	EXPECT_EQ(expected, (std::vector<std::string>{"mine, live", "mine, archived",
	                                              "theirs, logged", "theirs, vacuumed"}));
	const lesh::tl::unique<lesh::ui::history_cursor> cursor = mine.open_cursor();
	EXPECT_EQ(drain_cursor(*cursor), expected);
}

TEST_F(UiHistoryRecall, ASiblingsAppendMidWalkDoesNotShiftTheHeldWalk) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);

	run_command(sibling, "theirs, before");
	tick();
	run_command(mine, "mine, one");
	tick();
	run_command(mine, "mine, two");
	ASSERT_TRUE(drain_until(mine, [&] { return walk(mine).size() == 3; }));

	lesh::ui::editor_host host;
	host.set_history(&mine);
	EXPECT_EQ(ask(host, 1, true), "mine, two");

	// MID-WALK, the other terminal runs something and this store ingests it -
	// the live walk the autosuggester reads has it at once.
	tick();
	run_command(sibling, "theirs, during");
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "theirs, during"); }));

	EXPECT_EQ(ask(host, 2, false), "mine, one");
	EXPECT_EQ(ask(host, 3, false), "theirs, before") << "the held walk was shifted by an arrival";
	EXPECT_EQ(ask(host, 4, false), "<none>");
	EXPECT_EQ(ask(host, 1, false), "mine, two") << "Down re-reads the held snapshot";

	// The NEXT walk is a new snapshot and has it, after our own.
	EXPECT_EQ(ask(host, 1, true), "mine, two");
	EXPECT_EQ(ask(host, 2, false), "mine, one");
	EXPECT_EQ(ask(host, 3, false), "theirs, during");
	EXPECT_EQ(ask(host, 4, false), "theirs, before");
}

TEST_F(UiHistoryRecall, OwnCommandsComeFirstEvenWhenASiblingsAreNewer) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);

	run_command(mine, "mine");
	tick();
	run_command(sibling, "theirs, newer");
	ASSERT_TRUE(drain_until(mine, [&] { return walk(mine).size() == 2; }));

	lesh::ui::editor_host host;
	host.set_history(&mine);
	EXPECT_EQ(ask(host, 1, true), "mine");
	EXPECT_EQ(ask(host, 2, false), "theirs, newer");
}

TEST_F(UiHistoryRecall, AStepPullsOneEntryNotTheStore) {
	// The cost rule: an Up must not walk the whole store. Twenty thousand blob
	// records, ten Ups, and the host has pulled exactly ten entries from its
	// cursor; a Down pulls none.
	const std::string dir = _temp.dir();
	write_blob(dir, 20'000);
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	run_command(mine, "mine");

	lesh::ui::editor_host host;
	host.set_history(&mine);
	EXPECT_EQ(ask(host, 1, true), "mine");
	for (std::size_t index = 2; index <= 10; ++index)
		EXPECT_NE(ask(host, index, false), "<none>");
	EXPECT_EQ(host.history_entries_walked(), 10u);
	EXPECT_EQ(ask(host, 3, false), "cmd-1-1");
	EXPECT_EQ(host.history_entries_walked(), 10u) << "a Down walked the cursor";
}

TEST_F(UiHistoryRecall, EndingTheWalkDropsTheSnapshotAndTheNextQuestionOpensOne) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	run_command(mine, "one");

	lesh::ui::editor_host host;
	host.set_history(&mine);
	EXPECT_EQ(ask(host, 1, true), "one");
	host.end_history_walk();
	EXPECT_EQ(host.history_entries_walked(), 0u);
	tick();
	run_command(mine, "two");
	// Not fresh, and no walk held: the session dropped it at accept while the
	// editor still thought it was walking. A new snapshot, not nothing.
	EXPECT_EQ(ask(host, 1, false), "two");
}

TEST_F(UiHistoryRecall, AHostWithNoHistoryAnswersNothing) {
	lesh::ui::editor_host host;
	EXPECT_EQ(ask(host, 1, true), "<none>");
}

TEST_F(UiHistoryRecall, TheSeamEndToEndUpThroughTheEditorIntoTheStoreAndBack) {
	// The real pair: leshper's `up_line_or_history` raising `want_history`, and
	// `editor_host` answering it from a store - no loop, no terminal.
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	run_command(mine, "echo older");
	tick();
	run_command(mine, "echo newer");

	lesh::ui::editor_host host;
	host.set_history(&mine);
	lesh::leshper::state s;
	lesh::leshper::context_of(s).actions().host = &host;
	for (const char byte : std::string_view{"draft"})
		(void)lesh::leshper::step(s, lesh::leshper::key_event::of(static_cast<char32_t>(byte)));

	const auto press = [&](lesh::leshper::named_key key) {
		(void)lesh::leshper::step(s, lesh::leshper::key_event::of(key));
	};
	press(lesh::leshper::named_key::up);
	EXPECT_EQ(s.buffer.text(), "echo newer");
	press(lesh::leshper::named_key::up);
	EXPECT_EQ(s.buffer.text(), "echo older");
	press(lesh::leshper::named_key::down);
	press(lesh::leshper::named_key::down);
	EXPECT_EQ(s.buffer.text(), "draft");
	EXPECT_EQ(host.history_entries_walked(), 2u);
}

TEST(UiHistoryRecallDefault, AnyHistorySourceGetsACopiedCursorWithoutConsecutiveDuplicates) {
	// The A-13 override point: a provider that is not the store still walks,
	// through the default cursor - one snapshot, copied.
	lesh::ui::vector_history_source source{{"a", "b", "b", "c"}};
	const lesh::tl::unique<lesh::ui::history_cursor> cursor = source.open_cursor();
	source.append("d");   // after the snapshot: not in it
	EXPECT_EQ(drain_cursor(*cursor), (std::vector<std::string>{"c", "b", "a"}));
}
