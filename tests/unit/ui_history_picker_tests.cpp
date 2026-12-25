// Ctrl-R's index, from the host's side (#251).
//
// The editor asks for a window of the matches of a query under a filter; the
// host answers from ONE snapshot taken when the picker opened. Asserted here:
// the owner's matching rule (space-separated words, all of them, any order),
// fzf's per-word smart case, the spans the list highlights, the three filters
// (#248's own-first order for global, this session for session, the logical
// `$PWD` for directory), the held snapshot, and the incremental rule - that a
// longer query narrows the last answer and Backspace computes nothing - checked
// against a brute-force answer over random queries.

#include "ui/history_picker.h"

#include "ui/editor_host.h"
#include "ui/history/locking.h"
#include "ui/history/store.h"
#include "ui/history_search.h"
#include "leshper/abi.h"
#include "leshper/effect.h"
#include "leshper/event.h"

#include "temp_path.h"
#include "ui_fakes.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <poll.h>

using lesh::ui::history_picker;
using lesh::ui::vector_history_source;
using namespace lesh::ui::history;

namespace {

// Append order in, so the newest is the LAST string - what a vector source is.
vector_history_source source_of(std::vector<std::string> oldest_first) {
	return vector_history_source{std::move(oldest_first)};
}

struct row {
	std::string text;
	std::vector<std::pair<std::uint32_t, std::uint32_t>> spans;
};

struct answer_of {
	std::size_t total = 0;
	std::string label;
	std::uint32_t filter = 0;
	std::vector<row> rows;
};

answer_of ask(history_picker& picker, std::string_view query, std::uint32_t filter = 0,
              std::size_t first = 0, std::size_t count = 100) {
	lesh::leshper::picker_rows raw{};
	picker.answer(query, filter, first, count, raw);
	answer_of out;
	out.total = raw.total;
	out.label.assign(raw.label, raw.label_length);
	out.filter = raw.filter;
	for (std::size_t at = 0; at < raw.row_count; ++at) {
		row one;
		one.text.assign(raw.rows[at].text, raw.rows[at].length);
		for (std::size_t s = 0; s < raw.rows[at].span_count; ++s)
			one.spans.emplace_back(raw.rows[at].spans[s].start, raw.rows[at].spans[s].end);
		out.rows.push_back(std::move(one));
	}
	return out;
}

std::vector<std::string> texts(const answer_of& answer) {
	std::vector<std::string> out;
	for (const row& one : answer.rows)
		out.push_back(one.text);
	return out;
}

using strings = std::vector<std::string>;

} // namespace

// ===========================================================================
// Matching
// ===========================================================================

TEST(UiHistoryPicker, AnEmptyQueryIsTheWholeHistoryNewestFirst) {
	const vector_history_source history = source_of({"echo a", "echo b", "echo c"});
	history_picker picker;
	picker.open(history, {});
	const answer_of got = ask(picker, "");
	EXPECT_EQ(got.total, 3u);
	EXPECT_EQ(texts(got), (strings{"echo c", "echo b", "echo a"}));
	EXPECT_EQ(got.label, "history · global");
	EXPECT_TRUE(got.rows[0].spans.empty());
}

TEST(UiHistoryPicker, EveryWordMustAppearInAnyOrder) {
	const vector_history_source history =
		source_of({"git status", "status of the git tree", "git log", "make status"});
	history_picker picker;
	picker.open(history, {});
	EXPECT_EQ(texts(ask(picker, "status git")),
	          (strings{"status of the git tree", "git status"}));
	EXPECT_EQ(texts(ask(picker, "git  status ")),
	          (strings{"status of the git tree", "git status"}))
		<< "runs of spaces and a trailing space are separators, not words";
	EXPECT_EQ(ask(picker, "git zzz").total, 0u);
}

