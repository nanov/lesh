#include "ui/history/store.h"

#include "ui/editor_host.h"
#include "ui/history/blob.h"
#include "ui/history/locking.h"
#include "ui/history_picker.h"
#include "ui/history_search.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"

#include "temp_path.h"
#include "ui_fakes.h"
#include "cpu_clock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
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
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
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
	if (!host.carry_out(lesh::leshper::want_history{{}, index, fresh, {}}, answer))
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
	// The real pair: leshper's Up raising `want_history`, and `editor_host`
	// answering it from a store - no loop, no terminal. Up is a query walk since
	// #374, so the draft is a prefix both entries share.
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
	for (const char byte : std::string_view{"echo"})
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
	EXPECT_EQ(s.buffer.text(), "echo");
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

// ===========================================================================
// Up with text typed (#374): ranked by Ctrl-R's index since #378
// ===========================================================================

namespace {

// A source whose records say where they ran, which a vector cannot: the
// directory tier needs a `cwd`. Newest first, as the store yields them.
class placed_source final : public lesh::ui::history_source {
public:
	struct record {
		std::string text;
		std::string cwd;
	};
	explicit placed_source(std::vector<record> newest_first) : _records(std::move(newest_first)) {}

	void for_each_newest_first(lesh::tl::function_ref<bool(std::string_view)> fn) const override {
		for (const record& one : _records)
			if (!fn(one.text))
				return;
	}

	[[nodiscard]] lesh::tl::unique<lesh::ui::history_cursor> open_cursor() const override {
		return lesh::tl::make_unique<cursor>(_records);
	}

private:
	class cursor final : public lesh::ui::history_cursor {
	public:
		explicit cursor(const std::vector<record>& records) : _records(records) {}
		bool next(std::string_view& entry) override {
			item one;
			if (!next_item(one))
				return false;
			entry = one.text;
			return true;
		}
		bool next_item(item& entry) override {
			if (_at >= _records.size())
				return false;
			entry = item{_records[_at].text, _records[_at].cwd, false};
			++_at;
			return true;
		}

	private:
		const std::vector<record>& _records;
		std::size_t _at = 0;
	};

	std::vector<record> _records;
};

[[nodiscard]] std::vector<std::string> query_order(const lesh::ui::history_source& source,
                                                   std::string_view pwd, std::string_view query) {
	lesh::ui::history_picker index;
	index.open_walk(source, pwd, query);
	std::vector<std::string> out;
	std::string_view one;
	while (index.walk_next(one))
		out.emplace_back(one);
	return out;
}

using strings = std::vector<std::string>;

} // namespace

TEST(UiHistoryQuery, PrefixMatchesNewestFirstThenSubstringMatchesNewestFirst) {
	// Append order, oldest first.
	lesh::ui::vector_history_source source{
		std::vector<std::string>{"git status", "ls git", "git commit", "echo git", "gitk", "make"}};
	EXPECT_EQ(query_order(source, {}, "git"),
	          (strings{"gitk", "git commit", "git status", "echo git", "ls git"}));
}

TEST(UiHistoryQuery, WithinEachTierTheCurrentDirectoryComesFirst) {
	// Owner, #378: prefix tier then substring tier, and inside each the
	// entries run in the logical $PWD before the rest, each in rank order.
	const placed_source source{{{"git push", "/b"},
	                            {"ls git", "/a"},
	                            {"git log", "/b"},
	                            {"echo git", "/b"},
	                            {"git status", "/a"},
	                            {"gitk", "/b"},
	                            {"cat git.txt", "/a"},
	                            {"make", "/a"}}};
	EXPECT_EQ(query_order(source, "/a", "git"),
	          (strings{"git status", "git push", "git log", "gitk", "ls git", "cat git.txt",
	                   "echo git"}));
	EXPECT_EQ(query_order(source, "/elsewhere", "git"),
	          (strings{"git push", "git log", "git status", "gitk", "ls git", "echo git",
	                   "cat git.txt"}))
		<< "no entry ran here: the tiers alone, in rank order";
	EXPECT_EQ(query_order(source, {}, "git"), query_order(source, "/elsewhere", "git"))
		<< "an unknown $PWD is no directory tier";
}

TEST(UiHistoryQuery, TheQueryIsOneStringSpacesAndAll) {
	const placed_source source{{{"git commit -m x", "/"}, {"commit git", "/"}, {"git  commit", "/"}}};
	EXPECT_EQ(query_order(source, "/", "git c"), (strings{"git commit -m x"}))
		<< "not Ctrl-R's words: `commit git` has both, and neither begins with nor contains `git c`";
}

