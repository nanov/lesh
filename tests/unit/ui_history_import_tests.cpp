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
#include "leshtl_print.h"
#include "cpu_clock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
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

std::vector<read_row> read_all(const std::string& path, lesh::tl::small_string& error) {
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
	lesh::tl::small_string error;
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
	lesh::tl::small_string error;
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
	lesh::tl::small_string error;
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
	lesh::tl::small_string error;
	ASSERT_EQ(read_all(temp.file("history.db"), error).size(), 302u) << error;
	EXPECT_EQ(listing(temp.dir()), before);
	EXPECT_EQ(bytes_of(temp.file("history.db")), bytes_of(k_fixtures + "/wal.db"));
	EXPECT_EQ(bytes_of(temp.file("history.db-wal")), bytes_of(k_fixtures + "/wal.db-wal"));
}

TEST(UiHistorySqlite, WhatIsNotADatabaseOrATableIsAnError) {
	const lesh::testing::temp_path temp;
	write_bytes(temp.file("text.db"), std::string(4096, 'x'));
	lesh::tl::small_string error;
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
	// the whole file - the 100-byte header included, where the page size, the
	// page count and the encoding live - a few hundred times, and a hundred
	// more aimed at the header alone.
	const std::string pristine = bytes_of(k_fixtures + "/main.db");
	const lesh::testing::temp_path temp;
	std::mt19937 random{251};
	for (int round = 0; round < 400; ++round) {
		std::string damaged = pristine;
		const std::size_t at = round < 100 ? random() % 100 : random() % damaged.size();
		damaged[at] = static_cast<char>(random());
		write_bytes(temp.file("d.db"), damaged);
		lesh::tl::small_string error;
		const auto started = lesh::testing::thread_cpu_clock::now();
		const std::vector<read_row> rows = read_all(temp.file("d.db"), error);
		EXPECT_LE(rows.size(), 302u);
		EXPECT_LT(lesh::testing::thread_cpu_clock::now() - started, std::chrono::seconds{1})
			<< "damage at byte " << at;
	}
}

// ---------------------------------------------------------------------------
// Hostile files (#251 review): a page count the file cannot hold, a b-tree
// that reaches one page many ways or loops, an overflow chain that loops. Each
// must be an error, quickly - in time proportional to the file, not to the
// count it claims.
// ---------------------------------------------------------------------------