TEST(UiHistoryPicker, SmartCaseIsPerWord) {
	// fzf's rule, and atuin's on the owner's own database: `git` found 1242,
	// `GIT` 144, `Git` 238 - an uppercase letter makes a word case-sensitive.
	const vector_history_source history =
		source_of({"make Release", "make release", "MAKE release"});
	history_picker picker;
	picker.open(history, {});
	EXPECT_EQ(ask(picker, "release").total, 3u);
	EXPECT_EQ(texts(ask(picker, "Release")), (strings{"make Release"}));
	EXPECT_EQ(texts(ask(picker, "MAKE release")), (strings{"MAKE release"}))
		<< "the uppercase word is sensitive, its lowercase neighbour is not";
	EXPECT_EQ(ask(picker, "make Release").total, 1u);
}

TEST(UiHistoryPicker, SpansCoverEveryOccurrenceSortedAndMerged) {
	const vector_history_source history = source_of({"Git gitk git"});
	history_picker picker;
	picker.open(history, {});
	const answer_of got = ask(picker, "git gi");
	ASSERT_EQ(got.rows.size(), 1u);
	using span = std::pair<std::uint32_t, std::uint32_t>;
	EXPECT_EQ(got.rows[0].spans, (std::vector<span>{{0, 3}, {4, 7}, {9, 12}}))
		<< "case-folded, every occurrence, overlaps merged";
	EXPECT_EQ(ask(picker, "G").rows[0].spans, (std::vector<span>{{0, 1}}))
		<< "a sensitive word highlights only what it matched";
}

TEST(UiHistoryPicker, AWindowIsASliceOfTheMatches) {
	strings many;
	for (int at = 0; at < 30; ++at)
		many.push_back("cmd " + std::to_string(at));
	const vector_history_source history = source_of(many);
	history_picker picker;
	picker.open(history, {});
	const answer_of got = ask(picker, "cmd", 0, 10, 5);
	EXPECT_EQ(got.total, 30u);
	EXPECT_EQ(texts(got), (strings{"cmd 19", "cmd 18", "cmd 17", "cmd 16", "cmd 15"}));
	EXPECT_TRUE(ask(picker, "cmd", 0, 40, 5).rows.empty());
}

TEST(UiHistoryPicker, AMultiLineEntryIsOneRow) {
	const vector_history_source history = source_of({"for x in 1 2\ndo echo $x\ndone"});
	history_picker picker;
	picker.open(history, {});
	const answer_of got = ask(picker, "echo");
	ASSERT_EQ(got.rows.size(), 1u);
	EXPECT_EQ(got.rows[0].text, "for x in 1 2\ndo echo $x\ndone");
}

// ===========================================================================
// The incremental rule
// ===========================================================================

TEST(UiHistoryPicker, BackspaceComputesNothingAndALongerQueryNarrows) {
	strings many;
	for (int at = 0; at < 2000; ++at)
		many.push_back((at % 50 == 0 ? "deploy prod " : "echo ") + std::to_string(at));
	const vector_history_source history = source_of(many);
	history_picker picker;
	picker.open(history, {});

	(void)ask(picker, "d");
	(void)ask(picker, "de");
	(void)ask(picker, "dep");
	const std::size_t after_dep = picker.entries_checked();
	(void)ask(picker, "depl");
	EXPECT_LE(picker.entries_checked() - after_dep, 40u)
		<< "a narrow parent is filtered, not the history re-scanned";
	const std::size_t typed = picker.entries_checked();
	const std::size_t scans = picker.arena_scans();
	EXPECT_EQ(ask(picker, "dep").total, 40u);
	EXPECT_EQ(ask(picker, "de").total, 40u);
	EXPECT_EQ(picker.entries_checked(), typed) << "Backspace lands on a level already computed";
	EXPECT_EQ(picker.arena_scans(), scans);
}

