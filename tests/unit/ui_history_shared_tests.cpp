#include "ui/history/store.h"

#include "ui/history/locking.h"
#include "ui/history_search.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace lesh::ui::history;

// SHARED HISTORY (#248): another session's commands reach this one as they are
// written, and rank AFTER this session's own (the owner's decision, 2026-12-16).
//
// Two mechanisms, tested apart:
//
//   INGESTION. The log is in the store's watch beside the directory, so a
//   sibling's append wakes `drain_watch`, which reads only the bytes past the
//   last frame it took - and re-reads from zero when a vacuum truncated or
//   replaced the log. `log_bytes_read` and `log_rereads` are how "only the
//   tail" and "re-opened" are asserted rather than inferred from a walk.
//
//   RANKING. The walk is own tiers (since the last vacuum, then the archive a
//   vacuum moved them to) before every other session's (log, then blob). A
//   command line shows once, at its highest-ranked occurrence. The clock is
//   injected so that "the sibling's is newer" is a fact of the test and not of
//   the scheduler.

namespace {

[[nodiscard]] std::vector<std::string> walk(const store& storage) {
	std::vector<std::string> out;
	static_cast<const lesh::ui::history_source&>(storage).for_each_newest_first(
		[&out](std::string_view entry) {
			out.emplace_back(entry);
			return true;
		});
	return out;
}

struct seen_entry {
	std::string cmd;
	merged_entry::origin from;
	std::uint64_t session_id;
};

[[nodiscard]] std::vector<seen_entry> walk_merged(const store& storage) {
	std::vector<seen_entry> out;
	storage.for_each_merged_newest_first([&out](const merged_entry& one) {
		out.push_back(seen_entry{
			std::string{reinterpret_cast<const char*>(one.what.cmd.data()), one.what.cmd.size()},
			one.from, one.what.session_id});
		return true;
	});
	return out;
}

void run_command(store& storage, std::string_view cmd) {
	if (storage.add(cmd, "/tmp") == add_status::rejected)
		return;
	storage.resolve_pending(0);
}

[[nodiscard]] open_report open_quietly(store& storage, const std::string& directory) {
	storage.set_automatic_vacuum(false);
	return storage.open(directory);
}

[[nodiscard]] std::uint64_t size_of(const std::string& path) {
	struct ::stat info {};
	return ::stat(path.c_str(), &info) == 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
}

// Polls and drains `storage`'s watch until `done()` holds or the budget runs
// out. A loop because the kernel owes the event, not the moment, and because a
// sibling's vacuum wakes the directory watch for its temp file before the
// rename that matters.
[[nodiscard]] bool drain_until(store& storage, const std::function<bool()>& done,
                               int budget_ms = 5000) {
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::milliseconds{budget_ms};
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

// Drains whatever is queued right now, without waiting for more.
void drain_pending(store& storage) {
	for (int round = 0; round < 8; ++round) {
		struct ::pollfd waiting {};
		waiting.fd = storage.watch_fd();
		waiting.events = POLLIN;
		if (::poll(&waiting, 1, 0) <= 0 || (waiting.revents & POLLIN) == 0)
			return;
		storage.drain_watch();
	}
}

[[nodiscard]] bool contains(const std::vector<std::string>& in, std::string_view cmd) {
	for (const std::string& one : in) {
		if (one == cmd)
			return true;
	}
	return false;
}

class shared_fixture : public ::testing::Test {
protected:
	void SetUp() override {
		test_hooks::reset_locking_state();
		test_hooks::set_now_override(_clock);
	}
	void TearDown() override {
		test_hooks::clear_now_override();
		test_hooks::reset_locking_state();
	}

	// Moves the injected clock forward one second.
	void tick() { test_hooks::set_now_override(++_clock); }

	lesh::testing::temp_path _temp;
	std::uint64_t _clock = 1'700'000'000;
};

class UiHistorySharedIngest : public shared_fixture {};
class UiHistorySharedRanking : public shared_fixture {};

} // namespace

// ===========================================================================
// Ingestion
// ===========================================================================

TEST_F(UiHistorySharedIngest, ASiblingsAppendReachesThisStoreThroughTheDrain) {
	const std::string dir = _temp.dir();
	store mine;
	const open_report report = open_quietly(mine, dir);
	ASSERT_TRUE(report.watching);
	ASSERT_TRUE(report.log_watched) << "the log is not in the watch, so nothing below can fire";

	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);
	run_command(sibling, "typed in the other terminal");