namespace {

constexpr std::size_t k_page = 512;

void put_be16(std::string& out, std::size_t at, std::uint32_t v) {
	out[at] = static_cast<char>(v >> 8);
	out[at + 1] = static_cast<char>(v);
}

void put_be32(std::string& out, std::size_t at, std::uint32_t v) {
	for (int i = 0; i < 4; ++i)
		out[at + static_cast<std::size_t>(i)] = static_cast<char>(v >> (24 - 8 * i));
}

std::string varint_of(std::uint64_t v) {
	// Seven bits a byte, big-endian; never more than the eight-byte form here.
	std::string out;
	do {
		out.insert(out.begin(), static_cast<char>(v & 0x7F));
		v >>= 7;
	} while (v != 0);
	for (std::size_t i = 0; i + 1 < out.size(); ++i)
		out[i] = static_cast<char>(out[i] | 0x80);
	return out;
}

// A record of text columns (and one integer for the schema's rootpage).
std::string record_of(std::initializer_list<std::string_view> texts, std::int64_t rootpage = -1) {
	std::string header;
	std::string body;
	std::size_t index = 0;
	for (const std::string_view text : texts) {
		if (index++ == 3 && rootpage >= 0) {
			header += varint_of(1);
			body += static_cast<char>(rootpage);
		}
		header += varint_of(13 + 2 * text.size());
		body += text;
	}
	return varint_of(header.size() + 1) + header + body;
}

// A database of `pages` 512-byte pages: page 1 is the schema leaf naming table
// `history` rooted at page 2; the rest is the caller's. The header claims
// `claimed` pages (0 for the honest count).
std::string database(std::size_t pages, std::uint32_t claimed = 0) {
	std::string db(pages * k_page, '\0');
	std::memcpy(db.data(), "SQLite format 3", 16);
	put_be16(db, 16, k_page);
	db[18] = db[19] = 1;
	db[21] = 64;
	db[22] = db[23] = 32;
	put_be32(db, 24, 7);                                    // change counter
	put_be32(db, 28, claimed != 0 ? claimed : static_cast<std::uint32_t>(pages));
	put_be32(db, 44, 4);                                    // schema format
	put_be32(db, 56, 1);                                    // UTF-8
	put_be32(db, 92, 7);                                    // valid for
	put_be32(db, 96, 3045000);
	const std::string schema = record_of(
		{"table", "history", "history", "CREATE TABLE history (command text, cwd text)"}, 2);
	const std::string leaf = varint_of(schema.size()) + varint_of(1) + schema;
	const std::size_t at = k_page - leaf.size();
	db[100] = 0x0D;
	put_be16(db, 103, 1);
	put_be16(db, 105, static_cast<std::uint32_t>(at));
	put_be16(db, 108, static_cast<std::uint32_t>(at));
	std::memcpy(db.data() + at, leaf.data(), leaf.size());
	return db;
}

// Page `number` (1-based) as an interior table page with `pointers` cell
// pointers all at ONE cell whose left child is `child`, and `right` as its
// right-most child.
void interior(std::string& db, std::size_t number, std::uint32_t child, std::uint32_t right,
              std::uint32_t pointers) {
	const std::size_t base = (number - 1) * k_page;
	const std::size_t cell = k_page - 8;
	db[base] = 0x05;
	put_be16(db, base + 3, pointers);
	put_be16(db, base + 5, static_cast<std::uint32_t>(cell));
	put_be32(db, base + 8, right);
	for (std::uint32_t i = 0; i < pointers; ++i)
		put_be16(db, base + 12 + 2 * i, static_cast<std::uint32_t>(cell));
	put_be32(db, base + cell, child);
	db[base + cell + 4] = 1;   // the key, a one-byte varint
}

// Page `number` as a leaf holding one row: `command`.
void leaf(std::string& db, std::size_t number, std::string_view command) {
	const std::size_t base = (number - 1) * k_page;
	const std::string payload = record_of({command, "/w"});
	const std::string cell = varint_of(payload.size()) + varint_of(1) + payload;
	const std::size_t at = k_page - cell.size();
	db[base] = 0x0D;
	put_be16(db, base + 3, 1);
	put_be16(db, base + 5, static_cast<std::uint32_t>(at));
	put_be16(db, base + 8, static_cast<std::uint32_t>(at));
	std::memcpy(db.data() + base + at, cell.data(), cell.size());
}

// A WAL over `db` holding one commit frame - page `number`'s bytes as they
// are in `db` - that claims the database is `commit` pages long.
std::string wal_over(const std::string& db, std::uint32_t number, std::uint32_t commit) {
	const auto be32_at = [](const std::string& s, std::size_t at) {
		std::uint32_t v = 0;
		for (std::size_t i = 0; i < 4; ++i)
			v = v << 8 | static_cast<std::uint8_t>(s[at + i]);
		return v;
	};
	// Big-endian checksums (magic's low bit set), the simpler to write here.
	const auto sum = [&](std::uint32_t s[2], const std::string& data, std::size_t at,
	                     std::size_t length) {
		for (std::size_t i = 0; i + 8 <= length; i += 8) {
			s[0] += be32_at(data, at + i) + s[1];
			s[1] += be32_at(data, at + i + 4) + s[0];
		}
	};
	std::string wal(32 + 24 + k_page, '\0');
	put_be32(wal, 0, 0x377F0683u);
	put_be32(wal, 4, 3007000u);
	put_be32(wal, 8, k_page);
	put_be32(wal, 16, 0x11111111u);
	put_be32(wal, 20, 0x22222222u);
	std::uint32_t s[2] = {0, 0};
	sum(s, wal, 0, 24);
	put_be32(wal, 24, s[0]);
	put_be32(wal, 28, s[1]);
	put_be32(wal, 32, number);
	put_be32(wal, 36, commit);
	put_be32(wal, 40, 0x11111111u);
	put_be32(wal, 44, 0x22222222u);
	std::memcpy(wal.data() + 56, db.data() + (number - 1) * k_page, k_page);
	sum(s, wal, 32, 8);
	sum(s, wal, 56, k_page);
	put_be32(wal, 48, s[0]);
	put_be32(wal, 52, s[1]);
	return wal;
}

// Reads `path` and answers the error, asserting it took under a second - a
// bound loose enough for the sanitized debug build, and four hundred times what
// a 4 KiB file needs.
std::string hostile(const std::string& path, std::size_t& rows) {
	lesh::tl::small_string error;
	const auto started = lesh::testing::thread_cpu_clock::now();
	rows = read_all(path, error).size();
	EXPECT_LT(lesh::testing::thread_cpu_clock::now() - started, std::chrono::seconds{1});
	return error;
}

// Seven interior pages, each pointing 240 ways at the next, over one leaf:
// 241^6 paths through nine pages. The reviewer's file.
std::string a_dag(std::uint32_t claimed) {
	std::string db = database(9, claimed);
	for (std::uint32_t page = 2; page <= 8; ++page)
		interior(db, page, page + 1, page + 1, 240);
	leaf(db, 9, "echo once");
	return db;
}

} // namespace