TEST(UiHistoryPicker, IncrementalAnswersAreTheBruteForceAnswers) {
	// The narrowing, the arena scan and the threshold between them must never
	// change WHAT matches - only what it costs. Random histories over a small
	// alphabet so prefixes and case collide, random typing with Backspace and
	// mid-query edits, every answer compared with a fresh picker's.
	std::mt19937 random{251};
	const std::string alphabet = "abAB c";
	const auto text = [&](std::size_t length) {
		std::string out;
		for (std::size_t at = 0; at < length; ++at)
			out += alphabet[random() % alphabet.size()];
		return out;
	};
	for (int round = 0; round < 20; ++round) {
		strings entries;
		for (int at = 0; at < 300; ++at)
			entries.push_back(text(1 + random() % 12));
		const vector_history_source history = source_of(entries);
		history_picker incremental;
		incremental.open(history, {});
		std::string query;
		for (int keystroke = 0; keystroke < 40; ++keystroke) {
			const unsigned what = random() % 6;
			if (what == 0 && !query.empty())
				query.pop_back();
			else if (what == 1 && query.size() > 1)
				query.insert(random() % query.size(), 1, alphabet[random() % alphabet.size()]);
			else
				query += alphabet[random() % alphabet.size()];
			history_picker fresh;
			fresh.open(history, {});
			const answer_of want = ask(fresh, query, 0, 0, 1000);
			const answer_of got = ask(incremental, query, 0, 0, 1000);
			ASSERT_EQ(got.total, want.total) << "query [" << query << "]";
			ASSERT_EQ(texts(got), texts(want)) << "query [" << query << "]";
		}
	}
}

// ===========================================================================
// The filters and the snapshot, over the real store
// ===========================================================================

namespace {

class UiHistoryPickerStore : public ::testing::Test {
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

	void run(store& storage, std::string_view cmd, std::string_view cwd) {
		tick();
		if (storage.add(cmd, cwd) == add_status::rejected)
			return;
		storage.resolve_pending(0);
	}

	[[nodiscard]] static bool drain_until(store& storage, const std::function<bool()>& done) {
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

	lesh::testing::temp_path _temp;
	std::uint64_t _clock = 1'700'000'000;
};

} // namespace

TEST_F(UiHistoryPickerStore, GlobalRanksOwnFirstSessionIsOwnOnlyDirectoryIsThePwd) {
	store sibling;
	sibling.set_automatic_vacuum(false);
	(void)sibling.open(_temp.dir());
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());

	run(mine, "make build", "/src/lesh");
	run(mine, "ls", "/home");
	run(sibling, "make test", "/src/lesh");
	ASSERT_TRUE(drain_until(mine, [&] {
		history_picker probe;
		probe.open(mine, {});
		return probe.entries() == 3;
	}));

	history_picker picker;
	picker.open(mine, "/src/lesh");
	EXPECT_EQ(texts(ask(picker, "", history_picker::global)),
	          (strings{"ls", "make build", "make test"}))
		<< "this session's commands first though the sibling's is newer (#248)";
	const answer_of session = ask(picker, "", history_picker::session);
	EXPECT_EQ(texts(session), (strings{"ls", "make build"}));
	EXPECT_EQ(session.label, "history · session");
	const answer_of here = ask(picker, "make", history_picker::directory);
	EXPECT_EQ(texts(here), (strings{"make build", "make test"}));
	EXPECT_EQ(here.label, "history · directory");
	EXPECT_EQ(ask(picker, "", 3).filter, history_picker::global) << "the fourth filter is the first";
}

// The index takes its room once, from what the store says it holds (#334). Too
// little would grow it by doubling again, which nothing on the screen shows.
TEST_F(UiHistoryPickerStore, TheStoreSaysHowMuchAnIndexOfItHolds) {
	store history;
	history.set_automatic_vacuum(false);
	(void)history.open(_temp.dir());
	EXPECT_EQ(history.about_how_much().entries, 0u) << "no file yet";
	std::size_t bytes = 0;
	for (int i = 0; i < 300; ++i) {
		const std::string line = "echo a line of its own, number " + std::to_string(i);
		bytes += line.size() + 1;
		run(history, line, "/src");
	}
	(void)history.vacuum_now();
	const lesh::ui::history_source::extent about = history.about_how_much();
	EXPECT_EQ(about.entries, 300u);
	EXPECT_GE(about.bytes, bytes);
	history_picker picker;
	picker.open(history, {});
	EXPECT_EQ(picker.entries(), 300u);
	EXPECT_EQ(ask(picker, "number").total, 300u);
}

