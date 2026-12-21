#pragma once

// Ctrl-R's index (#251), which is also Up-with-text's (#378): the host's half of
// the history picker.
//
// THE EDITOR ASKS, THIS ANSWERS. The editor owns the query, the filter and the
// selection (`leshper::picker_state`); every keystroke that changes what the
// list shows raises `want_picker`, and `ui::editor_host` answers it from here,
// synchronously, inside the keystroke. So this file is where the ticket's cost
// rule lives: a keystroke over 100k entries must stay inside an interactive
// budget and must not allocate once the picker is warm.
//
// THE INDEX IS KEPT, the sessions are not (#378). The index is built ONCE from a
// held cursor on the history (#253's `open_cursor`), in the Shared-history order
// - this session's commands, then the others' by recency, every command line
// once at its highest rank (#248) - and then kept for the life of the host. A
// picker session (`open`..`close`) or a query walk (`open_walk`..`end_walk`)
// first REFRESHES it from the source's `revision`:
//
//   - the same `layout` and nothing new: nothing at all, which is what makes the
//     first Up and the first Ctrl-R keystroke cost microseconds, not a walk of
//     the store;
//   - the same `layout` and new commands of this session's: each is FOLDED in
//     on top - appended to the arena, ranked first - and the older copy of its
//     text, wherever it was, is retired;
//   - another `layout` (a sibling's commands, a vacuum, a reload, an ephemeral
//     item leaving), or a source that cannot say: rebuilt.
//
// A refresh never happens inside a session, so a sibling's command arriving
// while the user types is in the next Ctrl-R, never this one, and the list
// cannot reorder under the selection. A refresh that changed the index ENDS the
// other kind of session (`is_open`, `walk_open` answer false), whose positions
// and handed-out texts it may have moved; the host reopens it on its next
// question.
//
// THE INDEX. Every entry's bytes twice, in two arenas with the same layout: as
// they are, and ASCII-lowercased, a NUL after each, so one offset names both. The
// BASE - what the build walked - is in rank order, so a match list over it is
// sorted by rank for free. FOLDED entries are appended after it and rank above
// it, newest last; a scan reads them back to front. A RETIRED entry keeps its
// place with its lowered bytes zeroed, so no scan can hit it, and a flag. Per
// entry beside that: its directory, interned, so the directory filter and the
// directory tier compare a number against the logical `$PWD`'s; and a hash of
// its text, so a fold finds the older copy with one pass over integers.
// Nothing borrows the history: the cursor is dropped as soon as the build ends,
// so a kept index pins no mapping a vacuum has since replaced.
//
// MATCHING (owner, #251): the query splits on spaces, every word must appear as
// a substring, in any order. SMART CASE PER WORD, fzf's rule (atuin measured
// smart-case too, on the owner's own database): a word with an uppercase ASCII
// letter matches case-sensitively, an all-lowercase word does not.
//
// INCREMENTAL. A query that EXTENDS the previous one can only match a subset of
// what that one matched - a longer word is a stricter substring, a new word is
// one more constraint, and a word gaining an uppercase letter goes from
// insensitive to sensitive, which is stricter still. So the matches are kept as
// a stack of levels, one per query the user has passed through: typing filters
// the top level's matches, Backspace pops back to a level already computed.
// When the level to narrow is still most of its base, narrowing would examine
// every entry one at a time, and a scan of the arena for the query's longest
// word is cheaper - so that is what runs; the answer is the same set.
//
// UP WITH TEXT (#378). `open_walk` answers Up/Down's query walk: the typed text
// as ONE string - spaces and all, not words, since a walk recalls lines that
// continue what was typed - in four tiers, the entries that begin with it run in
// the logical `$PWD`, then those that begin with it elsewhere, then the ones
// that only contain it, here and then elsewhere (owner, #378: atuin's directory
// tier). Within a tier the rank order, so no tier sorts. Smart case as for a
// word: an uppercase letter anywhere makes the whole of it case-sensitive. What
// is DEDUPED is decided per step, so a walk that stops at its first hit pays for
// one text in the table.
//
// ADR-0007: every member is a standard container or a `unique_ptr`.

#include "leshper/event.h"
#include "leshper/state.h"
#include "ui/history_search.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

class history_picker {
public:
	// The filters, in the order Ctrl-R cycles them (owner, #251).
	enum filter : std::uint32_t { global = 0, session = 1, directory = 2 };
	static constexpr std::uint32_t filter_count = 3;

	history_picker() = default;

	// Starts a picker session: refreshes the index from `source` and takes
	// `pwd`, the logical `$PWD`, for the directory filter.
	void open(const history_source& source, std::string_view pwd);