TEST(UiHistorySqlite, TheHonestDagFixtureIsWellFormedEnoughToReach) {
	// The builder's control: one interior page, one pointer, one leaf, reads.
	const lesh::testing::temp_path temp;
	std::string db = database(3);
	interior(db, 2, 3, 3, 0);
	leaf(db, 3, "echo once");
	write_bytes(temp.file("ok.db"), db);
	lesh::tl::small_string error;
	const std::vector<read_row> rows = read_all(temp.file("ok.db"), error);
	ASSERT_EQ(rows.size(), 1u) << error;
	EXPECT_EQ(rows[0].command, "echo once");
	EXPECT_EQ(rows[0].cwd, "/w");
}

TEST(UiHistorySqlite, ABTreeThatReachesOnePageManyWaysIsAnErrorEvenUnderAnInflatedCount) {
	const lesh::testing::temp_path temp;
	for (const std::uint32_t claimed : {0u, 0xFFFFFFFFu}) {
		write_bytes(temp.file("dag.db"), a_dag(claimed));
		std::size_t rows = 0;
		EXPECT_EQ(hostile(temp.file("dag.db"), rows), "a b-tree that does not end") << claimed;
		EXPECT_EQ(rows, 0u);
	}
}

TEST(UiHistorySqlite, AWalCommitThatClaimsFourBillionPagesIsClampedToTheFiles) {
	const lesh::testing::temp_path temp;
	const std::string db = a_dag(0);
	write_bytes(temp.file("w.db"), db);
	write_bytes(temp.file("w.db-wal"), wal_over(db, 2, 0xFFFFFFFFu));
	sqlite::reader probe;
	lesh::tl::small_string error;
	ASSERT_TRUE(probe.open(temp.file("w.db"), error)) << error;
	ASSERT_EQ(probe.wal_pages(), 1u) << "the frame's checksums are what the reader computes";
	std::size_t rows = 0;
	EXPECT_EQ(hostile(temp.file("w.db"), rows), "a b-tree that does not end");
}

TEST(UiHistorySqlite, ACycleOfInteriorPagesIsAnError) {
	// Two pages, each pointing 240 ways at the other: the depth limit alone
	// would allow 241^40 visits.
	const lesh::testing::temp_path temp;
	std::string db = database(3, 0xFFFFFFFFu);
	interior(db, 2, 3, 3, 240);
	interior(db, 3, 2, 2, 240);
	write_bytes(temp.file("cycle.db"), db);
	std::size_t rows = 0;
	EXPECT_EQ(hostile(temp.file("cycle.db"), rows), "a b-tree that does not end");
}