TEST_F(UiHistoryPickerStore, EveryEntryCarriesItsTimeStatusAndDurationWhenAsked) {
	// ADR-0023 step 5 (B8): the index keeps when, exit status and duration per
	// entry, and a question that asks for them gets them for its window. One
	// that does not - Ctrl-R's plain list - gets none and pays for none.
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());
	tick();
	ASSERT_EQ(mine.add("make test", "/src/lesh"), add_status::added);
	mine.resolve_pending(2, 61'500);
	run(mine, "ls", "/home");   // never timed

	history_picker picker;
	picker.open(mine, "/src/lesh");
	lesh::leshper::picker_rows raw{};
	picker.answer("", history_picker::global, 0, 10, raw);
	ASSERT_EQ(raw.row_count, 2u);
	EXPECT_FALSE(raw.rows[0].facts.has_status) << "no facts asked, none given";
	EXPECT_EQ(raw.rows[0].facts.time, 0);
	EXPECT_EQ(raw.rows[0].facts.path, nullptr);
	EXPECT_EQ(std::string_view(raw.mode, raw.mode_length), "GLOBAL");

	picker.answer("", history_picker::global, 0, 10, raw,
	              lesh::leshper::picker_facts_numbers | lesh::leshper::picker_facts_path
	                  | lesh::leshper::picker_facts_time_text,
	              1'700'000'100);
	ASSERT_EQ(raw.row_count, 2u);
	EXPECT_EQ(raw.now, 1'700'000'100);
	const lesh::leshper::picker_facts& ls = raw.rows[0].facts;
	const lesh::leshper::picker_facts& make = raw.rows[1].facts;
	EXPECT_EQ(std::string_view(raw.rows[1].text, raw.rows[1].length), "make test");
	EXPECT_EQ(make.time, 1'700'000'001);
	EXPECT_EQ(make.duration_ms, 61'500);
	EXPECT_TRUE(make.has_status);
	EXPECT_EQ(make.status, 2);
	EXPECT_TRUE(make.own);
	EXPECT_EQ(std::string_view(make.path, make.path_length), "/src/lesh");
	EXPECT_EQ(make.time_text_length, 16u) << std::string_view(make.time_text, make.time_text_length);
	EXPECT_EQ(make.time_text[4], '-');
	EXPECT_EQ(make.time_text[13], ':');
	EXPECT_EQ(ls.duration_ms, -1) << "a command never timed reads as unknown";
	EXPECT_EQ(ls.status, 0);
	EXPECT_EQ(std::string_view(ls.path, ls.path_length), "/home");
	EXPECT_EQ(std::string_view(raw.mode, raw.mode_length), "GLOBAL");
	picker.answer("", history_picker::session, 0, 10, raw);
	EXPECT_EQ(std::string_view(raw.mode, raw.mode_length), "SESSION");
}

TEST(UiHistoryPicker, AVectorSourcesEntriesHaveNoFacts) {
	// A provider that knows only the text (A-13): unknown time, no duration.
	const vector_history_source history = source_of({"echo a"});
	history_picker picker;
	picker.open(history, {});
	lesh::leshper::picker_rows raw{};
	picker.answer("", 0, 0, 10, raw, lesh::leshper::picker_facts_numbers, 5);
	ASSERT_EQ(raw.row_count, 1u);
	EXPECT_EQ(raw.rows[0].facts.time, 0);
	EXPECT_EQ(raw.rows[0].facts.duration_ms, -1);
	EXPECT_FALSE(raw.rows[0].facts.own);
}

TEST_F(UiHistoryPickerStore, ASiblingsCommandMidSearchWaitsForTheNextOpen) {
	store sibling;
	sibling.set_automatic_vacuum(false);
	(void)sibling.open(_temp.dir());
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());
	run(mine, "echo one", "/");

	lesh::ui::editor_host host;
	host.set_history(&mine);
	lesh::leshper::picker_rows raw{};
	const std::string query = "echo";
	ASSERT_TRUE(host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
	                                                      .query = query.data(),
	                                                      .query_length = query.size(),
	                                                      .count = 10,
	                                                      .fresh = true},
	                           raw));
	EXPECT_EQ(raw.total, 1u);

	run(sibling, "echo two", "/");
	ASSERT_TRUE(drain_until(mine, [&] {
		history_picker probe;
		probe.open(mine, {});
		return probe.entries() == 2;
	}));
	ASSERT_TRUE(host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
	                                                      .query = query.data(),
	                                                      .query_length = query.size(),
	                                                      .count = 10},
	                           raw));
	EXPECT_EQ(raw.total, 1u) << "the list does not change under the user's typing";

	ASSERT_TRUE(host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
	                                                      .query = query.data(),
	                                                      .query_length = query.size(),
	                                                      .count = 10,
	                                                      .fresh = true},
	                           raw));
	EXPECT_EQ(raw.total, 2u) << "the next Ctrl-R sees it";
}

