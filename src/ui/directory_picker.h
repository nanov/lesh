#pragma once

// `zi`'s index (#251): the host's half of the directory picker.
//
// THE HISTORY PICKER'S SHAPE, OVER THE DIRECTORY STORE. The editor owns the
// query and the selection (`leshper::picker_state`) and asks `want_picker`
// with source LESH_PICKER_DIRECTORIES; `ui::editor_host` answers from here,
// synchronously, inside the keystroke.
//
// ONE SNAPSHOT PER PICKER SESSION. `open` asks the store ONCE - `query` with no
// words, existing directories only, best first - and copies the paths into an
// arena, with an ASCII-folded twin at the same offsets. A visit another
// terminal scores while the list is up is in the next `zi`, never this one.
// The existence check is the store's and is paid at open, once per directory,
// as `zoxide query -l` pays it before fzf starts.
//
// MATCHING IS THE STORE'S RULE, NOT A SECOND ONE (`history::matches_keywords`):
// the words in order, the last one within the last path component. With no
// words the score does not depend on the query, so filtering the best-first
// snapshot gives the order a query with words would have - the store's order.
//
// NOT INCREMENTAL, deliberately. The keyword rule is not monotonic under typing
// - `foo` matches only a last component holding `foo`, `foo bar` matches
// `/foo/bar` - so a longer query cannot narrow the previous answer. A keystroke
// re-runs the rule over the snapshot, one `find` per path on a miss; at 10k
// directories that is well inside the budget (`lesh_directory_bench --zi`).
// Every buffer keeps its capacity, so a warm keystroke allocates nothing.
//
// ADR-0007: every member is a standard container.

#include "leshper/event.h"
#include "leshper/state.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

namespace history {
class directory_store;
}

class directory_picker {
public:
	// The header's word for the one filter there is.
	static constexpr std::string_view k_label = "dirs";

	directory_picker() = default;

	// Takes the snapshot: the store's existing directories, best first, scored
	// at `now` (seconds since the epoch).
	void open(history::directory_store& store, std::uint64_t now);

	// Lets the snapshot go, keeping every capacity.
	void close() noexcept;

	[[nodiscard]] bool is_open() const noexcept { return _open; }

	// The window `[first, first + count)` of the matches of `query`, into
	// `answer`. Every pointer in it is into this object, valid until the next
	// `answer` or `close`. The filter is always 0: directories have one.
	void answer(std::string_view query, std::size_t first, std::size_t count,
	            leshper::picker_rows& answer);

	// The editor accepted match number `index` of the last query answered: it is
	// copied out, to be taken by `take_choice`. Out of range records nothing.
	void accept(std::size_t index);

	// The accepted directory, once: true and the path into `out`, or false when
	// nothing was accepted since the last take.
	bool take_choice(tl::small_string& out);

	// --- Instruments -------------------------------------------------------
	[[nodiscard]] std::size_t entries() const noexcept { return _entries.size(); }
	// Paths the keyword rule has been asked about since `open`.
	[[nodiscard]] std::size_t paths_checked() const noexcept { return _checked; }

private:
	struct entry {
		std::uint32_t offset = 0;   // into `_paths` and `_folded` alike
		std::uint32_t length = 0;
	};

	void parse(std::string_view query);
	void rematch();

	bool _open = false;
	tl::small_string _paths;
	tl::small_string _folded;
	tl::vector<entry> _entries;

	// The query the matches are for, and its words, folded. `_words` is never
	// shrunk: `_word_count` of them are in use, so a query with no more words
	// than one already seen reuses their strings.
	tl::small_string _query;
	bool _matched = false;
	tl::vector<tl::small_string> _words;
	std::size_t _word_count = 0;
	tl::vector<std::uint32_t> _matches;

	tl::vector<std::size_t> _starts;
	tl::vector<leshper::picker_span> _spans;
	tl::vector<leshper::picker_row_view> _rows;
	tl::vector<std::size_t> _row_spans;

	tl::small_string _choice;
	bool _chosen = false;

	std::size_t _checked = 0;
};

} // namespace lesh::ui
