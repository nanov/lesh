#pragma once

// THE HOST SIDE OF `leshper::host` (#168 Phase B).
//
// One object filling the one door the editor has (`leshper/host.h`), over the
// two things the editor used to reach for itself:
//
//   `shell_knowledge` - the shell's alias, function and builtin tables, plus
//   the value of `$PATH`. `classify_command` walks the tables, then the
//   filesystem, and answers one of abi.h's LESH_COMMAND_* numbers. The `$PATH`
//   sweep was `registry.cpp`'s until Phase B; it is here now, with the only
//   `stat` on the highlighting path and beside the tables it follows.
//
//   `completer` - #94's override point, `ui::shell_completer` by default and
//   whatever `provider_bundle::completion` names otherwise. `carry_out` runs
//   it and hands back a VIEW of the answer.
//
// WHO CALLS WHAT. `classify_command` is `lesh_request_command_kind`'s answer and
// its caller is the highlighter's FIBER, off the keystroke path (F-22);
// `carry_out` is called inside an action, in the key's own turn, and is the one
// that writes `_answer`. All on one thread (ADR-0011), so both read the shell's
// tables directly: nothing executes while the editor turns.
//
// THE ANSWER'S LIFETIME, stated once and relied on by `completion_candidates`:
// `_answer` is a member, reused across Tabs so its capacity survives, and the
// event handed back points into it. It is valid until the next `carry_out`.
// That is long enough because the only reader is the action that asked, which
// copies each candidate into its own scratch before feeding the pager
// (`offer_completion`, builtin_actions.cpp).

#include "leshper/event.h"
#include "leshper/host.h"
#include "ui/completion.h"
#include "ui/directory_picker.h"
#include "ui/history_picker.h"
#include "ui/history_search.h"
#include "ui/shell_knowledge.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdint>
#include "leshtl/heap.h"
#include "ui/local_paths.h"
#include <string_view>

namespace lesh::ui {

class directory_cache;
namespace history {
class directory_store;
}

class editor_host final : public leshper::host {
public:
	// Both BORROWED and both allowed to be null. A null `knowledge` is "no shell
	// attached": every name classifies as LESH_COMMAND_UNKNOWN. A null
	// `completion` is "no completer wired up": `lesh_complete` answers
	// LESH_ERR_NOTFOUND, which `complete_word` treats as the ordinary nothing
	// Tab on an unmatched prefix is.
	explicit editor_host(const shell_knowledge* knowledge = nullptr,
	                     const completer* completion = nullptr) noexcept
		: _knowledge(knowledge), _completion(completion) {}

	// And the `$PATH` sweep answered from `directories` (#249) instead of a
	// `stat` per directory per name. BORROWED; null is the uncached sweep.
	editor_host(const shell_knowledge* knowledge, const completer* completion,
	            directory_cache* directories) noexcept
		: _knowledge(knowledge), _completion(completion), _directories(directories) {}

	// The history Up/Down walk (#253). BORROWED and nullable the same way: null
	// is "no history", and Up finds nothing. A setter rather than a constructor
	// argument so it composes with either constructor above.
	void set_history(const history_source* history) noexcept { _history = history; }

	[[nodiscard]] std::uint32_t classify_command(std::string_view name) const override;

	// An accepted line's last frame (#462). The tables and the cached listings
	// answer as ever, and a file on the system's own disk is asked; for one
	// anywhere else, what `classify_command` last said about the name on this
	// line, and with nothing said, false.
	[[nodiscard]] bool classify_command_at_once(std::string_view name,
	                                            std::uint32_t& kind) const override;

	// A command ran: the files may have changed, and so may the mounts.
	void command_boundary() noexcept {
		_told_count = 0;
		_local_read = false;
	}

	// What may be asked at once. A test refuses a directory here.
	[[nodiscard]] local_paths& local() const;

	void word_begins(std::string_view line, std::size_t cursor) override;

	[[nodiscard]] bool carry_out(const leshper::want_completion& what,
	                             leshper::completion_candidates& answer) override;

	// Up/Down's door (#253). A `fresh` question opens a cursor on the history
	// as it is NOW and holds it; every later question indexes into what that
	// cursor has yielded, pulling only the entries it has not reached yet. So a
	// step is amortised O(1) whatever the history's size, Down re-reads an entry
	// it already has, and a sibling's append mid-walk is in the NEXT walk's
	// snapshot, never this one's (the owner's stable walk).
	[[nodiscard]] leshper::refiltered_candidates carry_out(const leshper::want_refilter& what) override;

