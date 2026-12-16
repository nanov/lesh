// `leshper import atuin` (#251): the SQLite reader, the import, the builtin.
//
// The fixtures are real SQLite files made by `tests/fixtures/atuin/make.sh`
// with the sqlite3 CLI and atuin's own schema: 301 rows on 512-byte pages (so
// the table has interior pages), one 3000-byte command (so a record spills onto
// overflow pages), and a second copy whose last insert and one delete live only
// in the write-ahead log. A reader that got any of that wrong reads a different
// number of rows or a different command.

#include "ui/history/import.h"

#include "ui/history/locking.h"
#include "ui/history/sqlite_reader.h"
#include "ui/history/store.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::ui::history;

namespace {

const std::string k_fixtures = std::string{LESH_FIXTURE_DIR} + "/atuin";

struct read_row {
	std::string command;
	std::int64_t timestamp = 0;
	std::int64_t exit = 0;
	std::string cwd;
	bool deleted = false;
	bool missing_is_null = false;
};

std::vector<read_row> read_all(const std::string& path, std::string& error) {
	sqlite::reader db;
	std::vector<read_row> out;
	if (!db.open(path, error))
		return out;
	static constexpr std::string_view columns[] = {"command", "timestamp", "exit",
	                                               "cwd",     "deleted_at", "no_such_column"};
	if (!db.scan("history", columns, [&](std::span<const sqlite::value> got) {
		    read_row one;
		    one.command.assign(got[0].bytes);
		    one.timestamp = got[1].integer;
		    one.exit = got[2].integer;
		    one.cwd.assign(got[3].bytes);
		    one.deleted = got[4].type != sqlite::value::kind::null;
		    one.missing_is_null = got[5].type == sqlite::value::kind::null;
		    out.push_back(std::move(one));
		    return true;
	    }, error))
		out.clear();
	return out;
}

std::string bytes_of(const std::string& path) {
	std::ifstream in{path, std::ios::binary};
	return {std::istreambuf_iterator<char>{in}, {}};
}

void write_bytes(const std::string& path, const std::string& bytes) {
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::string> listing(const std::string& dir) {
	std::vector<std::string> out;
	for (const auto& one : std::filesystem::directory_iterator{dir})
		out.push_back(one.path().filename().string());
	std::sort(out.begin(), out.end());
	return out;
}

} // namespace

// ===========================================================================
// The reader
// ===========================================================================

TEST(UiHistorySqlite, ReadsEveryRowOfACheckpointedDatabaseInRowidOrder) {
	std::string error;
	const std::vector<read_row> rows = read_all(k_fixtures + "/main.db", error);
	ASSERT_EQ(rows.size(), 301u) << error;
	EXPECT_EQ(rows[0].command, "echo row 1");
	EXPECT_EQ(rows[0].timestamp, 1700000000000000000 + 1'000'000'000);
	EXPECT_EQ(rows[0].exit, 1);
	EXPECT_EQ(rows[0].cwd, "/dir/1");
	EXPECT_EQ(rows[299].command, "echo row 60");
	EXPECT_TRUE(rows[0].missing_is_null) << "a column the table lacks reads as null";
	const read_row& longest = rows[300];
	ASSERT_EQ(longest.command.size(), 3007u) << "the overflow chain was not followed whole";
	EXPECT_EQ(longest.command.substr(0, 11), "printf abab");
	EXPECT_EQ(longest.command.back(), 'b');
	EXPECT_EQ(longest.cwd, "/long") << "the column after an overflowing one";
}

TEST(UiHistorySqlite, TheWriteAheadLogIsLaidOverTheMainFile) {
	std::string error;
	sqlite::reader db;
	ASSERT_TRUE(db.open(k_fixtures + "/wal.db", error)) << error;
	EXPECT_GT(db.wal_pages(), 0u);
	const std::vector<read_row> rows = read_all(k_fixtures + "/wal.db", error);
	ASSERT_EQ(rows.size(), 302u) << error;
	EXPECT_EQ(rows.back().command, "make wal-only");
	EXPECT_EQ(rows.back().exit, 42);
	EXPECT_TRUE(rows[299].deleted) << "the update that lives only in the log";
	EXPECT_FALSE(rows[298].deleted);
}

TEST(UiHistorySqlite, ALogFrameThatFailsItsChecksumEndsTheLog) {
	const lesh::testing::temp_path temp;
	write_bytes(temp.file("h.db"), bytes_of(k_fixtures + "/wal.db"));
	std::string log = bytes_of(k_fixtures + "/wal.db-wal");
	log[32 + 24 + 100] ^= 0x5A;   // the first frame's page data
	write_bytes(temp.file("h.db-wal"), log);
	std::string error;
	const std::vector<read_row> rows = read_all(temp.file("h.db"), error);
	ASSERT_EQ(rows.size(), 301u) << "every frame from the broken one on is not the database: "
	                             << error;
	EXPECT_FALSE(rows[299].deleted);
}

TEST(UiHistorySqlite, ReadingWritesNothingBesideTheDatabase) {
	// The owner's rule: never write to atuin's file. A read-only libsqlite
	// connection to a WAL database would create `-shm` here.
	const lesh::testing::temp_path temp;
	write_bytes(temp.file("history.db"), bytes_of(k_fixtures + "/wal.db"));
	write_bytes(temp.file("history.db-wal"), bytes_of(k_fixtures + "/wal.db-wal"));
	const std::vector<std::string> before = listing(temp.dir());
	std::string error;
	ASSERT_EQ(read_all(temp.file("history.db"), error).size(), 302u) << error;
	EXPECT_EQ(listing(temp.dir()), before);
	EXPECT_EQ(bytes_of(temp.file("history.db")), bytes_of(k_fixtures + "/wal.db"));
	EXPECT_EQ(bytes_of(temp.file("history.db-wal")), bytes_of(k_fixtures + "/wal.db-wal"));
}

TEST(UiHistorySqlite, WhatIsNotADatabaseOrATableIsAnError) {
	const lesh::testing::temp_path temp;
	write_bytes(temp.file("text.db"), std::string(4096, 'x'));
	std::string error;
	sqlite::reader text;
	EXPECT_FALSE(text.open(temp.file("text.db"), error));
	EXPECT_EQ(error, "not an SQLite 3 database");
	sqlite::reader missing;
	EXPECT_FALSE(missing.open(temp.file("absent.db"), error));

	sqlite::reader db;
	ASSERT_TRUE(db.open(k_fixtures + "/main.db", error));
	static constexpr std::string_view columns[] = {"command"};
	EXPECT_FALSE(db.scan("nope", columns, [](std::span<const sqlite::value>) { return true; },
	                     error));
	EXPECT_EQ(error, "no table named nope");
}

TEST(UiHistorySqlite, ADamagedFileIsAnErrorOrFewerRowsNeverACrash) {
	// Every page, cell and record is bounds-checked; under the sanitized gate a
	// read past a buffer here is a red test. Random single-byte damage across
	// the whole file, a few hundred times.
	const std::string pristine = bytes_of(k_fixtures + "/main.db");
	const lesh::testing::temp_path temp;
	std::mt19937 random{251};
	for (int round = 0; round < 300; ++round) {
		std::string damaged = pristine;
		const std::size_t at = 100 + random() % (damaged.size() - 100);
		damaged[at] = static_cast<char>(random());
		write_bytes(temp.file("d.db"), damaged);
		std::string error;
		const std::vector<read_row> rows = read_all(temp.file("d.db"), error);
		EXPECT_LE(rows.size(), 302u);
	}
}

// ===========================================================================
// The import
// ===========================================================================

namespace {

class UiHistoryImport : public ::testing::Test {
protected:
	void SetUp() override {
		test_hooks::reset_locking_state();
		test_hooks::set_now_override(1'800'000'000);
	}
	void TearDown() override {
		test_hooks::clear_now_override();
		test_hooks::reset_locking_state();
	}

	struct found {
		bool present = false;
		std::uint64_t when = 0;
		std::int32_t exit_code = 0;
		std::string cwd;
		std::uint64_t session_id = 0;
		merged_entry::origin from = merged_entry::origin::session;
	};

	static found look_up(const store& storage, std::string_view cmd) {
		found out;
		storage.for_each_merged_newest_first([&](const merged_entry& one) {
			const std::string_view text{reinterpret_cast<const char*>(one.what.cmd.data()),
			                            one.what.cmd.size()};
			if (text != cmd)
				return true;
			out.present = true;
			out.when = one.what.when;
			out.exit_code = one.what.exit_code;
			out.cwd.assign(reinterpret_cast<const char*>(one.what.cwd.data()), one.what.cwd.size());
			out.session_id = one.what.session_id;
			out.from = one.from;
			return false;
		});
		return out;
	}

	lesh::testing::temp_path _temp;
};

} // namespace

TEST_F(UiHistoryImport, OneRecordPerCommandCarryingItsNewestRun) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	std::string error;
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
	EXPECT_EQ(report.rows, 301u);
	EXPECT_EQ(report.imported, 121u) << "120 distinct `echo row N` and the long one";
	EXPECT_EQ(report.skipped, 180u);

	// `echo row 5` ran at i = 5, 125 and 245: the newest is kept, whole.
	const found five = look_up(target, "echo row 5");
	ASSERT_TRUE(five.present);
	EXPECT_EQ(five.when, 1'700'000'000u + 245);
	EXPECT_EQ(five.exit_code, 245 % 3);
	EXPECT_EQ(five.cwd, "/dir/" + std::to_string(245 % 4));
	EXPECT_EQ(five.session_id, 0xddddeeee00000001u) << "the low 64 bits of atuin's session";
	EXPECT_EQ(five.from, merged_entry::origin::blob) << "imported commands are others'";
}

TEST_F(UiHistoryImport, ASecondRunImportsNothing) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	std::string error;
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
	const std::string blob = bytes_of(_temp.file("history.data"));
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
	EXPECT_EQ(report.imported, 0u);
	EXPECT_EQ(report.skipped, 301u);
	EXPECT_EQ(bytes_of(_temp.file("history.data")), blob) << "nothing to import, nothing written";

	// And from a fresh store over the same directory: the file is the memory.
	store again;
	again.set_automatic_vacuum(false);
	(void)again.open(_temp.dir());
	ASSERT_TRUE(import_atuin(again, k_fixtures + "/main.db", report, error)) << error;
	EXPECT_EQ(report.imported, 0u);
}

TEST_F(UiHistoryImport, TheLogsRowsAndDeletionsAreHonoured) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	std::string error;
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/wal.db", report, error)) << error;
	EXPECT_EQ(report.imported, 122u);
	EXPECT_EQ(report.skipped, 180u);
	const found wal = look_up(target, "make wal-only");
	ASSERT_TRUE(wal.present);
	EXPECT_EQ(wal.exit_code, 42);
	EXPECT_EQ(wal.when, 1'700'002'000u);
	// `echo row 60` ran at i = 60, 180 and 300, and 300 was deleted.
	EXPECT_EQ(look_up(target, "echo row 60").when, 1'700'000'000u + 180);
}

TEST_F(UiHistoryImport, ANewerRunInLeshIsKeptAndOwnCommandsStillComeFirst) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	ASSERT_EQ(target.add("echo row 7", "/mine", false), add_status::added);
	import_report report;
	std::string error;
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
	EXPECT_EQ(report.imported, 120u) << "lesh's own run of `echo row 7` is newer";
	const found seven = look_up(target, "echo row 7");
	EXPECT_EQ(seven.cwd, "/mine");
	std::string first;
	static_cast<const lesh::ui::history_source&>(target).for_each_newest_first(
		[&first](std::string_view cmd) {
			first.assign(cmd);
			return false;
		});
	EXPECT_EQ(first, "echo row 7") << "this session's command ranks before every import";
}

TEST_F(UiHistoryImport, AFileThatIsNotADatabaseImportsNothing) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	write_bytes(_temp.file("bogus.db"), "hello");
	import_report report;
	std::string error;
	EXPECT_FALSE(import_atuin(target, _temp.file("bogus.db"), report, error));
	EXPECT_EQ(error, "not an SQLite 3 database");
	EXPECT_FALSE(std::filesystem::exists(_temp.file("history.data")));
}

// ===========================================================================
// The builtin
// ===========================================================================

namespace {

class UiHistoryImportBuiltin : public UiHistoryImport {
protected:
	lesh::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;

