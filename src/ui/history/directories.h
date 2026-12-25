#pragma once

// THE DIRECTORY STORE (#251): zoxide's database, kept by lesh itself.
//
// Every change of an interactive session's logical `$PWD` is a VISIT, and a
// visit adds one to the directory's rank and stamps its last access. `z foo
// bar` asks this store for the best-ranked directory matching its words. The
// rank, the frecency multipliers, the aging and the lazy drop are zoxide's
// (0.11.0, `src/db/`), to the constant, so a database imported from zoxide
// (`leshper import zoxide`) keeps its meaning here.
//
// A SEPARATE FILE, NOT A VIEW OF THE HISTORY. Every history entry does carry
// its `cwd`, but a command's directory is not a visit (ten commands in one
// directory are one visit to zoxide, and a `cd` that runs no command after it
// is still one), an imported zoxide rank cannot be written as history entries,
// and aging rewrites ranks, which an append-only history of commands has no
// way to say. So the store is its own small file, `directories.log`, beside
// `history.data` in the lesh data directory.
//
// THE HISTORY'S PATTERN, NOT A THIRD ONE. The file is an append log of frames
// in `log.h`'s format - the same header, CRC, resync and torn-tail rules - and
// it is shared live between terminals the way `history.new.log` is: every
// append takes `flock` (`locking.h`, with its bounded wait and its remote
// refusal), checks the descriptor still names the file, writes ONE frame and
// then reads the log's tail, so this session folds its own frame and every
// sibling's in FILE ORDER. That order is what makes every terminal hold the
// same ranks: the in-memory table is a deterministic fold of the log, aging
// included. A `file_watch` on the log and its directory says when a sibling
// wrote; it is drained ON USE (a query, a visit), never a loop topic, because
// nothing is drawn from this store at an idle prompt.
//
// THREE FRAME KINDS: a visit (path, time), an import (path, rank, time; merged
// by MAX, which is what makes a re-import change nothing) and a removal (the
// lazy drop of a directory that is gone). When the log holds many more frames
// than entries it is COMPACTED under the lock: the table is written as import
// frames to a temp file that is renamed over the log, and siblings, finding a
// different inode at their next use, read the new file from zero.
//
// THE VISIT IS THE HOT PATH: a hash lookup, a frame encoded into a buffer the
// store keeps, `flock`, two `stat`s, one `write`, one `pread` of the bytes just
// written, and the unlock - no allocation once the directory is known.
//
// ONE THREAD: the session's, at a command boundary or inside a builtin.
// `query` hands out views into the table that live until the next call that
// can mutate it (any of them, `query` included: it may drop a gone directory).

#include "substrate/file_watch.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/function_ref.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace lesh::ui::history {

// `_ZO_MAXAGE`'s default: when the ranks add up past this, every rank is
// scaled so they add up to 90% of it and any under 1 is dropped.
inline constexpr double k_directory_max_age = 10'000.0;

// zoxide's TTL for a directory that no longer exists: one not accessed for
// three MONTHS of thirty days is dropped when a query meets it; a newer one is
// only skipped (it may be on a volume that is not mounted).
inline constexpr std::uint64_t k_directory_ttl_seconds = 3ull * 30 * 24 * 60 * 60;

// The version byte of every frame in `directories.log`.
inline constexpr std::uint8_t k_directory_log_version = 1;

// zoxide's score: the rank times 4 within the hour, 2 within the day, 0.5
// within the week and 0.25 after that.
[[nodiscard]] double frecency(double rank, std::uint64_t last_accessed,
                              std::uint64_t now) noexcept;

// zoxide's keyword rule (`filter_by_keywords`), over a path and words that are
// ALREADY case-folded: the last word must occur in the last path component
// (its last occurrence, with no `/` after it), and each earlier word must
// occur, in order, before the one after it. No words match everything.
[[nodiscard]] bool matches_keywords(std::string_view folded_path,
                                    std::span<const tl::small_string> folded_words) noexcept;
// The same rule, and where each word matched: `starts[i]` is word i's offset in
// the path when it answers true and `starts` holds a slot per word (`zi`'s
// highlighting, #251). Shorter `starts` records nothing.
[[nodiscard]] bool matches_keywords(std::string_view folded_path,
                                    std::span<const tl::small_string> folded_words,
                                    std::span<std::size_t> starts) noexcept;

// ASCII case folding, which is what `matches_keywords` expects on both sides.
// zoxide folds Unicode too; lesh folds ASCII only (#251's recorded deviation).
void fold_case(std::string_view in, tl::small_string& out);

// What `open` found. Every field is a degradation the store runs through.
struct directory_open_report {
	// The directory could not be created: the store runs in memory.
	bool directory_unusable = false;
	// `directories.log` is open for appending.
	bool log_writable = false;
	// A sibling's append wakes this store's next use without a `stat`.
	bool watching = false;
	std::size_t entries = 0;
	std::size_t frames = 0;
	std::size_t discarded_bytes = 0;
};

