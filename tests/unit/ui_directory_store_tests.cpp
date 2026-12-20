#include "ui/history/directories.h"

#include "ui/history/locking.h"
#include "ui/history/log.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace lesh::ui::history;

// THE DIRECTORY STORE (#251): zoxide's ranks, aging and matching, kept in an
// append log shared live between terminals. The zoxide rules are checked
// against zoxide 0.11.0's own source and test table (`src/db/`), and the
// expectations below that are not in that table were measured with the real
// `zoxide query` in a scratch `_ZO_DATA_DIR` (see #251's report).

namespace {

constexpr std::uint64_t kNow = 1'800'000'000;
constexpr std::uint64_t kHour = 3600;
constexpr std::uint64_t kDay = 24 * kHour;

[[nodiscard]] lesh::tl::vector<lesh::tl::small_string> folded(std::initializer_list<std::string_view> words) {
	lesh::tl::vector<lesh::tl::small_string> out;
	for (const std::string_view w : words) {
		lesh::tl::small_string one;
		fold_case(w, one);
		out.push_back(one);
	}
	return out;
}

// Every match, best first, as `(path, score)`.
[[nodiscard]] std::vector<std::pair<std::string, double>> ranked(
	directory_store& store, std::vector<std::string_view> words, bool existing_only = false,
	std::uint64_t now = kNow) {
	std::vector<std::pair<std::string, double>> out;
	directory_query question;
	question.words = words;
	question.now = now;
	question.existing_only = existing_only;
	store.query(question, [&](std::string_view path, double score) {
		out.emplace_back(std::string{path}, score);
		return true;
	});
	return out;
}

void import_one(directory_store& store, lesh::tl::small_string path, double rank, std::uint64_t when) {
	const std::vector<imported_directory> rows{{std::move(path), rank, when}};
	(void)store.import(rows);
}

class UiDirectoryStore : public ::testing::Test {
protected:
	void SetUp() override { test_hooks::reset_locking_state(); }
	void TearDown() override { test_hooks::reset_locking_state(); }
};

} // namespace

// --- zoxide's rules ------------------------------------------------------------

TEST(UiDirectoryFrecency, MultipliesTheRankByHowRecentTheLastAccessIs) {
	// `Dir::score`: < 1 hour x4, < 1 day x2, < 1 week x0.5, older x0.25.
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow, kNow), 12.0);
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow - kHour + 1, kNow), 12.0);
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow - kHour, kNow), 6.0);
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow - kDay + 1, kNow), 6.0);
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow - kDay, kNow), 1.5);
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow - 7 * kDay, kNow), 0.75);
	// A last access in the future (a clock that went back) is "now".
	EXPECT_DOUBLE_EQ(frecency(3.0, kNow + 50, kNow), 12.0);
}

TEST(UiDirectoryKeywords, MatchesZoxidesOwnTable) {
	// zoxide 0.11.0 `src/db/stream.rs`, `mod tests`, case for case.
	struct row {
		std::initializer_list<std::string_view> words;
		std::string_view path;
		bool match;
	};
	const row table[] = {
		// Case normalization
		{{"fOo", "bAr"}, "/foo/bar", true},
		// Last component
		{{"ba"}, "/foo/bar", true},
		{{"fo"}, "/foo/bar", false},
		// Slash as suffix
		{{"foo/"}, "/foo", false},
		{{"foo/"}, "/foo/bar", true},
		{{"foo/"}, "/foo/bar/baz", false},
		{{"foo", "/"}, "/foo", false},
		{{"foo", "/"}, "/foo/bar", true},
		{{"foo", "/"}, "/foo/bar/baz", true},
		// Split components
		{{"/", "fo", "/", "ar"}, "/foo/bar", true},
		{{"oo/ba"}, "/foo/bar", true},
		// Overlap
		{{"foo", "o", "bar"}, "/foo/bar", false},
		{{"/foo/", "/bar"}, "/foo/bar", false},
		{{"/foo/", "/bar"}, "/foo/baz/bar", true},
	};
	for (const row& one : table) {
		const lesh::tl::vector<lesh::tl::small_string> words = folded(one.words);
		lesh::tl::small_string path;
		fold_case(one.path, path);
		EXPECT_EQ(matches_keywords(path, words), one.match) << one.path;
	}
	EXPECT_TRUE(matches_keywords("/anything", {}));
}