	// NO WRITE ON THIS SIDE and no reload: the frame arrives by the log watch
	// alone, as a tail read.
	const std::size_t rereads = mine.log_rereads();
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "typed in the other terminal"); }))
		<< "the sibling's append never reached this store";
	EXPECT_EQ(mine.log_rereads(), rereads) << "a plain append re-read the whole log";
	EXPECT_EQ(mine.reloads(), 0u);
	EXPECT_EQ(mine.session_items(), 0u);
}

TEST_F(UiHistorySharedIngest, OnlyTheTailIsRead) {
	const std::string dir = _temp.dir();
	const std::string log = dir + "/history.new.log";

	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);
	for (int at = 0; at < 20; ++at)
		run_command(sibling, "earlier command " + std::to_string(at));

	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	const std::uint64_t at_open = size_of(log);
	EXPECT_EQ(mine.log_bytes_read(), at_open) << "open reads the log once, whole";

	run_command(sibling, "the newest one");
	const std::uint64_t grown = size_of(log);
	ASSERT_GT(grown, at_open);
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "the newest one"); }));

	// THE ASSERTION: the bytes read since open are exactly the bytes appended.
	EXPECT_EQ(mine.log_bytes_read(), grown)
		<< "the drain read " << (mine.log_bytes_read() - at_open) << " bytes for a "
		<< (grown - at_open) << "-byte append";
	EXPECT_EQ(walk(mine).size(), 21u);
	EXPECT_EQ(walk(mine).front(), "the newest one");
}

TEST_F(UiHistorySharedIngest, ADrainWithNothingNewPublishesNothing) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	run_command(mine, "mine");
	// Our own append wakes our own watch. It is read past (the offset has to
	// move) and is NOT a second copy in the log tier.
	drain_pending(mine);
	const std::vector<seen_entry> seen = walk_merged(mine);
	ASSERT_EQ(seen.size(), 1u);
	EXPECT_EQ(seen[0].from, merged_entry::origin::session);

	const std::size_t read_before = mine.log_bytes_read();
	const std::size_t rereads_before = mine.log_rereads();
	mine.drain_watch();  // nothing queued: the early-out
	EXPECT_EQ(mine.log_bytes_read(), read_before);
	EXPECT_EQ(mine.log_rereads(), rereads_before);
}

TEST_F(UiHistorySharedIngest, ASiblingsVacuumReopensTheLog) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);

	run_command(sibling, "before the vacuum");
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "before the vacuum"); }));

	// The sibling's vacuum folds the log into the blob and TRUNCATES it; then
	// it appends again, into the log at offset zero - behind our old offset.
	ASSERT_EQ(sibling.vacuum_now().status, vacuum_status::renamed);
	run_command(sibling, "after the vacuum");

	const std::size_t rereads = mine.log_rereads();
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "after the vacuum"); }))
		<< "a frame written behind the old offset was never read";
	EXPECT_GT(mine.log_rereads(), rereads) << "the truncation did not re-open the log";
	EXPECT_EQ(walk(mine), (std::vector<std::string>{"after the vacuum", "before the vacuum"}));
}

TEST_F(UiHistorySharedIngest, AReplacedLogIsReopened) {
	const std::string dir = _temp.dir();
	const std::string log = dir + "/history.new.log";
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);

	// The log's NAME now means another inode; the sibling writes there.
	ASSERT_EQ(::unlink(log.c_str()), 0);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_writable);
	run_command(sibling, "into the new inode");

	const std::size_t rereads = mine.log_rereads();
	ASSERT_TRUE(drain_until(mine, [&] { return contains(walk(mine), "into the new inode"); }));
	EXPECT_GT(mine.log_rereads(), rereads);
}

// ===========================================================================
// Ranking - own session first, then others by recency
// ===========================================================================