	// Ends the picker session. The index stays, with every buffer's capacity.
	void close() noexcept;

	[[nodiscard]] bool is_open() const noexcept { return _open && _open_at == _changes; }

	// The window `[first, first + count)` of the matches of `query` under
	// `which` (wrapped into the filter range), into `answer`. Every pointer in
	// `answer` is into this object and valid until the next `answer`, `close`
	// or refresh.
	//
	// `facts` (the `leshper::picker_facts_*` bits) says what each row carries
	// beside its text (ADR-0023 step 5): when it ran, its exit status and how
	// long it took, from the index's per-entry arrays; its directory; and its
	// time as local text. `now` is the clock the answer names, for the ages.
	void answer(std::string_view query, std::uint32_t which, std::size_t first,
	            std::size_t count, leshper::picker_rows& answer, std::uint32_t facts = 0,
	            std::int64_t now = 0);

	// --- Up with text (#378) ---------------------------------------------------

	// Starts a query walk: refreshes the index from `source` and orders the
	// matches of `query` against `pwd` (the header's tiers).
	void open_walk(const history_source& source, std::string_view pwd, std::string_view query);

	// The walk's next text, after the last in the order; false past the end or
	// once the walk has ended. Each text once, never the query itself. Valid
	// until the next refresh.
	[[nodiscard]] bool walk_next(std::string_view& text);

	void end_walk() noexcept { _walking = false; }
	[[nodiscard]] bool walk_open() const noexcept { return _walking && _walk_at_change == _changes; }

	// --- Instruments -------------------------------------------------------

	// Entries in the index, retired ones included.
	[[nodiscard]] std::size_t entries() const noexcept { return _entries.size(); }
	// Entries examined one at a time, and arena scans, since the last `open` -
	// what the tests assert the incremental rule with.
	[[nodiscard]] std::size_t entries_checked() const noexcept { return _checked; }
	[[nodiscard]] std::size_t arena_scans() const noexcept { return _scans; }
	// Full builds, and commands folded in, ever.
	[[nodiscard]] std::size_t builds() const noexcept { return _builds; }
	[[nodiscard]] std::size_t folds() const noexcept { return _folds; }
	// The heap the kept index holds, by capacity: the arenas, the per-entry
	// arrays and the interned directories' table.
	[[nodiscard]] std::size_t resident_bytes() const noexcept;
	// The share of it the per-entry facts take (ADR-0023 B8): when, exit
	// status and duration, twelve bytes an entry, by capacity.
	[[nodiscard]] std::size_t facts_bytes() const noexcept {
		return _facts.capacity() * sizeof(facts_row);
	}

private:
	static constexpr std::uint32_t k_no_directory = UINT32_MAX;

	struct entry {
		std::uint32_t offset = 0;    // into `_arena` and `_raw` alike
		std::uint32_t length = 0;
		std::uint32_t cwd = 0;       // interned; 0 is "not known"
		bool retired = false;
	};

	// WHAT THE PANEL'S COLUMNS SHOW (ADR-0023 B8), per entry, beside `entry`
	// rather than in it: a scan reads `_entries` and never these, so the hot
	// array stays sixteen bytes an entry. Twelve bytes here: unix seconds (0
	// unknown, good to 2106), the exit status, and milliseconds saturated at
	// `k_no_duration - 1` (49 days), `k_no_duration` being unknown.
	static constexpr std::uint32_t k_no_duration = UINT32_MAX;
	struct facts_row {
		std::uint32_t when = 0;
		std::int32_t exit_code = 0;
		std::uint32_t duration = k_no_duration;
	};

	// One query's words, split and classified once per question.
	struct word {
		std::string_view raw;        // as typed, for a case-sensitive match
		std::string_view lowered;    // into `_query_lowered`
		bool sensitive = false;
	};

	// One query the user passed through, and what it matched: entry indices in
	// rank order.
	struct level {
		tl::small_string query;
		tl::vector<std::uint32_t> matches;
		// The empty query's level: every entry of the filter's base, which is
		// not materialised - `base_at` answers it.
		bool whole_base = false;
		// Its word count. A longer query shares every word but the last of these
		// unchanged, so narrowing checks only from that word on.
		std::size_t words = 0;
	};