// --- The table ---------------------------------------------------------------

TEST_F(UiDirectoryStore, AVisitAddsOneAndStampsTheAccess) {
	directory_store store;
	store.visit("/w/proj", kNow - 10);
	ASSERT_TRUE(store.entry("/w/proj").has_value());
	EXPECT_DOUBLE_EQ(store.entry("/w/proj")->first, 1.0);
	store.visit("/w/proj", kNow);
	EXPECT_DOUBLE_EQ(store.entry("/w/proj")->first, 2.0);
	EXPECT_EQ(store.entry("/w/proj")->second, kNow);
	EXPECT_DOUBLE_EQ(store.total_rank(), 2.0);
}

TEST_F(UiDirectoryStore, TheHomeDirectoryIsRemovedRatherThanRanked) {
	// zoxide's default `_ZO_EXCLUDE_DIRS` is `$HOME`, and `add` of an excluded
	// path removes it.
	directory_store store;
	import_one(store, "/home/u", 5.0, kNow);
	store.visit("/home/u", kNow, "/home/u");
	EXPECT_FALSE(store.entry("/home/u").has_value());
	store.visit("/home/u", kNow, "/home/u");
	EXPECT_FALSE(store.entry("/home/u").has_value());
	// Relative, and newline-bearing, are never ranked at all.
	store.visit("relative", kNow);
	store.visit("/a\nb", kNow);
	EXPECT_EQ(store.size(), 0u);
}