TEST(UiHistoryQuery, EachTextOnceAndNeverTheQueryItself) {
	lesh::ui::vector_history_source source{
		std::vector<std::string>{"git a", "ls git", "git", "git a", "ls git", "git b"}};
	EXPECT_EQ(query_order(source, {}, "git"), (strings{"git b", "git a", "ls git"}));
	EXPECT_TRUE(query_order(source, {}, "zzz").empty());
}

TEST(UiHistoryQuery, ARepeatIsKeptAtItsBestTier) {
	// The newer `git a` ran elsewhere, the older one here: the line is shown
	// once, in the directory tier, ahead of `git b`.
	const placed_source source{{{"git b", "/b"}, {"git a", "/b"}, {"git a", "/a"}}};
	EXPECT_EQ(query_order(source, "/a", "git"), (strings{"git a", "git b"}));
}

TEST(UiHistoryQuery, SmartCaseOverTheWholeQuery) {
	// Ctrl-R's rule, for one string: all lowercase folds case, an uppercase
	// letter anywhere makes the match exact.
	lesh::ui::vector_history_source source{
		std::vector<std::string>{"GIT", "echo Git", "git log", "Git Log", "make GIT"}};
	EXPECT_EQ(query_order(source, {}, "git"),
	          (strings{"Git Log", "git log", "GIT", "make GIT", "echo Git"}));
	EXPECT_EQ(query_order(source, {}, "Git"), (strings{"Git Log", "echo Git"}));
	EXPECT_EQ(query_order(source, {}, "GIT"), (strings{"make GIT"}))
		<< "`GIT` is the typed text itself, never shown";
	EXPECT_EQ(query_order(source, {}, "git l"), (strings{"Git Log", "git log"}));
}

TEST(UiHistoryQuery, TheHostReadsPwdOncePerWalk) {
	lesh::testing::fake_knowledge knowledge;
	knowledge.set_variable("PWD", "/a");
	lesh::ui::editor_host host{&knowledge};
	const placed_source source{{{"git b", "/b"}, {"git a", "/a"}}};
	host.set_history(&source);
	lesh::leshper::history_entry answer{};
	ASSERT_TRUE(host.carry_out(
		lesh::leshper::want_history{.index = 1, .fresh = true, .query = "git"}, answer));
	EXPECT_EQ(std::string_view(answer.text, answer.length), "git a") << "the directory tier first";
	const int reads = knowledge.variable_reads;
	EXPECT_GE(reads, 1);
	ASSERT_TRUE(host.carry_out(lesh::leshper::want_history{.index = 2}, answer));
	EXPECT_EQ(std::string_view(answer.text, answer.length), "git b");
	EXPECT_FALSE(host.carry_out(lesh::leshper::want_history{.index = 3}, answer));
	EXPECT_EQ(knowledge.variable_reads, reads) << "a step reads no variable";
	host.end_history_walk();
	EXPECT_FALSE(host.picker().walk_open());
}

namespace {

struct query_walk {
	explicit query_walk(std::initializer_list<const char*> oldest_first) {
		for (const char* one : oldest_first)
			source.append(lesh::tl::small_string{one});
		host.set_history(&source);
		lesh::leshper::context_of(s).actions().host = &host;
	}
	void type(std::string_view text) {
		for (const char byte : text)
			press(static_cast<char32_t>(static_cast<unsigned char>(byte)));
	}
	void press(lesh::leshper::named_key key) {
		(void)lesh::leshper::step(s, lesh::leshper::key_event::of(key));
	}
	void press(char32_t codepoint) {
		(void)lesh::leshper::step(s, lesh::leshper::key_event::of(codepoint));
	}
	[[nodiscard]] std::string text() const { return std::string{s.buffer.text()}; }

	lesh::ui::vector_history_source source;
	lesh::ui::editor_host host;
	lesh::leshper::state s;
};

} // namespace

TEST(UiHistoryQuery, UpWithTextWalksTheMatchesAndDownComesBackToTheTypedText) {
	using lesh::leshper::named_key;
	query_walk w{"git status", "ls git", "git commit", "echo git", "gitk", "make"};
	w.type("git");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "gitk");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "git commit");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "git status");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "echo git") << "the prefix matches ran out: the substring ones";
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "ls git");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "ls git") << "past the last match it stays";
	for (int i = 0; i < 4; ++i)
		w.press(named_key::down);
	EXPECT_EQ(w.text(), "gitk");
	w.press(named_key::down);
	EXPECT_EQ(w.text(), "git") << "below the newest match, the text that was typed";
	EXPECT_EQ(w.s.cursor.byte_offset(), 3u);
}