TEST(UiHistorySqlite, ASelfReferencingOverflowChainIsAnError) {
	// One cell spilling onto page 3, whose next overflow page is page 3. Under
	// an inflated count, a cell claiming 2 GiB was four billion hops and 2 GiB
	// reassembled; one claiming 1000 bytes - which the file could carry - must
	// still stop at the second visit of page 3. Both sizes keep 39 bytes local.
	const lesh::testing::temp_path temp;
	for (const std::uint64_t size : {std::uint64_t{1} << 31, std::uint64_t{1000}})
	for (const std::uint32_t claimed : {0u, 0xFFFFFFFFu}) {
		std::string db = database(3, claimed);
		const std::size_t base = k_page;   // page 2
		const std::string cell = varint_of(size) + varint_of(1);
		// `least` for 512-byte pages: (512 - 12) * 32 / 255 - 23 = 39 local bytes.
		std::string whole = cell + std::string(39, 'x');
		whole += std::string(4, '\0');
		const std::size_t at = k_page - whole.size();
		db[base] = 0x0D;
		put_be16(db, base + 3, 1);
		put_be16(db, base + 5, static_cast<std::uint32_t>(at));
		put_be16(db, base + 8, static_cast<std::uint32_t>(at));
		std::memcpy(db.data() + base + at, whole.data(), whole.size());
		put_be32(db, base + at + whole.size() - 4, 3);   // first overflow page
		put_be32(db, 2 * k_page, 3);                      // page 3's next: itself
		write_bytes(temp.file("overflow.db"), db);
		std::size_t rows = 0;
		const std::string error = hostile(temp.file("overflow.db"), rows);
		EXPECT_TRUE(error == "a broken overflow chain" || error == "a cell past its page") << error;
		EXPECT_EQ(rows, 0u);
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
		std::uint32_t runs = 0;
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
			out.runs = one.what.runs;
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
	lesh::tl::small_string error;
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
	EXPECT_EQ(five.runs, 3u);
}

TEST_F(UiHistoryImport, ASecondRunImportsNothing) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	lesh::tl::small_string error;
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

TEST_F(UiHistoryImport, ACommandLeshAlreadyHasTakesTheLargerCountOnce) {
	// `echo row 5` ran three times in atuin, and later once here.
	{
		store before;
		before.set_automatic_vacuum(false);
		(void)before.open(_temp.dir());
		(void)before.add("echo row 5", "/here", false);
		ASSERT_TRUE(before.save());
	}
	for (int again = 0; again < 2; ++again) {
		store target;
		target.set_automatic_vacuum(false);
		(void)target.open(_temp.dir());
		import_report report;
		lesh::tl::small_string error;
		ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
		EXPECT_EQ(report.imported, again == 0 ? 120u : 0u);
		EXPECT_EQ(report.imported + report.skipped, report.rows);
		const found five = look_up(target, "echo row 5");
		EXPECT_EQ(five.runs, 3u);
		EXPECT_EQ(five.cwd, "/here");
	}
}

TEST_F(UiHistoryImport, TheLogsRowsAndDeletionsAreHonoured) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	lesh::tl::small_string error;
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
	lesh::tl::small_string error;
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

TEST_F(UiHistoryImport, UnderTheCapTheGenuinelyOldestGoWhicheverHistoryTheyCameFrom) {
	// lesh's own three commands are in the blob at 1.8e9; every atuin row is
	// from 1.7e9. Past the cap, the import's oldest must go - not lesh's, as
	// they did when imported records were merged as the most recently seen.
	{
		// An earlier session, whose commands are in the blob and nowhere else.
		store earlier;
		earlier.set_automatic_vacuum(false);
		(void)earlier.open(_temp.dir());
		for (const char* mine : {"make mine", "git mine", "ls mine"})
			ASSERT_EQ(earlier.add(mine, "/mine", false), add_status::added);
		ASSERT_EQ(earlier.vacuum_now().status, vacuum_status::renamed);
	}
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());

	target.set_vacuum_cap(100);
	import_report report;
	lesh::tl::small_string error;
	ASSERT_TRUE(import_atuin(target, k_fixtures + "/main.db", report, error)) << error;
	EXPECT_EQ(report.imported, 97u) << "121 to import, 24 over a cap of 100 with lesh's 3";
	EXPECT_EQ(report.skipped, 204u) << "the 180 skips and the 24 the cap took";
	EXPECT_EQ(report.imported + report.skipped, report.rows);

	store fresh;
	fresh.set_automatic_vacuum(false);
	(void)fresh.open(_temp.dir());
	for (const char* mine : {"make mine", "git mine", "ls mine"})
		EXPECT_TRUE(look_up(fresh, mine).present) << mine;
	// atuin's oldest runs are the ones evicted. `echo row N` last ran at
	// i = 240 + N for N <= 60 and i = 120 + N above, so the 24 oldest of the 121
	// are N = 61..84 (i = 181..204), and N = 85 (i = 205) is the oldest kept.
	EXPECT_FALSE(look_up(fresh, "echo row 61").present);
	EXPECT_FALSE(look_up(fresh, "echo row 84").present);
	EXPECT_TRUE(look_up(fresh, "echo row 85").present);
	EXPECT_TRUE(look_up(fresh, "echo row 0").present);
	std::size_t held = 0;
	fresh.for_each_merged_newest_first([&held](const merged_entry&) {
		++held;
		return true;
	});
	EXPECT_EQ(held, 100u);
}