// ===========================================================================
// The kept index (#378): built once, this session's commands folded in
// ===========================================================================

namespace {

strings walk_of(history_picker& index, const store& storage, std::string_view pwd,
                std::string_view query) {
	index.open_walk(storage, pwd, query);
	strings out;
	std::string_view one;
	while (index.walk_next(one))
		out.emplace_back(one);
	index.end_walk();
	return out;
}

} // namespace

TEST_F(UiHistoryPickerStore, AFoldedCommandRanksFirstAndRetiresItsOlderCopy) {
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());
	run(mine, "git a", "/a");
	run(mine, "git b", "/b");

	history_picker index;
	EXPECT_EQ(walk_of(index, mine, "/a", "git"), (strings{"git a", "git b"}));

	// `git a` again, elsewhere: on top, with its new directory, and once.
	run(mine, "git a", "/b");
	EXPECT_EQ(walk_of(index, mine, "/a", "git"), (strings{"git a", "git b"}))
		<< "neither ran in /a now: the rank order alone";
	EXPECT_EQ(walk_of(index, mine, "/b", "git"), (strings{"git a", "git b"}));
	run(mine, "git b", "/a");
	EXPECT_EQ(walk_of(index, mine, "/b", "git"), (strings{"git a", "git b"}));
	EXPECT_EQ(walk_of(index, mine, "/a", "git"), (strings{"git b", "git a"}));
	EXPECT_EQ(index.builds(), 1u);
	EXPECT_EQ(index.folds(), 2u);

	// Ctrl-R reads the same kept index, retired copies left out.
	index.open(mine, "/a");
	const answer_of all = ask(index, "", history_picker::global);
	EXPECT_EQ(texts(all), (strings{"git b", "git a"}));
	EXPECT_EQ(texts(ask(index, "", history_picker::session)), (strings{"git b", "git a"}));
	EXPECT_EQ(texts(ask(index, "", history_picker::directory)), (strings{"git b"}));
	EXPECT_EQ(texts(ask(index, "a", history_picker::global)), (strings{"git a"}));
	EXPECT_EQ(index.builds(), 1u);
}

TEST_F(UiHistoryPickerStore, ASiblingsCommandOrAnEphemeralOneLeavingRebuilds) {
	store sibling;
	sibling.set_automatic_vacuum(false);
	(void)sibling.open(_temp.dir());
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());
	run(mine, "git mine", "/");

	history_picker index;
	EXPECT_EQ(walk_of(index, mine, "/", "git"), (strings{"git mine"}));
	EXPECT_EQ(index.builds(), 1u);

	run(sibling, "git theirs", "/");
	ASSERT_TRUE(drain_until(mine, [&] {
		history_picker probe;
		probe.open(mine, {});
		return probe.entries() == 2;
	}));
	EXPECT_EQ(walk_of(index, mine, "/", "git"), (strings{"git mine", "git theirs"}))
		<< "another session's command is not folded: the order below ours moved";
	EXPECT_EQ(index.builds(), 2u);

	run(mine, " git secret", "/");
	EXPECT_EQ(walk_of(index, mine, "/", "git"),
	          (strings{"git mine", "git theirs", " git secret"}));
	EXPECT_EQ(index.builds(), 2u) << "an ephemeral command is folded like any other";
	run(mine, "ls", "/");
	EXPECT_EQ(walk_of(index, mine, "/", "git"), (strings{"git mine", "git theirs"}))
		<< "and leaves at the next command, which the kept index cannot fold";
	EXPECT_EQ(index.builds(), 3u);
}