	[[nodiscard]] bool carry_out(const leshper::want_history& what,
	                             leshper::history_entry& answer) override;

	// Drops the held walk - its snapshot, and the mapping that snapshot may be
	// keeping alive. The session calls it when a line is accepted; a walk that
	// outlived its line would answer the next line's Up from an old view.
	void end_history_walk() noexcept;

	// Entries the held walk has pulled from its cursor. A test instrument: the
	// cost rule ("an Up step must not walk the whole store") is asserted by it.
	[[nodiscard]] std::size_t history_entries_walked() const noexcept { return _walked.size(); }

	// Ctrl-R's door (#251). A `fresh` question opens the picker's index on the
	// history as it is NOW and against the logical `$PWD` the shell holds now;
	// every later question is answered from that index, and `closing` - or the
	// next `end_history_walk` - ends the session. The index is kept (#378). A source this host does not know is
	// false, which closes the editor's picker.
	[[nodiscard]] bool carry_out(const leshper::want_picker& what,
	                             leshper::picker_rows& answer) override;

	// The picker's index, for the tests and the bench that measure it.
	[[nodiscard]] const history_picker& picker() const noexcept { return _picker; }

	// `zi`'s source (#251): LESH_PICKER_DIRECTORIES is answered from the visited
	// directories in `store`, BORROWED; null - every host but an interactive
	// session's - is no such source. A `fresh` question snapshots the store; a
	// closing question that names an accepted match leaves it for
	// `take_directory_choice`, which is how the session learns what `zi` picked.
	void set_visited(history::directory_store* store) noexcept { _visited = store; }
	bool take_directory_choice(tl::small_string& out) { return _directory_picker.take_choice(out); }

private:
	bool answer_directories(const leshper::want_picker& what, leshper::picker_rows& answer);
	// The shell's logical `$PWD`, or empty: what an index's directory tier is
	// compared against. Read when an index opens, never per keystroke.
	[[nodiscard]] std::string_view logical_pwd() const;

	const shell_knowledge* _knowledge;
	const completer* _completion;
	// Mutated from the const `classify_command`: what it remembers, never what it
	// answers. One thread (ADR-0011).
	directory_cache* _directories = nullptr;

	// What this line's names answered, the newest last, for the frame that may
	// not ask again (#462). Written per keystroke, so no heap; a name too long is
	// not kept. The mounts are read when a frame first needs them.
	struct told {
		std::uint32_t kind = 0;
		std::uint16_t length = 0;
		char name[118];
	};
	static constexpr std::size_t kTold = 8;
	void remember(std::string_view name, std::uint32_t kind) const noexcept;
	mutable told _told[kTold];
	mutable std::size_t _told_count = 0;
	mutable local_paths _local;
	mutable bool _local_read = false;
	// The address-stable storage the event above points into. Mutable in spirit
	// and in fact: `carry_out` is the only writer and it runs inside a turn.
	completion_result _answer;
	std::uint64_t _answer_serial = 0;
	completion_refilter _refiltered;  // `want_refilter`'s storage (#457)

	const history_source* _history = nullptr;
	// The held walk and what it has yielded so far, index 0 = newest. The views
	// point into the cursor's snapshot, so they die with it.
	tl::unique<history_cursor> _walk;
	tl::vector<std::string_view> _walked;
	// What the held walk matches (#374): the typed text a query walk started
	// with, or empty for the plain walk.
	tl::small_string _walk_query;
	// Ctrl-R's index, which a query walk shares (#378): kept across walks and
	// pickers, refreshed when either starts.
	history_picker _picker;

	history::directory_store* _visited = nullptr;
	directory_picker _directory_picker;
};

// The whole resolution, tables then filesystem, as a free function so a test can
// assert on it without a host (#135's `classify_command_name`, moved out of
// `registry.cpp` by #168 Phase B). No memo and no validity checks - the ABI
// entry point owns both, and the memo stayed with it. With `directories`, the
// `$PATH` half is a lookup in the cached listings (#249) - the same answer.
[[nodiscard]] command_kind classify_command_name(const shell_knowledge& shell,
                                                 std::string_view name,
                                                 directory_cache* directories = nullptr);

} // namespace lesh::ui