// One question to the store.
struct directory_query {
	// The words, as typed; folded by the store.
	std::span<const std::string_view> words;
	// Seconds since the epoch, for the frecency.
	std::uint64_t now = 0;
	// Only directories that exist (zoxide's `query` without `--all`); meeting
	// one that does not, past the TTL, drops it.
	bool existing_only = true;
};

// How `best` ended, in zoxide's two failure wordings.
enum class jump_outcome : std::uint8_t {
	found,
	// "no match found"
	no_match,
	// "you are already in the only match"
	only_excluded,
};

// One directory as `leshper import zoxide` reads it.
struct imported_directory {
	tl::small_string path;
	double rank = 0;
	std::uint64_t last_accessed = 0;
};

// What an import did.
struct directory_import_report {
	// Rows read from the source.
	std::size_t read = 0;
	// New to this store.
	std::size_t added = 0;
	// Already here with a lower rank or an older access; raised to the import's.
	std::size_t raised = 0;
	// Already here at least as high: nothing written. A second import of the
	// same database is all `unchanged`.
	std::size_t unchanged = 0;
	// Refused: not absolute, a newline in it, or the home directory (zoxide's
	// default exclusion).
	std::size_t skipped = 0;
};

class directory_store {
public:
	// In memory only: visits and imports are folded, nothing is written. What a
	// unit test and a store whose directory is unusable run as.
	directory_store();
	~directory_store();

	directory_store(const directory_store&) = delete;
	directory_store& operator=(const directory_store&) = delete;

	// The file's name inside the lesh data directory.
	static constexpr const char* k_file_name = "directories.log";

	// Creates `directory` (0700), reads `directories.log` into the table and
	// opens it for appending; arms the watch.
	directory_open_report open(const tl::small_string& directory);

	// One visit of `path` at `now`. A path that is not absolute or holds a
	// newline is ignored; `excluded` (the home directory - zoxide's default
	// `_ZO_EXCLUDE_DIRS`) is REMOVED rather than ranked, as zoxide's `add` does.
	void visit(std::string_view path, std::uint64_t now, std::string_view excluded = {});

	// Calls `fn(path, score)` for every match, BEST FIRST, until it answers
	// false. The ranked API `z` and `zi` consume. Ties go to the more recent
	// access. Takes a sibling's writes first.
	void query(const directory_query& question,
	           tl::function_ref<bool(std::string_view path, double score)> fn);

	// Every directory in the table as it is now, in no order (#461).
	void for_each(tl::function_ref<void(std::string_view path, double rank,
	                                    std::uint64_t last_accessed)> fn) const {
		for (const entry_t& one : _entries)
			fn(one.path, one.rank, one.last_accessed);
	}

	// `z`'s question: the best match other than `exclude` (the current
	// directory), copied into `out`.
	jump_outcome best(const directory_query& question, std::string_view exclude,
	                  tl::small_string& out);

	// Merges `rows` by MAX of rank and of last access, and writes only the rows
	// that changed something. Idempotent.
	directory_import_report import(std::span<const imported_directory> rows,
	                               std::string_view excluded = {});

	// Takes what siblings wrote since the last use: a drain of the watch and,
	// when it fired (or there is none), the log's tail or - when the log was
	// replaced - the whole new log.
	void refresh();

	// As the history's (`store::set_gate`): a visit waits, and is not ranked, until
	// `gate` lets it be written.
	using gate_fn = bool (*)(void*);
	void set_gate(gate_fn gate, void* userdata) noexcept {
		_gate = gate;
		_gate_userdata = userdata;
	}
	void write_waiting() {
		if (!_pending.empty())
			refresh();
	}
	// A completion's refresh. Under a gate it takes the table as it is: siblings'
	// visits come with this shell's next one, and `z` looks for itself.
	void refresh_for_completion() {
		if (_gate == nullptr)
			refresh();
	}

	// Rewrites the log as one import frame per entry, under the lock. Runs on
	// its own when the log holds many more frames than entries; public for the
	// tests.
	void compact_now();

	// Test-only: called inside a compaction, after the new log is renamed in
	// and before this store has opened it - the window a sibling's append can
	// land in. Null in every shipping run. BORROWED, as the history store's
	// vacuum hook is: the caller keeps the callable alive until it sets null.
	void set_compaction_hook(tl::function_ref<void()> hook) noexcept { _compaction_hook = hook; }

	// --- Instruments -------------------------------------------------------
	[[nodiscard]] std::size_t size() const noexcept { return _entries.size(); }
	// The rank and last access of `path`, if it is in the table.
	[[nodiscard]] std::optional<std::pair<double, std::uint64_t>> entry(std::string_view path) const;
	// The sum of every rank, which aging keeps under `k_directory_max_age`.
	[[nodiscard]] double total_rank() const noexcept { return _total; }
	[[nodiscard]] std::size_t compactions() const noexcept { return _compactions; }
	[[nodiscard]] std::size_t log_rereads() const noexcept { return _rereads; }
	[[nodiscard]] std::size_t frames_since_compaction() const noexcept { return _frames; }
	// Times the table's index had to grow - zero across a warm visit.
	[[nodiscard]] std::size_t index_growths() const noexcept { return _index_growths; }
	// Bytes of frames a commit gave up on and has not written yet (#265).
	[[nodiscard]] std::size_t pending_bytes() const noexcept { return _pending.size(); }
	[[nodiscard]] int watch_fd() const noexcept { return _watch.fd(); }

private:
	struct entry_t {
		tl::small_string path;
		// `path`, ASCII-folded once, for the keyword match.
		tl::small_string folded;
		double rank = 0;
		std::uint64_t last_accessed = 0;
		std::uint64_t hash = 0;
	};
	struct candidate {
		double score;
		std::uint64_t last_accessed;
		std::uint32_t index;
	};