TEST(UiHistoryPickerKept, ASourceThatCannotSayRebuildsForEveryWalk) {
	vector_history_source history = source_of({"git a"});
	history_picker index;
	index.open_walk(history, {}, "git");
	history.append("git b");
	index.open_walk(history, {}, "git");
	std::string_view first;
	ASSERT_TRUE(index.walk_next(first));
	EXPECT_EQ(first, "git b");
	EXPECT_EQ(index.builds(), 2u);
}

TEST_F(UiHistoryPickerStore, ACtrlRThatRefreshesTheIndexEndsAQueryWalkWhichReopens) {
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(_temp.dir());
	run(mine, "git a", "/");
	run(mine, "git b", "/");

	lesh::ui::editor_host host;
	host.set_history(&mine);
	lesh::leshper::history_entry entry{};
	ASSERT_TRUE(host.carry_out(
		lesh::leshper::want_history{.index = 1, .fresh = true, .query = "git"}, entry));
	EXPECT_EQ(std::string_view(entry.text, entry.length), "git b");

	run(mine, "git c", "/");
	lesh::leshper::picker_rows raw{};
	ASSERT_TRUE(host.carry_out(
		lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY, .count = 10, .fresh = true}, raw));
	EXPECT_EQ(raw.total, 3u);
	EXPECT_FALSE(host.picker().walk_open()) << "the fold moved the walk's texts";

	ASSERT_TRUE(host.carry_out(lesh::leshper::want_history{.index = 2}, entry));
	EXPECT_EQ(std::string_view(entry.text, entry.length), "git b")
		<< "the walk reopened for the same query, over the refreshed index";
	EXPECT_EQ(host.picker().builds(), 1u);
	EXPECT_TRUE(host.picker().is_open())
		<< "the walk's refresh changed nothing, so the picker's session stands";
}

TEST(UiHistoryPickerHost, TheDirectoryIsTheShellsLogicalPwd) {
	lesh::testing::fake_knowledge knowledge;
	knowledge.set_variable("PWD", "/a");
	lesh::ui::editor_host host{&knowledge};
	lesh::ui::vector_history_source history{{"echo"}};
	host.set_history(&history);
	lesh::leshper::picker_rows raw{};
	ASSERT_TRUE(host.carry_out(
		lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY, .count = 10, .fresh = true},
		raw));
	EXPECT_GE(knowledge.variable_reads, 1);
	EXPECT_EQ(raw.total, 1u);
	ASSERT_TRUE(host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
	                                                      .filter = history_picker::directory,
	                                                      .count = 10},
	                           raw));
	EXPECT_EQ(raw.total, 0u) << "a vector source records no directory, so nothing ran here";
}

TEST(UiHistoryPickerHost, AnUnknownSourceIsNoPickerAndClosingLetsTheSnapshotGo) {
	lesh::ui::editor_host host;
	lesh::ui::vector_history_source history{{"echo"}};
	host.set_history(&history);
	lesh::leshper::picker_rows raw{};
	EXPECT_FALSE(host.carry_out(lesh::leshper::want_picker{.source = 99, .fresh = true}, raw));
	ASSERT_TRUE(host.carry_out(
		lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY, .count = 10, .fresh = true},
		raw));
	EXPECT_TRUE(host.picker().is_open());
	EXPECT_TRUE(host.carry_out(
		lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY, .closing = true}, raw));
	EXPECT_FALSE(host.picker().is_open());
	host.end_history_walk();
	EXPECT_FALSE(host.picker().is_open());
}