	std::string capture(std::string_view src) {
		const std::string path = _temp.file("capture.txt");
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > " + path + " 2>&1";
		lesh::runtime::tree_walking_executor ex{pool, state};
		const auto parsed = lesh::syntax::parse(pool, wrapped);
		(void)ex.run(parsed);
		return bytes_of(path);
	}
};

} // namespace

TEST_F(UiHistoryImportBuiltin, PrintsOneSummaryLineAndReadsTheShellsVariables) {
	import_console console{_temp.file("data")};
	state.set_history_console(&console);
	const std::string db = k_fixtures + "/main.db";
	EXPECT_EQ(capture("leshper import atuin " + db + "; echo st=$?"),
	          "imported 121, skipped 180\nst=0\n");
	EXPECT_EQ(capture("ATUIN_DB_PATH=" + db + "; leshper import atuin; echo st=$?"),
	          "imported 0, skipped 301\nst=0\n")
		<< "the default path honours $ATUIN_DB_PATH as the shell sees it";
	EXPECT_EQ(capture("unset ATUIN_DB_PATH; XDG_DATA_HOME=" + std::string{LESH_FIXTURE_DIR}
	                  + "; leshper import atuin 2>/dev/null; echo st=$?"),
	          "st=1\n")
		<< "$XDG_DATA_HOME/atuin/history.db, which the fixtures do not have";
	EXPECT_TRUE(std::filesystem::exists(_temp.file("data/history.data")));
	state.set_history_console(nullptr);
}

TEST_F(UiHistoryImportBuiltin, UsageErrorsAndNoHistory) {
	EXPECT_EQ(capture("leshper import 2>/dev/null; echo st=$?"), "st=2\n");
	EXPECT_EQ(capture("leshper import zsh 2>/dev/null; echo st=$?"), "st=2\n");
	EXPECT_EQ(capture("leshper import atuin a b 2>/dev/null; echo st=$?"), "st=2\n");
	EXPECT_EQ(capture("leshper import atuin /x 2>&1; echo st=$?"),
	          "lesh:1:3: leshper: import: no history in this shell\nst=1\n");
}