TEST_F(UiHistorySharedRanking, OwnCommandsComeBeforeANewerSiblingsCommands) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_watched);

	run_command(mine, "mine, older");
	tick();
	run_command(sibling, "theirs, one");
	tick();
	run_command(sibling, "theirs, two");

	ASSERT_TRUE(drain_until(mine, [&] { return walk(mine).size() == 3; }));
	EXPECT_EQ(walk(mine),
	          (std::vector<std::string>{"mine, older", "theirs, two", "theirs, one"}));

	// And the same rule from the other side: the sibling's own first.
	ASSERT_TRUE(drain_until(sibling, [&] { return walk(sibling).size() == 3; }));
	EXPECT_EQ(walk(sibling),
	          (std::vector<std::string>{"theirs, two", "theirs, one", "mine, older"}));
}

TEST_F(UiHistorySharedRanking, OwnCommandsKeepTheirPlaceAfterAVacuum) {
	// The hole the own archive closes: a vacuum moves this session's items into
	// the blob, where they would rank by recency among everybody's.
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_watched);

	run_command(mine, "mine, oldest");
	tick();
	run_command(mine, "mine, newer");
	tick();
	run_command(sibling, "theirs, newest");
	ASSERT_TRUE(drain_until(mine, [&] { return walk(mine).size() == 3; }));

	ASSERT_EQ(mine.vacuum_now().status, vacuum_status::renamed);
	EXPECT_EQ(mine.session_items(), 0u) << "the vacuum is meant to move them out of new_items";

	const std::vector<seen_entry> seen = walk_merged(mine);
	ASSERT_EQ(seen.size(), 3u);
	EXPECT_EQ(seen[0].cmd, "mine, newer");
	EXPECT_EQ(seen[1].cmd, "mine, oldest");
	EXPECT_EQ(seen[2].cmd, "theirs, newest");
	EXPECT_EQ(seen[0].from, merged_entry::origin::session);
	EXPECT_EQ(seen[1].from, merged_entry::origin::session);
	EXPECT_EQ(seen[2].from, merged_entry::origin::blob);

	// A command after the vacuum still leads.
	tick();
	run_command(mine, "mine, after");
	EXPECT_EQ(walk(mine), (std::vector<std::string>{"mine, after", "mine, newer", "mine, oldest",
	                                                "theirs, newest"}));
}

TEST_F(UiHistorySharedRanking, ALineRunInBothSessionsShowsOnceAtItsOwnRank) {
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_watched);

	run_command(mine, "make");
	tick();
	run_command(sibling, "ls");
	tick();
	run_command(sibling, "make");  // the sibling's copy is the newest of all

	ASSERT_TRUE(drain_until(mine, [&] {
		const std::vector<seen_entry> seen = walk_merged(mine);
		return seen.size() == 2 && seen[1].cmd == "ls";
	}));
	const std::vector<seen_entry> seen = walk_merged(mine);
	EXPECT_EQ(seen[0].cmd, "make");
	EXPECT_EQ(seen[0].from, merged_entry::origin::session);
	EXPECT_EQ(seen[0].session_id, mine.session_id());
}

TEST_F(UiHistorySharedRanking, APrefixSearchFindsOwnBeforeANewerSiblingsMatch) {
	// THE AUTOSUGGESTER'S QUESTION, asked the way it asks it: prefix mode over
	// the store, first match wins. With no own match, the sibling's shows.
	const std::string dir = _temp.dir();
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	store sibling;
	ASSERT_TRUE(open_quietly(sibling, dir).log_watched);

	run_command(mine, "git status");
	tick();
	run_command(sibling, "git stash");
	run_command(sibling, "docker ps");
	ASSERT_TRUE(drain_until(mine, [&] { return walk(mine).size() == 3; }));

	const auto first_match = [&mine](std::string_view query) {
		lesh::ui::history_search searcher{{.search = lesh::ui::history_search::mode::prefix}};
		std::string found;
		(void)searcher.run(query, mine, [&found](const lesh::ui::history_search::match& one) {
			found.assign(one.entry);
			return false;
		});
		return found;
	};
	EXPECT_EQ(first_match("git st"), "git status") << "a newer sibling match outranked our own";
	EXPECT_EQ(first_match("dock"), "docker ps") << "with no own match the sibling's must show";
}