TEST_F(UiHistoryImport, ACheckpointThatTearsTheReadIsReadAgain) {
	// A checkpoint landing between `open` and `scan` usually shows up as a page
	// that does not parse - the scan's ERROR path - and `stable()` is what says
	// it was a race and not damage. Attempt 0: the main file is rewritten in
	// place mid-checkpoint (every page torn, one page longer). Attempt 1: the
	// checkpoint finishes, so what that attempt read changed under it too.
	// Attempt 2 reads a still file.
	const std::string db = _temp.file("history.db");
	const std::string pristine = bytes_of(k_fixtures + "/wal.db");
	write_bytes(db, pristine);
	write_bytes(db + "-wal", bytes_of(k_fixtures + "/wal.db-wal"));
	const auto in_place = [](const std::string& path, const std::string& bytes) {
		// `ofstream`'s truncation keeps the inode, as a checkpoint does.
		write_bytes(path, bytes);
	};
	std::vector<int> attempts;
	const auto tear = [&](int attempt) {
		attempts.push_back(attempt);
		if (attempt == 0) {
			std::string torn = pristine;
			std::fill(torn.begin() + 100, torn.end(), '\0');
			torn.append(512, '\0');
			in_place(db, torn);
		} else if (attempt == 1) {
			in_place(db, pristine);
		}
	};
	test_hooks::set_between_open_and_scan(tear);   // borrowed: `tear` outlives the import
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	import_report report;
	lesh::tl::small_string error;
	const bool imported = import_atuin(target, db, report, error);
	test_hooks::set_between_open_and_scan(nullptr);
	ASSERT_TRUE(imported) << error;
	EXPECT_EQ(attempts, (std::vector<int>{0, 1, 2}));
	EXPECT_EQ(report.retries, 2u);
	EXPECT_EQ(report.rows, 302u);
	EXPECT_EQ(report.imported, 122u);

	// A file that is damaged and STILL is an error at once, never a retry.
	std::string damaged = pristine;
	std::fill(damaged.begin() + 100, damaged.end(), '\0');
	write_bytes(db, damaged);
	attempts.clear();
	const auto count = [&](int attempt) { attempts.push_back(attempt); };
	test_hooks::set_between_open_and_scan(count);
	EXPECT_FALSE(import_atuin(target, db, report, error));
	test_hooks::set_between_open_and_scan(nullptr);
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(attempts, std::vector<int>{0});
	EXPECT_EQ(report.retries, 0u);
}

TEST_F(UiHistoryImport, AFileThatIsNotADatabaseImportsNothing) {
	store target;
	target.set_automatic_vacuum(false);
	(void)target.open(_temp.dir());
	write_bytes(_temp.file("bogus.db"), "hello");
	import_report report;
	lesh::tl::small_string error;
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
	lesh::tl::buffer_pool pool{1024 * 64};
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
