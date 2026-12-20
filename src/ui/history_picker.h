#pragma once

// Ctrl-R's index (#251): the host's half of the history picker.
//
// THE EDITOR ASKS, THIS ANSWERS. The editor owns the query, the filter and the
// selection (`leshper::picker_state`); every keystroke that changes what the
// list shows raises `want_picker`, and `ui::editor_host` answers it from here,
// synchronously, inside the keystroke. So this file is where the ticket's cost
// rule lives: a keystroke over 100k entries must stay inside an interactive
// budget and must not allocate once the picker is warm.
//
// ONE SNAPSHOT PER PICKER SESSION. `open` takes a held cursor on the history
// (#253's `open_cursor`) and walks it ONCE, in the Shared-history order - this
// session's commands, then the others' by recency, every command line once at
// its highest rank (#248) - into an index; `close` lets it go. A sibling's
// command arriving while the user types is in the next Ctrl-R, never this one,
// so the list cannot reorder under the selection.
//
// THE INDEX. Every entry's bytes, ASCII-lowercased, in one arena with a NUL
// after each, in rank order - so the newest/own-first order IS the arena order
// and a match list is sorted by rank for free. Beside it, per entry, where its
// lowered bytes are and where its original bytes are (in the held snapshot,
// borrowed, never copied twice). The session filter is a PREFIX of the arena,
// because the own tiers come first in the walk; the directory filter is an
// index list built at open against the logical `$PWD`.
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
// UP WITH TEXT IS THE SAME INDEX (#378). `open_walk` answers Up/Down's query
// walk from it: the typed text as ONE string - spaces and all, not words, since
// a walk recalls lines that continue what was typed - in four tiers, the
// entries that begin with it run in the logical `$PWD`, then those that begin
// with it elsewhere, then the ones that only contain it, here and then
// elsewhere (owner, #378: atuin's directory tier). Within a tier the arena's
// order, which is the rank order, so no tier sorts. Smart case as for a word:
// an uppercase letter anywhere makes the whole of it case-sensitive. The scan
// is the arena scan a word gets; what is DEDUPED is decided per step, so a
// walk that stops at its first hit pays for one text in the table.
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
#include "leshtl/heap.h"
#include <string_view>

namespace lesh::ui {

class history_picker {
public:
	// The filters, in the order Ctrl-R cycles them (owner, #251).
	enum filter : std::uint32_t { global = 0, session = 1, directory = 2 };
	static constexpr std::uint32_t filter_count = 3;

	history_picker() = default;

	// Takes the snapshot: walks `source` once into the index. `pwd` is the
	// logical `$PWD` the directory filter compares each entry's `cwd` against.
	void open(const history_source& source, std::string_view pwd);

	// Lets the snapshot go. KEEPS every buffer's capacity, so the next `open` of
	// a history no larger allocates nothing for the index.
	void close() noexcept;

	[[nodiscard]] bool is_open() const noexcept { return _cursor != nullptr; }

	// The window `[first, first + count)` of the matches of `query` under
	// `which` (wrapped into the filter range), into `answer`. Every pointer in
	// `answer` is into this object and valid until the next `answer` or `close`.
	void answer(std::string_view query, std::uint32_t which, std::size_t first,
	            std::size_t count, leshper::picker_rows& answer);

	// --- Up with text (#378) ---------------------------------------------------

	// Opens the index on `source` against `pwd` and orders the matches of
	// `query` for a walk (the header's tiers). Called once per walk, when it
	// starts; `close` ends it, keeping every buffer's capacity like the picker's.
	void open_walk(const history_source& source, std::string_view pwd, std::string_view query);

	// The walk's next text, older in the order than the last; false past the
	// end. Each text once, never the query itself. Valid until `close`.
	[[nodiscard]] bool walk_next(std::string_view& text);

	// --- Instruments -------------------------------------------------------

	[[nodiscard]] std::size_t entries() const noexcept { return _entries.size(); }
	// Entries examined one at a time, and arena bytes scanned, since `open` - what
	// the tests assert the incremental rule with.
	[[nodiscard]] std::size_t entries_checked() const noexcept { return _checked; }
	[[nodiscard]] std::size_t arena_scans() const noexcept { return _scans; }

private:
	struct entry {
		std::uint32_t lowered = 0;   // offset into `_arena`
		std::uint32_t length = 0;
		const char* text = nullptr;  // the original bytes, in the held snapshot
	};

	// One query's words, split and classified once per question.
	struct word {
		std::string_view raw;        // as typed, for a case-sensitive match
		std::string_view lowered;    // into `_query_lowered`
		bool sensitive = false;
	};

	// One query the user passed through, and what it matched.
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

	void parse(std::string_view query);
	void parse_whole(std::string_view query);
	[[nodiscard]] bool entry_matches(std::uint32_t index, std::size_t from_word = 0,
	                                 std::size_t known = SIZE_MAX);
	void scan_range(std::uint32_t from, std::uint32_t to, tl::vector<std::uint32_t>& into);
	void narrow(const level& from, std::size_t from_word, tl::vector<std::uint32_t>& into);
	[[nodiscard]] const level& level_for(std::string_view query);
	void reset_levels(std::uint32_t which);

	[[nodiscard]] std::size_t base_size() const noexcept;
	[[nodiscard]] std::uint32_t base_at(std::size_t at) const noexcept;
	[[nodiscard]] std::size_t level_size(const level& one) const noexcept;
	[[nodiscard]] std::uint32_t level_at(const level& one, std::size_t at) const noexcept;

	void spans_of(const entry& one, tl::vector<leshper::picker_span>& into) const;

	tl::unique<history_cursor> _cursor;
	tl::small_string _arena;
	tl::vector<entry> _entries;
	std::size_t _own_prefix = 0;
	tl::vector<std::uint32_t> _here;

	std::uint32_t _filter = global;
	tl::vector<level> _levels;
	std::size_t _depth = 0;   // levels in use; the rest are idle capacity

	tl::small_string _query_lowered;
	tl::vector<word> _words;
	std::size_t _anchor = 0;  // the word the arena scan looks for

	// The query walk: its typed text, the matches in tier order, how far the
	// walk has read them, and the texts it has given, for the dedupe.
	tl::small_string _walk_query;
	tl::vector<std::uint32_t> _walk_hits;
	tl::vector<std::uint8_t> _walk_tiers;
	tl::vector<std::uint32_t> _walk_order;
	std::size_t _walk_at = 0;
	tl::name_table<bool> _walk_seen;

	tl::vector<leshper::picker_span> _spans;
	tl::vector<leshper::picker_row_view> _rows;
	tl::vector<std::size_t> _row_spans;   // where each row's spans start

	std::size_t _checked = 0;
	std::size_t _scans = 0;
};

} // namespace lesh::ui