	// The index.
	void refresh(const history_source& source);
	void rebuild(const history_source& source);
	void fold(const history_cursor::item& one);
	bool append(std::string_view text, std::uint32_t cwd, const history_cursor::item& one);
	[[nodiscard]] std::string_view directory_name(std::uint32_t id) const noexcept;
	[[nodiscard]] std::uint32_t intern(std::string_view cwd);
	[[nodiscard]] std::uint32_t directory_of(std::string_view pwd) const;
	[[nodiscard]] std::string_view raw_of(const entry& one) const noexcept {
		return {_raw.data() + one.offset, one.length};
	}
	[[nodiscard]] std::string_view folded_of(const entry& one) const noexcept {
		return {_arena.data() + one.offset, one.length};
	}
	[[nodiscard]] bool is_own(std::size_t index) const noexcept {
		return index < _own_prefix || index >= _base;
	}

	// Matching.
	void parse(std::string_view query);
	void parse_whole(std::string_view query);
	[[nodiscard]] bool entry_matches(std::uint32_t index, std::size_t from_word = 0,
	                                 std::size_t known = SIZE_MAX);
	void scan_range(std::uint32_t from, std::uint32_t to, tl::vector<std::uint32_t>& into);
	void scan_ranked(bool own_only, tl::vector<std::uint32_t>& into);
	void narrow(const level& from, std::size_t from_word, tl::vector<std::uint32_t>& into);
	[[nodiscard]] const level& level_for(std::string_view query);
	void reset_levels(std::uint32_t which);
	void prepare_bases(std::uint32_t which);

	[[nodiscard]] std::size_t base_size() const noexcept;
	[[nodiscard]] std::uint32_t base_at(std::size_t at) const noexcept;
	[[nodiscard]] std::size_t level_size(const level& one) const noexcept;
	[[nodiscard]] std::uint32_t level_at(const level& one, std::size_t at) const noexcept;

	void spans_of(const entry& one, tl::vector<leshper::picker_span>& into) const;

	// --- The kept index ---
	const history_source* _source = nullptr;
	history_source::revision _revision;
	bool _built = false;
	tl::small_string _arena;   // lowered
	tl::small_string _raw;     // as recorded
	tl::vector<entry> _entries;
	tl::vector<facts_row> _facts;
	tl::vector<std::uint32_t> _hashes;
	std::size_t _base = 0;         // entries the build walked; the rest are folded
	std::size_t _own_prefix = 0;   // base entries that are this session's
	tl::name_table<std::uint32_t> _directories;   // cwd -> id, from 1
	// And back: id `n`'s bytes are `_directory_bytes` at `_directory_at[n - 1]`
	// up to the next one, for the path column and Inspect.
	tl::small_string _directory_bytes;
	tl::vector<std::uint32_t> _directory_at;
	// Bumped by every refresh that changed the index; a session opened at
	// another value is over.
	std::uint64_t _changes = 0;

	// --- A picker session ---
	bool _open = false;
	std::uint64_t _open_at = 0;
	std::uint32_t _here_id = k_no_directory;
	std::uint32_t _filter = global;
	// The filters' bases, live entries in rank order, made when first asked
	// after the index changed: everything (the session filter is its first
	// `_own_live`), and what ran in the session's directory.
	bool _order_ready = false;
	std::uint64_t _order_at = 0;
	tl::vector<std::uint32_t> _order;
	std::size_t _own_live = 0;
	bool _here_ready = false;
	std::uint32_t _here_for = k_no_directory;
	tl::vector<std::uint32_t> _here;
	tl::vector<level> _levels;
	std::size_t _depth = 0;   // levels in use; the rest are idle capacity

	tl::small_string _query_lowered;
	tl::vector<word> _words;
	std::size_t _anchor = 0;  // the word the arena scan looks for
	tl::vector<std::uint32_t> _folded_hits;   // a scan's hits among folded entries

	tl::vector<leshper::picker_span> _spans;
	tl::vector<leshper::picker_row_view> _rows;
	tl::small_string _time_texts;   // the window's `time_text`s, 16 bytes each
	tl::vector<std::size_t> _row_spans;   // where each row's spans start

	// --- A query walk: its typed text, the matches in tier order, how far the
	// walk has read them, and the texts it has given, for the dedupe ---
	bool _walking = false;
	std::uint64_t _walk_at_change = 0;
	tl::small_string _walk_query;
	tl::vector<std::uint32_t> _walk_hits;
	tl::vector<std::uint8_t> _walk_tiers;
	tl::vector<std::uint32_t> _walk_order;
	std::size_t _walk_at = 0;
	tl::name_table<bool> _walk_seen;

	std::size_t _checked = 0;
	std::size_t _scans = 0;
	std::size_t _builds = 0;
	std::size_t _folds = 0;
};

} // namespace lesh::ui