TEST_F(UiDirectoryStore, AgingScalesToNinetyPercentAndDropsRanksUnderOne) {
	// `Database::age`: past 10000 in total, every rank is multiplied by
	// 0.9 * 10000 / total and anything under 1 goes.
	directory_store store;
	import_one(store, "/big", 9'999.0, kNow);
	import_one(store, "/small", 1.0, kNow);
	EXPECT_DOUBLE_EQ(store.total_rank(), 10'000.0);   // not past it: no aging
	store.visit("/small", kNow);                      // 10001 > 10000
	const double factor = 0.9 * 10'000.0 / 10'001.0;
	ASSERT_TRUE(store.entry("/big").has_value());
	EXPECT_DOUBLE_EQ(store.entry("/big")->first, 9'999.0 * factor);
	EXPECT_DOUBLE_EQ(store.entry("/small")->first, 2.0 * factor);
	EXPECT_NEAR(store.total_rank(), 9'000.0, 1e-6);

	// A rank under one after the scale is dropped.
	directory_store second;
	import_one(second, "/big", 10'000.0, kNow);
	import_one(second, "/tiny", 1.0, kNow - kDay);
	second.visit("/other", kNow);
	EXPECT_FALSE(second.entry("/tiny").has_value());
	EXPECT_FALSE(second.entry("/other").has_value());
	EXPECT_TRUE(second.entry("/big").has_value());
}

TEST_F(UiDirectoryStore, AQueryIsBestFirstAndAMatchMustExist) {
	const lesh::testing::temp_path scratch;
	const std::string often = scratch.file("work/often");
	const std::string rare = scratch.file("work/rare");
	const std::string gone = scratch.file("work/gone");
	std::filesystem::create_directories(often);
	std::filesystem::create_directories(rare);

	directory_store store;
	import_one(store, often, 10.0, kNow - 2 * kDay);   // 10 x 0.5 = 5
	import_one(store, rare, 2.0, kNow);                // 2 x 4 = 8
	import_one(store, gone, 50.0, kNow);               // the best, and missing

	const auto all = ranked(store, {});
	ASSERT_EQ(all.size(), 3u);
	EXPECT_EQ(all[0].first, gone);
	EXPECT_EQ(all[1].first, rare);
	EXPECT_DOUBLE_EQ(all[1].second, 8.0);
	EXPECT_EQ(all[2].first, often);

	const auto existing = ranked(store, {}, true);
	ASSERT_EQ(existing.size(), 2u);
	EXPECT_EQ(existing[0].first, rare);
	// Missing, but accessed within the TTL: skipped, KEPT.
	EXPECT_TRUE(store.entry(gone).has_value());

	lesh::tl::small_string out;
	directory_query question;
	std::vector<std::string_view> words{"OFT"};
	question.words = words;
	question.now = kNow;
	EXPECT_EQ(store.best(question, "", out), jump_outcome::found);
	EXPECT_EQ(out, often);
	// The current directory is not a jump target.
	EXPECT_EQ(store.best(question, often, out), jump_outcome::only_excluded);
	words = {"nothing-like-this"};
	question.words = words;
	EXPECT_EQ(store.best(question, "", out), jump_outcome::no_match);
}

TEST_F(UiDirectoryStore, AMissingDirectoryPastTheTtlIsDroppedWhenAQueryMeetsIt) {
	const lesh::testing::temp_path scratch;
	directory_store store;
	const std::string gone = scratch.file("gone");
	import_one(store, gone, 5.0, kNow - k_directory_ttl_seconds - 1);
	(void)ranked(store, {}, true);
	EXPECT_FALSE(store.entry(gone).has_value());
}

TEST_F(UiDirectoryStore, AnImportMergesByMaxAndASecondImportChangesNothing) {
	directory_store store;
	store.visit("/mine", kNow);
	store.visit("/mine", kNow);   // 2
	const std::vector<imported_directory> rows{
		{"/mine", 1.5, kNow - kDay},   // lower: unchanged
		{"/theirs", 7.25, kNow - kDay},
		{"relative", 3.0, kNow},
		{"/home/u", 3.0, kNow},
	};
	const directory_import_report first = store.import(rows, "/home/u");
	EXPECT_EQ(first.read, 4u);
	EXPECT_EQ(first.added, 1u);
	EXPECT_EQ(first.unchanged, 1u);
	EXPECT_EQ(first.skipped, 2u);
	EXPECT_DOUBLE_EQ(store.entry("/mine")->first, 2.0);
	EXPECT_DOUBLE_EQ(store.entry("/theirs")->first, 7.25);

	const directory_import_report again = store.import(rows, "/home/u");
	EXPECT_EQ(again.added, 0u);
	EXPECT_EQ(again.raised, 0u);
	EXPECT_EQ(again.unchanged, 2u);
	EXPECT_DOUBLE_EQ(store.entry("/theirs")->first, 7.25);
	EXPECT_DOUBLE_EQ(store.total_rank(), 9.25);

	// A higher rank raises.
	const std::vector<imported_directory> higher{{"/mine", 4.0, kNow - kDay}};
	EXPECT_EQ(store.import(higher).raised, 1u);
	EXPECT_DOUBLE_EQ(store.entry("/mine")->first, 4.0);
	EXPECT_EQ(store.entry("/mine")->second, kNow);   // the newer access is kept
}

// --- The file ------------------------------------------------------------------

TEST_F(UiDirectoryStore, VisitsSurviveTheSession) {
	const lesh::testing::temp_path scratch;
	{
		directory_store store;
		const directory_open_report report = store.open(scratch.file("lesh"));
		EXPECT_TRUE(report.log_writable);
		store.visit("/w/a", kNow);
		store.visit("/w/a", kNow);
		store.visit("/w/b", kNow);
	}
	directory_store later;
	const directory_open_report report = later.open(scratch.file("lesh"));
	EXPECT_EQ(report.entries, 2u);
	EXPECT_EQ(report.frames, 3u);
	EXPECT_DOUBLE_EQ(later.entry("/w/a")->first, 2.0);
}

TEST_F(UiDirectoryStore, ASiblingsVisitIsSeenAtTheNextQuery) {
	const lesh::testing::temp_path scratch;
	directory_store a;
	directory_store b;
	(void)a.open(scratch.file("lesh"));
	(void)b.open(scratch.file("lesh"));
	a.visit("/w/shared", kNow);
	const auto seen = ranked(b, {"shared"});
	ASSERT_EQ(seen.size(), 1u);
	EXPECT_EQ(seen[0].first, "/w/shared");
	// And the two fold in file order, so interleaved visits agree to the bit.
	b.visit("/w/shared", kNow + 1);
	a.visit("/w/other", kNow + 2);
	b.refresh();
	a.refresh();
	EXPECT_EQ(a.size(), b.size());
	EXPECT_EQ(a.entry("/w/shared"), b.entry("/w/shared"));
	EXPECT_EQ(a.entry("/w/other"), b.entry("/w/other"));
}

TEST_F(UiDirectoryStore, CompactionRewritesTheLogAndASiblingReReadsIt) {
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	directory_store b;
	(void)a.open(dir);
	(void)b.open(dir);
	for (int i = 0; i < 50; ++i)
		a.visit(i % 2 == 0 ? "/w/even" : "/w/odd", kNow + static_cast<std::uint64_t>(i));
	const auto before = std::filesystem::file_size(dir + "/" + directory_store::k_file_name);
	a.compact_now();
	EXPECT_EQ(a.compactions(), 1u);
	EXPECT_EQ(a.frames_since_compaction(), 2u);
	EXPECT_LT(std::filesystem::file_size(dir + "/" + directory_store::k_file_name), before);

	// B finds a different inode at its next use, reads from zero, agrees - and
	// its own next visit lands in the new file.
	b.refresh();
	EXPECT_GE(b.log_rereads(), 1u);
	EXPECT_EQ(b.entry("/w/even"), a.entry("/w/even"));
	b.visit("/w/even", kNow + 100);
	a.refresh();
	EXPECT_DOUBLE_EQ(a.entry("/w/even")->first, 26.0);

	directory_store fresh;
	(void)fresh.open(dir);
	EXPECT_EQ(fresh.entry("/w/odd"), a.entry("/w/odd"));
	EXPECT_DOUBLE_EQ(fresh.entry("/w/even")->first, 26.0);
}

TEST_F(UiDirectoryStore, AFrameOfAnotherVersionSurvivesCompaction) {
	// `read_tail` walks over a frame of another version by its length; the
	// compaction must not then rewrite the log without it, or an older lesh
	// erases a newer one's frames. Carried verbatim, in order, after the table.
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	const std::string path = dir + "/" + directory_store::k_file_name;
	directory_store a;
	(void)a.open(dir);
	a.visit("/w/a", kNow);
	std::vector<std::byte> future;
	const std::string_view one = "\x01" "a version-2 payload";
	const std::string_view two = "and a second, in order";
	encode_frame(future, std::span{reinterpret_cast<const std::byte*>(one.data()), one.size()},
	             static_cast<std::uint8_t>(k_directory_log_version + 1));
	encode_frame(future, std::span{reinterpret_cast<const std::byte*>(two.data()), two.size()},
	             static_cast<std::uint8_t>(k_directory_log_version + 7));
	{
		std::ofstream log{path, std::ios::app | std::ios::binary};
		log.write(reinterpret_cast<const char*>(future.data()),
		          static_cast<std::streamsize>(future.size()));
	}
	a.visit("/w/b", kNow);
	a.compact_now();
	ASSERT_EQ(a.compactions(), 1u);

	const auto contains = [&](const std::string& file) {
		std::ifstream in{file, std::ios::binary};
		const std::string bytes{std::istreambuf_iterator<char>{in}, {}};
		const std::string wanted{reinterpret_cast<const char*>(future.data()), future.size()};
		return bytes.find(wanted) != std::string::npos;
	};
	EXPECT_TRUE(contains(path)) << "both frames, adjacent and in their order";
	directory_store fresh;
	(void)fresh.open(dir);
	EXPECT_EQ(fresh.entry("/w/a"), a.entry("/w/a"));
	EXPECT_EQ(fresh.entry("/w/b"), a.entry("/w/b"));
	EXPECT_EQ(fresh.size(), 2u);

	// A second compaction - by the store that only ever read them from the
	// compacted file - still carries them.
	fresh.compact_now();
	EXPECT_TRUE(contains(path));
}

TEST_F(UiDirectoryStore, AnAppendInsideTheCompactionsWindowIsNotLost) {
	// The compactor renames the new log in, then opens it, then re-arms its
	// watch. A sibling that already moved to the new inode can append in that
	// window; the compactor must see it at its next use, not at the next event
	// that happens to come. The hook puts the sibling's append exactly there,
	// many times over.
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	directory_store b;
	(void)a.open(dir);
	(void)b.open(dir);
	int round = 0;
	const auto race = [&] {
		b.refresh();
		b.visit("/w/raced/" + std::to_string(round), kNow);
	};
	a.set_compaction_hook(race);   // borrowed: `race` outlives every compaction
	for (round = 0; round < 50; ++round) {
		a.visit("/w/mine", kNow);
		a.compact_now();
		a.refresh();
		ASSERT_EQ(a.entry("/w/raced/" + std::to_string(round)), std::make_optional(std::pair{1.0, kNow}))
			<< "round " << round;
	}
	a.set_compaction_hook(nullptr);
	b.refresh();
	EXPECT_EQ(a.size(), b.size());
}

TEST_F(UiDirectoryStore, CompactionsRacingAppendsLoseNoVisit) {
	// The same race with no hook: one thread compacting, one appending, on two
	// stores over one log. Every visit the appender made is in the compactor's
	// table at the end, and the two tables agree.
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	directory_store b;
	(void)a.open(dir);
	(void)b.open(dir);
	constexpr int k_visits = 300;
	std::thread compactor{[&] {
		// A pause between compactions: back to back, they starve the
		// appender past `commit`'s four tries, which is the give-up the next
		// case covers (#265), not this race.
		for (int i = 0; i < 60; ++i) {
			a.compact_now();
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
	}};
	for (int i = 0; i < k_visits; ++i) {
		b.refresh();
		b.visit("/w/visit/" + std::to_string(i), kNow);
	}
	compactor.join();
	a.refresh();
	b.refresh();
	for (int i = 0; i < k_visits; ++i)
		ASSERT_TRUE(a.entry("/w/visit/" + std::to_string(i)).has_value()) << i;
	EXPECT_EQ(a.size(), b.size());
}

TEST_F(UiDirectoryStore, BackToBackCompactionsDelayAVisitButNeverDropIt) {
	// #265: compactions with no pause starve `commit` past its four tries. The
	// visit it gave up on used to be folded in memory only and wiped by the next
	// reopen; now it stays pending and goes out with the next commit or refresh.
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	directory_store b;
	(void)a.open(dir);
	(void)b.open(dir);
	constexpr int k_visits = 300;
	std::atomic<bool> stop{false};
	std::atomic<int> compacted{0};
	std::thread compactor{[&] {
		while (!stop.load(std::memory_order_relaxed)) {
			a.compact_now();
			compacted.fetch_add(1, std::memory_order_relaxed);
		}
	}};
	// THE RACE IS WAITED FOR, NOT ASSUMED (#366): on a loaded machine the thread
	// can start after every visit is done, and the case then proves nothing.
	while (compacted.load(std::memory_order_relaxed) == 0)
		std::this_thread::yield();
	std::size_t gave_up = 0;
	for (int i = 0; i < k_visits; ++i) {
		b.refresh();
		b.visit("/w/visit/" + std::to_string(i), kNow);
		if (b.pending_bytes() != 0)
			++gave_up;
	}
	stop.store(true, std::memory_order_relaxed);
	compactor.join();
	b.refresh();
	EXPECT_EQ(b.pending_bytes(), 0u);
	a.refresh();
	for (int i = 0; i < k_visits; ++i) {
		ASSERT_TRUE(a.entry("/w/visit/" + std::to_string(i)).has_value()) << i;
		ASSERT_TRUE(b.entry("/w/visit/" + std::to_string(i)).has_value()) << i;
		// Written once: one visit is rank 1, not 2.
		EXPECT_EQ(a.entry("/w/visit/" + std::to_string(i))->first, 1.0) << i;
	}
	EXPECT_EQ(a.size(), b.size());
	// A store reading the log fresh holds every visit too.
	directory_store fresh;
	(void)fresh.open(dir);
	EXPECT_EQ(fresh.size(), static_cast<std::size_t>(k_visits));
	RecordProperty("give_ups", static_cast<int>(gave_up));
}

TEST_F(UiDirectoryStore, AVisitBehindACompactorsLockWaitsAndLandsInTheNewLog) {
	// #366, deterministically. A sibling compacts and holds the lock past the
	// wait budget - here, for as long as its compaction hook runs, which is
	// after the rename and before the unlock. The visit made in that window used
	// to block (or, once the process-wide latch had tripped, be appended
	// unlocked to the log the rename had just replaced, and be lost). Now it
	// answers busy, stays pending, and the next refresh writes it to the new log.
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	directory_store b;
	(void)a.open(dir);
	(void)b.open(dir);
	b.visit("/w/before", kNow);
	a.refresh();
	bool hooked = false;
	std::size_t pending_in_window = 0;
	const auto window = [&] {
		hooked = true;
		const auto began = std::chrono::steady_clock::now();
		b.visit("/w/held", kNow);
		pending_in_window = b.pending_bytes();
		EXPECT_GE(std::chrono::steady_clock::now() - began,
		          std::chrono::duration<double>{k_lock_wait_seconds})
			<< "the visit waited its budget before giving up";
	};
	a.set_compaction_hook(window);  // borrowed: `window` outlives the compaction
	a.compact_now();
	a.set_compaction_hook(nullptr);
	ASSERT_TRUE(hooked);
	EXPECT_GT(pending_in_window, 0u) << "nothing written while the compactor held the lock";
	EXPECT_EQ(a.compactions(), 1u);

	// The lock is free: the pending visit goes out, into the log the rename
	// put in place, once.
	b.refresh();
	EXPECT_EQ(b.pending_bytes(), 0u);
	a.refresh();
	EXPECT_EQ(a.entry("/w/held"), std::make_optional(std::pair{1.0, kNow}));
	directory_store fresh;
	(void)fresh.open(dir);
	EXPECT_EQ(fresh.entry("/w/held"), std::make_optional(std::pair{1.0, kNow}));
	EXPECT_EQ(fresh.entry("/w/before"), std::make_optional(std::pair{1.0, kNow}));

	// AND NOTHING LATCHED: the next visit locks and writes straight away.
	b.visit("/w/after", kNow);
	EXPECT_EQ(b.pending_bytes(), 0u);
	a.refresh();
	EXPECT_TRUE(a.entry("/w/after").has_value());
}

TEST_F(UiDirectoryStore, ATornTailIsLeftForTheNextReadAndDamageIsSkipped) {
	const lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("lesh");
	directory_store a;
	(void)a.open(dir);
	a.visit("/w/a", kNow);
	{
		// Garbage, then half a frame header: what a crash mid-write leaves.
		std::ofstream log{dir + "/" + directory_store::k_file_name, std::ios::app | std::ios::binary};
		log << "\x07garbage\x05\x00";
	}
	a.visit("/w/b", kNow);
	directory_store fresh;
	(void)fresh.open(dir);
	EXPECT_TRUE(fresh.entry("/w/a").has_value());
	EXPECT_TRUE(fresh.entry("/w/b").has_value());
	EXPECT_EQ(a.entry("/w/b"), fresh.entry("/w/b"));
}

TEST_F(UiDirectoryStore, AWarmVisitGrowsNothing) {
	// The table's index grows on new directories only; the zero-heap assertion
	// proper is `AllocationTest`'s.
	const lesh::testing::temp_path scratch;
	directory_store store;
	(void)store.open(scratch.file("lesh"));
	store.visit("/w/a", kNow);
	const std::size_t growths = store.index_growths();
	for (int i = 0; i < 100; ++i)
		store.visit("/w/a", kNow);
	EXPECT_EQ(store.index_growths(), growths);
	EXPECT_DOUBLE_EQ(store.entry("/w/a")->first, 101.0);
}

// --- zoxide's files ------------------------------------------------------------

TEST(UiZoxideImport, ParsesTheTextDatabase) {
	// zoxide 0.11.0's `db.txt`, as `Database::serialize` writes it
	// (`{epoch:010}\t{rank:010.2}\t{path}`), with the reader's tolerances: a
	// BOM, CRLF, blank lines, and a path with spaces in it.
	const lesh::tl::small_string text =
		"\xEF\xBB\xBF" "1797443498\t0000002.00\t/w/foo bar\r\n"
		"\n"
		"1797443000\t0000001.50\t/w/baz\n"
		"not a line\n"
		"17974\tnan\t/w/nan\n"
		"1797443000\t0012345.25\t/w/last";
	lesh::tl::vector<imported_directory> rows;
	std::size_t bad = 0;
	parse_zoxide_text(text, rows, bad);
	ASSERT_EQ(rows.size(), 3u);
	EXPECT_EQ(bad, 2u);
	EXPECT_EQ(rows[0].path, "/w/foo bar");
	EXPECT_DOUBLE_EQ(rows[0].rank, 2.0);
	EXPECT_EQ(rows[0].last_accessed, 1'797'443'498u);
	EXPECT_EQ(rows[1].path, "/w/baz");
	EXPECT_DOUBLE_EQ(rows[2].rank, 12'345.25);
}

TEST(UiZoxideImport, ParsesTheBincodeDatabase) {
	// zoxide 0.9-0.10's `db.zo`: u32 version 3, u64 count, then per directory
	// a u64-prefixed path, an f64 rank and a u64 epoch, little-endian.
	std::vector<std::byte> bytes;
	const auto u = [&](std::uint64_t v, int n) {
		for (int i = 0; i < n; ++i)
			bytes.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
	};
	const auto dir = [&](std::string_view path, double rank, std::uint64_t when) {
		u(path.size(), 8);
		for (const char c : path)
			bytes.push_back(static_cast<std::byte>(c));
		u(std::bit_cast<std::uint64_t>(rank), 8);
		u(when, 8);
	};
	u(3, 4);
	u(2, 8);
	dir("/w/one", 3.5, 100);
	dir("/w/two", 1.0, 200);
	lesh::tl::vector<imported_directory> rows;
	ASSERT_TRUE(parse_zoxide_binary(bytes, rows));
	ASSERT_EQ(rows.size(), 2u);
	EXPECT_EQ(rows[0].path, "/w/one");
	EXPECT_DOUBLE_EQ(rows[0].rank, 3.5);
	EXPECT_EQ(rows[1].last_accessed, 200u);

	// Another version, or a file cut short, is refused whole.
	bytes[0] = std::byte{2};
	rows.clear();
	EXPECT_FALSE(parse_zoxide_binary(bytes, rows));
	bytes[0] = std::byte{3};
	bytes.resize(bytes.size() - 3);
	EXPECT_FALSE(parse_zoxide_binary(bytes, rows));
	EXPECT_TRUE(rows.empty());
}

TEST(UiZoxideImport, LooksWhereZoxideKeepsItsDatabase) {
	// `_ZO_DATA_DIR` replaces every default.
	EXPECT_EQ(lesh::tl::as_std(zoxide_database_candidates("/z", "/x", "/h")),
	          (std::vector<std::string>{"/z/db.txt", "/z/db.zo"}));
	// A relative `XDG_DATA_HOME` is ignored, as zoxide's `is_absolute` filter does.
	const std::vector<std::string> from_home = lesh::tl::as_std(zoxide_database_candidates("", "rel", "/h"));
	ASSERT_GE(from_home.size(), 2u);
	EXPECT_EQ(from_home[0], "/h/.local/share/zoxide/db.txt");
	EXPECT_EQ(from_home[1], "/h/.local/share/zoxide/db.zo");
	EXPECT_EQ(zoxide_database_candidates("", "/x", "/h")[0], "/x/zoxide/db.txt");
#if defined(__APPLE__)
	EXPECT_EQ(from_home.back(), "/h/Library/Application Support/zoxide/db.zo");
#endif
}
