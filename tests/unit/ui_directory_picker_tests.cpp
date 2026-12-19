// `zi`'s index, from the host's side (#251).
//
// The editor's half - the query line, the selection, the closing question that
// names the accepted match - is `LeshperPicker*`'s; the nested read that opens
// it for a command is `UiPtyExecution`'s. This is what the HOST answers: the
// store's existing directories best first, the store's keyword rule, the spans
// that rule matched, and the choice an accept leaves behind.

#include "ui/directory_picker.h"
#include "ui/editor_host.h"
#include "ui/history/directories.h"
#include "ui/history/locking.h"

#include "leshper/abi.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::ui;

namespace {

[[nodiscard]] std::uint64_t now() noexcept {
	return static_cast<std::uint64_t>(std::time(nullptr));
}

std::vector<std::string> texts_of(const lesh::leshper::picker_rows& rows) {
	std::vector<std::string> out;
	for (std::size_t i = 0; i < rows.row_count; ++i)
		out.emplace_back(rows.rows[i].text, rows.rows[i].length);
	return out;
}

// Three real directories and one gone, ranked so the order is not the order
// they were made in.
class UiDirectoryPicker : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	history::directory_store store;
	std::string foo_bar, bar_foo, src_lesh, gone;

	void SetUp() override {
		history::test_hooks::reset_locking_state();
		foo_bar = scratch.dir() + "/foo/bar";
		bar_foo = scratch.dir() + "/bar/Foo";
		src_lesh = scratch.dir() + "/src/lesh";
		gone = scratch.dir() + "/gone";
		for (const std::string& one : {foo_bar, bar_foo, src_lesh})
			std::filesystem::create_directories(one);
		const std::uint64_t at = now();
		const std::vector<history::imported_directory> rows{
			{foo_bar, 2.0, at}, {bar_foo, 5.0, at}, {src_lesh, 9.0, at}, {gone, 20.0, at}};
		(void)store.import(rows);
	}
	void TearDown() override { history::test_hooks::reset_locking_state(); }
};

} // namespace

TEST_F(UiDirectoryPicker, OpensOnTheExistingDirectoriesBestFirst) {
	directory_picker picker;
	picker.open(store, now());
	EXPECT_EQ(picker.entries(), 3u) << "a directory that is gone is not offered";
	lesh::leshper::picker_rows rows{};
	picker.answer("", 0, 10, rows);
	EXPECT_EQ(std::string_view(rows.label, rows.label_length), "dirs");
	EXPECT_EQ(rows.filter, 0u);
	EXPECT_EQ(rows.total, 3u);
	EXPECT_EQ(texts_of(rows), (std::vector<std::string>{src_lesh, bar_foo, foo_bar}));
	EXPECT_EQ(rows.rows[0].span_count, 0u) << "no words, nothing highlighted";
}

TEST_F(UiDirectoryPicker, MatchesByTheStoresKeywordRuleAndMarksWhereEachWordMatched) {
	directory_picker picker;
	picker.open(store, now());
	lesh::leshper::picker_rows rows{};
	// zoxide's rule: the last word in the last component, case-folded.
	picker.answer("FOO", 0, 10, rows);
	EXPECT_EQ(texts_of(rows), (std::vector<std::string>{bar_foo}));
	// Words in order: `foo bar` is /foo/bar and not /bar/Foo.
	picker.answer("foo bar", 0, 10, rows);
	ASSERT_EQ(texts_of(rows), (std::vector<std::string>{foo_bar}));
	ASSERT_EQ(rows.rows[0].span_count, 2u);
	const std::size_t foo_at = foo_bar.size() - std::string_view{"foo/bar"}.size();
	EXPECT_EQ(rows.rows[0].spans[0].start, foo_at);
	EXPECT_EQ(rows.rows[0].spans[0].end, foo_at + 3);
	EXPECT_EQ(rows.rows[0].spans[1].start, foo_at + 4);
	EXPECT_EQ(rows.rows[0].spans[1].end, foo_at + 7);
	// The window is a window: the second match alone.
	picker.answer("", 1, 1, rows);
	EXPECT_EQ(rows.total, 3u);
	EXPECT_EQ(texts_of(rows), (std::vector<std::string>{bar_foo}));
	picker.answer("nothing-like-it", 0, 10, rows);
	EXPECT_EQ(rows.total, 0u);
	EXPECT_EQ(rows.row_count, 0u);
}

TEST_F(UiDirectoryPicker, AMovedWindowReusesTheMatches) {
	directory_picker picker;
	picker.open(store, now());
	lesh::leshper::picker_rows rows{};
	picker.answer("o", 0, 1, rows);
	const std::size_t checked = picker.paths_checked();
	picker.answer("o", 1, 1, rows);
	EXPECT_EQ(picker.paths_checked(), checked);
}

TEST_F(UiDirectoryPicker, AnAcceptLeavesTheChoiceToBeTakenOnce) {
	directory_picker picker;
	picker.open(store, now());
	lesh::leshper::picker_rows rows{};
	picker.answer("", 0, 10, rows);
	lesh::tl::small_string chosen;
	EXPECT_FALSE(picker.take_choice(chosen));
	picker.accept(99);
	EXPECT_FALSE(picker.take_choice(chosen)) << "out of range records nothing";
	picker.accept(1);
	picker.close();
	ASSERT_TRUE(picker.take_choice(chosen)) << "the choice outlives the snapshot";
	EXPECT_EQ(chosen, texts_of(rows)[1]);
	EXPECT_FALSE(picker.take_choice(chosen));
}

TEST_F(UiDirectoryPicker, TheHostAnswersTheDirectorySourceOnlyWithAStore) {
	editor_host host;
	lesh::leshper::want_picker open{};
	open.source = LESH_PICKER_DIRECTORIES;
	open.count = 10;
	open.fresh = true;
	lesh::leshper::picker_rows rows{};
	EXPECT_FALSE(host.carry_out(open, rows)) << "no store, no such source";

	host.set_visited(&store);
	ASSERT_TRUE(host.carry_out(open, rows));
	EXPECT_EQ(rows.total, 3u);
	// Ctrl-R in a `zi` picker asks for the next filter; there is one.
	open.fresh = false;
	open.filter = 1;
	ASSERT_TRUE(host.carry_out(open, rows));
	EXPECT_EQ(rows.filter, 0u);

	lesh::leshper::want_picker closing{};
	closing.source = LESH_PICKER_DIRECTORIES;
	closing.closing = true;
	closing.accepted = true;
	closing.first = 2;
	EXPECT_TRUE(host.carry_out(closing, rows));
	lesh::tl::small_string chosen;
	ASSERT_TRUE(host.take_directory_choice(chosen));
	EXPECT_EQ(chosen, foo_bar);

	// A cancel leaves nothing to take.
	ASSERT_TRUE(host.carry_out(open, rows));
	closing.accepted = false;
	EXPECT_TRUE(host.carry_out(closing, rows));
	EXPECT_FALSE(host.take_directory_choice(chosen));
}