TEST(UiHistoryQuery, TypingStartsANewQueryFromTheLineAsItIsNow) {
	using lesh::leshper::named_key;
	query_walk w{"make test", "git commit", "gitk"};
	w.type("git");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "gitk");
	w.press(U'\x7F');   // backspace: an edit, so the walk is over
	EXPECT_EQ(w.text(), "git");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "gitk") << "a fresh query for `git`, from its first match";
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "git commit");
}

TEST(UiHistoryQuery, AnEmptyLineIsThePlainWalk) {
	using lesh::leshper::named_key;
	query_walk w{"one", "two", "two", "three"};
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "three");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "two");
	w.press(named_key::up);
	EXPECT_EQ(w.text(), "one") << "an unfiltered walk, adjacent repeats folded as before";
}

TEST_F(UiHistoryRecall, AQueryUpOverAHundredThousandRecordsStaysInteractive) {
	// The owner's cost question, on the real store: 100k records, and a first
	// Up - a newest prefix hit, a substring-only hit, and no hit at all - in
	// the three states the kept index (#378) can be in: the first walk of a
	// session, which builds it; a walk after one more command, which folds that
	// command in; and a walk with nothing new. Bounded generously here so a
	// sanitized build passes; the release numbers are printed, the later two
	// as the best of five.
	const std::string dir = _temp.dir();
	write_blob(dir, 100'000);
	store mine;
	ASSERT_TRUE(open_quietly(mine, dir).log_watched);
	run_command(mine, "echo needle");

	const auto first_up = [&](lesh::ui::history_picker& index, std::string_view query) {
		const auto started = lesh::testing::thread_cpu_clock::now();
		index.open_walk(mine, "/tmp", query);
		std::string_view first;
		const bool found = index.walk_next(first);
		const auto took = std::chrono::duration_cast<std::chrono::nanoseconds>(
			lesh::testing::thread_cpu_clock::now() - started);
		index.end_walk();
		EXPECT_EQ(found, query != "absent") << query;
		EXPECT_LT(took, std::chrono::seconds{2}) << query;
		return static_cast<double>(took.count()) / 1000.0;
	};

	int command = 0;
	for (const std::string_view query : {std::string_view{"echo"}, std::string_view{"needle"},
	                                     std::string_view{"absent"}}) {
		lesh::ui::history_picker index;
		const double built = first_up(index, query);
		double folded = 1e18;
		double unchanged = 1e18;
		for (int round = 0; round < 5; ++round) {
			run_command(mine, "ls round-" + std::to_string(++command));
			folded = std::min(folded, first_up(index, query));
			unchanged = std::min(unchanged, first_up(index, query));
		}
		EXPECT_EQ(index.builds(), 1u) << "one build a session; a command is folded in";
		EXPECT_EQ(index.folds(), 5u);
		std::printf("[ query  ] first Up for `%.*s` over 100k: %.1f us first walk of a session, "
		            "%.1f us after one new command, %.1f us with nothing new\n",
		            static_cast<int>(query.size()), query.data(), built, folded, unchanged);
		if (query == "absent")
			std::printf("[ query  ] the kept index over %zu entries holds %zu bytes, %zu of them "
			            "the per-entry time, status and duration (ADR-0023 B8)\n",
			            index.entries(), index.resident_bytes(), index.facts_bytes());
	}

	// And Ctrl-R, which shares the index: its open and first screen, then a
	// first keystroke.
	const auto ctrl_r = [&](lesh::ui::history_picker& index) {
		const auto started = std::chrono::steady_clock::now();
		index.open(mine, "/tmp");
		lesh::leshper::picker_rows rows{};
		index.answer("", lesh::ui::history_picker::global, 0, 20, rows);
		index.answer("e", lesh::ui::history_picker::global, 0, 20, rows);
		const auto took = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now() - started);
		index.close();
		EXPECT_GT(rows.total, 0u);
		return static_cast<double>(took.count()) / 1000.0;
	};
	lesh::ui::history_picker index;
	const double built = ctrl_r(index);
	double folded = 1e18;
	double unchanged = 1e18;
	for (int round = 0; round < 5; ++round) {
		run_command(mine, "ls round-" + std::to_string(++command));
		folded = std::min(folded, ctrl_r(index));
		unchanged = std::min(unchanged, ctrl_r(index));
	}
	EXPECT_EQ(index.builds(), 1u);
	std::printf("[ query  ] Ctrl-R open + first screen + `e` over 100k: %.1f us first of a session, "
	            "%.1f us after one new command, %.1f us with nothing new\n",
	            built, folded, unchanged);
}
