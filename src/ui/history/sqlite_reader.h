#pragma once

// A READ-ONLY READER FOR ONE TABLE OF AN SQLITE 3 DATABASE (#251).
//
// `leshper import atuin` reads atuin's `history.db`, and this is all of SQLite
// it needs: the file header, the write-ahead log laid over it, the schema
// table, and one table b-tree walked in rowid order with its overflow chains.
// No SQL, no indexes, no writing, no locking.
//
// WHY NOT LIBSQLITE (ADR-0005 allows vendoring it). The job is a few percent of
// SQLite, and the amalgamation is ~9 MB of source and ~1 MB in the binary for
// it. And the one rule the owner set - never write to atuin's file - is one
// SQLite cannot keep for a database in WAL mode: a read-only connection to one
// still creates or writes the `-shm` index beside it, or fails, unless it is
// opened `immutable=1` - which promises that nothing else is writing, false
// while atuin runs. This reader opens both files `O_RDONLY` and writes nothing
// anywhere. The file format is frozen (sqlite.org/fileformat2.html: every
// version since 3.0.0 reads and writes it), so none of this goes stale.
//
// CONSISTENCY WITHOUT LOCKS. SQLite's readers hold a lock in the `-shm` file so
// a checkpoint cannot rewrite pages under them; this one cannot. It reads the
// log up to its last valid commit, then the pages it needs. A writer that keeps
// committing is harmless - frames past the snapshot's commit are never looked
// at. A CHECKPOINT that lands mid-read changes the main file, and a log RESTART
// changes the log's salts; `stable()` reports either, and the caller reads
// again. Every page, cell and record is bounds-checked, so even a read that
// raced something `stable()` cannot see is bounded and never crashes - a page
// that does not parse is an error, not a guess.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/function_ref.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <utility>
#include <span>
#include <string_view>

namespace lesh::ui::history::sqlite {

// One column of one row. `bytes` is valid only for the duration of the row
// callback: an overflowing record is reassembled into a buffer that the next
// row reuses.
struct value {
	enum class kind : std::uint8_t { null, integer, real, text, blob };
	kind type = kind::null;
	std::int64_t integer = 0;
	double real = 0.0;
	std::string_view bytes;
};

class reader {
public:
	reader() = default;
	~reader();

	reader(const reader&) = delete;
	reader& operator=(const reader&) = delete;

	// Opens `path` and, when it exists, `path-wal`, both read-only. False with
	// `error` set when the file is not an SQLite 3 database this reader can read
	// (UTF-16 text is refused rather than transcoded: atuin's is UTF-8).
	[[nodiscard]] bool open(std::string_view path, tl::small_string& error);

	// Calls `row` for every row of `table`, in rowid order, with the values of
	// `columns` in the order asked; a column the table does not have, or one a
	// row written before an `ALTER TABLE ADD COLUMN` lacks, reads as null.
	// `row` returns false to stop. False with `error` set when the table is
	// missing or a page on the way is malformed.
	using row_fn = tl::function_ref<bool(std::span<const value>)>;
	[[nodiscard]] bool scan(std::string_view table, std::span<const std::string_view> columns,
	                        row_fn row, tl::small_string& error);

	// Whether the files still hold the snapshot `open` took: the main file's
	// size and modification time, and the log's salts. False means a checkpoint
	// or a log restart landed since, and what was read may mix two states.
	[[nodiscard]] bool stable() const;

	// Pages the log overlays on the main file, for the tests.
	[[nodiscard]] std::size_t wal_pages() const noexcept { return _wal.size(); }

private:
	using payload_fn = tl::function_ref<bool(std::int64_t rowid, std::span<const std::uint8_t>)>;

	[[nodiscard]] bool read_wal(tl::small_string& error);
	[[nodiscard]] std::uint64_t wal_offset(std::uint32_t number) const noexcept;
	void set_wal_offset(std::uint32_t number, std::uint64_t offset);
	[[nodiscard]] const std::uint8_t* page(std::uint32_t number, tl::small_string& error);
	[[nodiscard]] bool walk(std::uint32_t number, int depth, payload_fn payload,
	                        tl::small_string& error);
	[[nodiscard]] bool payload_of(const std::uint8_t* cell, const std::uint8_t* end,
	                              std::int64_t& rowid, std::span<const std::uint8_t>& out,
	                              tl::small_string& error);

	int _db = -1;
	int _wal_fd = -1;
	std::uint32_t _page_size = 0;
	std::uint32_t _usable = 0;
	std::uint32_t _page_count = 0;
	bool _wal_big_endian = false;
	std::uint64_t _wal_salts = 0;
	std::int64_t _db_size = 0;
	std::int64_t _db_mtime_ns = 0;
	// Page number -> the byte offset of its newest committed frame's data in
	// the log.
	// Where the log holds a page: page number and the frame's data offset,
	// sorted by page number. A sorted array rather than one indexed by page,
	// because a log names any page number up to 2^32 and its size is not the
	// database's to bound.
	tl::vector<std::pair<std::uint32_t, std::uint64_t>> _wal;

	// Pages read so far, by number, kept for the reader's life: a table of 10k
	// rows is a few hundred pages, and a node map keeps each page's bytes where
	// they are while others are added.
	// Indexed by page number; an empty vector is a page not read yet.
	tl::vector<tl::vector<std::uint8_t>> _pages;
	tl::vector<std::uint8_t> _payload;   // an overflowing record, reassembled
	// Pages this scan has walked or followed, by number. A b-tree or overflow
	// page is used at most once, which bounds a scan by the file's own size.
	tl::vector<bool> _seen;
	bool _stop = false;                   // the row callback said stop
};

} // namespace lesh::ui::history::sqlite