	// --- The table ----------------------------------------------------------
	[[nodiscard]] std::uint32_t find(std::string_view path, std::uint64_t hash) const noexcept;
	std::uint32_t insert(std::string_view path, std::uint64_t hash, double rank,
	                     std::uint64_t last_accessed);
	void remove_at(std::uint32_t index);
	void rebuild_index();
	void clear_table();
	void age();

	// --- The fold -------------------------------------------------------------
	// One frame's payload applied to the table. False for a payload this build
	// does not read, which the walk then steps over by its length.
	bool fold(std::span<const std::byte> payload);

	// --- The file -----------------------------------------------------------
	// The payload of one frame into `_payload`.
	void encode_visit(std::string_view path, std::uint64_t now);
	void encode_import(std::string_view path, double rank, std::uint64_t last_accessed);
	void encode_remove(std::string_view path);
	// Appends the framed bytes in `_framed` under the lock and folds the tail
	// (which includes them). With no log, folds `_framed` directly.
	//
	// `lock_wait` is how long a sibling's lock may hold it up (#366): the
	// visit after a command waits `k_lock_wait_seconds`, a refresh on the
	// query path none. Past it the frames stay pending; nothing is written
	// unlocked to a log a sibling may be compacting.
	void commit(double lock_wait);
	// Reads `[_offset, end)` and folds every whole frame in it.
	void read_tail();
	// Re-opens the log by name and re-reads it from zero: at `open`, and when
	// the name no longer means the descriptor's file.
	void reopen();
	[[nodiscard]] bool still_the_log() const noexcept;
	void compact_locked();

	tl::vector<entry_t> _entries;
	// Open addressing: `index + 1`, zero empty. Size a power of two.
	tl::vector<std::uint32_t> _slots;
	double _total = 0;

	tl::small_string _directory;
	tl::small_string _log_path;
	int _fd = -1;
	std::size_t _offset = 0;
	// Frames folded since the log was last compacted (or opened).
	std::size_t _frames = 0;
	file_watch _watch;

	// Reused buffers: the steady path allocates nothing.
	tl::vector<std::byte> _payload;
	tl::vector<std::byte> _framed;
	// Framed bytes a commit could not write because siblings compacted on every
	// try (#265) or held the lock past its wait (#366): written ahead of the
	// next commit's, or by the next refresh.
	tl::vector<std::byte> _pending;
	tl::vector<std::byte> _read;
	tl::vector<tl::small_string> _words;
	tl::vector<candidate> _candidates;
	tl::vector<tl::small_string> _drops;

	// Whole frames this build skipped - another version's, or a kind it does
	// not read - verbatim and in file order, for `compact_locked` to carry
	// into the new log. Empty unless a newer lesh shares the file.
	tl::vector<std::byte> _foreign;
	std::size_t _foreign_frames = 0;
	tl::function_ref<void()> _compaction_hook;
	gate_fn _gate = nullptr;
	void* _gate_userdata = nullptr;

	std::size_t _compactions = 0;
	std::size_t _rereads = 0;
	std::size_t _index_growths = 0;
};

// --- zoxide's own files ------------------------------------------------------

// zoxide 0.11's `db.txt`: one `<epoch> <rank> <path>` line per directory,
// whitespace-separated, a UTF-8 BOM and blank lines tolerated. A line that does
// not parse is counted in `bad` and skipped (zoxide refuses the whole file).
void parse_zoxide_text(std::string_view text, tl::vector<imported_directory>& out,
                       std::size_t& bad);

// zoxide 0.9-0.10's `db.zo`: bincode with fixed-width integers - a u32
// version (3), a u64 count, then per directory a u64-prefixed path, an f64 rank
// and a u64 last access, all little-endian. False for another version or a
// truncated file.
[[nodiscard]] bool parse_zoxide_binary(std::span<const std::byte> bytes,
                                       tl::vector<imported_directory>& out);

// Where `leshper import zoxide` looks when it is given no path, in order:
// `$_ZO_DATA_DIR`, then `$XDG_DATA_HOME/zoxide` (absolute only), then
// `~/.local/share/zoxide` (zoxide 0.11 uses it on macOS too), then on macOS
// `~/Library/Application Support/zoxide` (where 0.9-0.10 kept `db.zo`). Each
// directory is tried for `db.txt`, then `db.zo`.
[[nodiscard]] tl::vector<tl::small_string> zoxide_database_candidates(std::string_view zo_data_dir,
                                                                  std::string_view xdg_data_home,
                                                                  std::string_view home);

} // namespace lesh::ui::history
