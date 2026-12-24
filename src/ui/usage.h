#pragma once

// WHAT IS USED MOST, FOR THE ORDER OF THE COMPLETIONS (#461).
//
// `cd pr` lists the directories visited most first, `gi` the commands run most,
// `git c` the subcommands. At most `k_moved` rows go to the top and the rest
// stays as it was; a row nobody has used never moves, and none is added.
//
// WHERE IT COMES FROM. The directories are `directory_store`'s. The commands are
// counted from the history: every line is parsed, with the aliases of now in
// place, and each command in it - in a pipeline, a `$( )`, behind `sudo` - is
// one use of its name and one of the words that follow it, in the directory the
// line ran in. Only memory holds the counts, and nothing in them is ever shown:
// they are asked about words a completion offers already.
//
// THE SCORE is zoxide's, as for the directories (`history::frecency`): the uses,
// times a factor for how long ago the last one was. A use in the current
// directory counts as `k_here`.
//
// HOW OFTEN IS IN THE HISTORY FILE (#473): it keeps a line once, with the number
// of its runs. When all but the last of them were it does not say, so the whole
// number counts in the last one's directory, and HALVES WITH EVERY MONTH since:
// a hundred runs last year are less than one of today, and a hundred last week
// are a hundred.
//
// WHEN. Nothing before the first completion. That one reads up to
// `k_inline_entries` lines on the spot (2 ms), which is all of a small history;
// the rest of a large one is read as idle work, a step at a time, and until it is
// done the commands keep the order they always had. From then on each completion
// reads only the lines that are new.
//
// ONE ORDER PER OPENING. `begin` settles the clock and the counts, and a popup
// that is still open for the same word gets the same ones again, so its rows
// never change places under the eye.

#include "leshper/state.h"
#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "spec/command_spec.h"
#include "ui/history_search.h"
#include "ui/line_context.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::ui {

namespace history {
class directory_store;
}

class completion_usage {
public:
	// The most rows that move.
	static constexpr std::size_t k_moved = 5;
	// What a use in the current directory counts for: a command of this project
	// goes before one used up to four times as often elsewhere, and no further.
	static constexpr std::uint32_t k_here = 4;
	// What a line's uses halve with, in seconds: thirty days.
	static constexpr std::uint64_t k_half_life = 30ull * 24 * 60 * 60;
	// Lines read inside the first completion, and per idle step.
	static constexpr std::size_t k_inline_entries = 4096;
	static constexpr std::size_t k_step_entries = 256;

	// What a list is ranked by.
	enum class by : std::uint8_t { nothing, commands, subcommands, directories };

	completion_usage() = default;
	completion_usage(const completion_usage&) = delete;
	completion_usage& operator=(const completion_usage&) = delete;
	LESH_TL_CLASS_HEAP

	// Both borrowed, both may be null.
	void attach(const history_source* history, history::directory_store* directories) noexcept {
		_history = history;
		_directories = directories;
	}
	// Called when there is work for `step`.
	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	// Seconds since the epoch; the tests' own.
	using clock_fn = std::uint64_t (*)();
	void set_clock(clock_fn clock) noexcept { _clock = clock; }

	// --- The counting --------------------------------------------------------

	[[nodiscard]] bool working() const noexcept { return _walk != nullptr; }
	// Reads `k_step_entries` more lines, if any are owed.
	void step(const syntax::alias_source* aliases) { (void)read(aliases, k_step_entries); }

	// --- One completion ------------------------------------------------------

	// The line in front of the word, and whether the list for it is still on the
	// screen. `here` is the current directory.
	void begin(std::string_view before, bool open, std::string_view here,
	           const syntax::alias_source* aliases);

	// `command`'s `node` may take a subcommand here: which of those `spec` lists
	// were used, for `by::subcommands`.
	void subcommands_of(std::string_view command, const spec::command_spec& spec, spec::index node);
	// The directory the offered names are in, absolute; more than one for CDPATH.
	void clear_directories() noexcept { _below.clear(); }
	void directories_in(std::string_view base);

	// Moves the used rows up, inside their group while there are any.
	void rank(by what, tl::vector<leshper::pager_candidate>& candidates, bool groups);

	// For the tests and the bench.
	struct counts {
		std::size_t subjects = 0;
		std::size_t tallies = 0;
		std::size_t bytes = 0;
	};
	[[nodiscard]] counts size() const noexcept;

private:
	static constexpr std::uint32_t k_none = UINT32_MAX;

	// A command's name (`git`), or its first words (`git`, `stash`, `pop`, a line
	// feed between them). The second kind is in its name's list.
	struct subject {
		std::uint32_t id = 0;
		std::uint32_t first_words = k_none;
		std::uint32_t next = k_none;
	};
	// The uses of one subject in one directory.
	struct tally {
		std::uint32_t subject = 0;
		std::uint32_t place = 0;
		float count = 0;  // the uses, halved by age
		std::uint32_t last = 0;
	};
	struct used {
		float weight = 0;
		std::uint32_t last = 0;
	};

	bool read(const syntax::alias_source* aliases, std::size_t most);
	void count(const history_cursor::item& line, const syntax::alias_source* aliases,
	           tl::buffer_pool& pool);
	void count_command(std::span<const std::string_view> words);
	void add(subject& what);
	subject& subject_for(std::string_view key);
	tally& tally_for(std::uint32_t subject, std::uint32_t place);
	void sum_up();
	[[nodiscard]] double score(const used& one) const noexcept;
	[[nodiscard]] double score_of(by what, const leshper::pager_candidate& one);

	const history_source* _history = nullptr;
	history::directory_store* _directories = nullptr;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	clock_fn _clock = nullptr;

	history_source::uses_mark _mark;
	tl::unique<history_cursor> _walk;
	tl::name_table<subject> _names;
	tl::vector<subject*> _subjects;  // by id
	tl::name_table<std::uint32_t> _places;
	tl::vector<tally> _tallies;
	tl::vector<std::uint32_t> _slots;  // open addressing: a tally's index + 1

	// The line being counted.
	word_list _words;
	tl::vector<std::string_view> _views;
	tl::small_string _key;
	tl::vector<std::uint32_t> _in_line;  // the subjects it has counted
	std::uint32_t _line_place = 0;
	std::uint32_t _line_when = 0;
	float _line_uses = 0;
	// The clock at the first count, which every line's age is measured from: a
	// use of next month is worth two of now, so that what is counted in a session
	// open that long compares.
	std::uint64_t _since = 0;

	// The opening.
	bool _begun = false;
	bool _ready = false;       // the commands were counted when it began
	bool _summed = false;
	bool _refreshed = false;
	tl::small_string _before;
	tl::small_string _here;
	std::uint64_t _now = 0;
	tl::vector<used> _used;    // by subject, for `_here`
	tl::name_table<used> _offered;
	tl::name_table<double> _below;
	tl::small_string _unquoted;
};

} // namespace lesh::ui
