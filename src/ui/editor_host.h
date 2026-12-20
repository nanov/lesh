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
// WHO CALLS WHAT, ON WHICH THREAD. `classify_command` is asked from a WORKER:
// it is `lesh_request_command_kind`'s answer and the highlighter is the caller,
// which is the whole reason F-22 put highlighting off the keystroke path. It
// touches no member of this object that is not const, and the tables underneath
// are safe to read by ADR-0009 - the shell owns them and nothing executes while
// the editor turns. `carry_out` is asked from the LOOP, inside an action, and it
// is the one that writes `_answer`.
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

	[[nodiscard]] bool carry_out(const leshper::want_completion& what,
	                             leshper::completion_candidates& answer) override;

	// Up/Down's door (#253). A `fresh` question opens a cursor on the history
	// as it is NOW and holds it; every later question indexes into what that
	// cursor has yielded, pulling only the entries it has not reached yet. So a
	// step is amortised O(1) whatever the history's size, Down re-reads an entry
	// it already has, and a sibling's append mid-walk is in the NEXT walk's
	// snapshot, never this one's (the owner's stable walk).
	[[nodiscard]] bool carry_out(const leshper::want_history& what,
	                             leshper::history_entry& answer) override;

	// Drops the held walk - its snapshot, and the mapping that snapshot may be
	// keeping alive. The session calls it when a line is accepted; a walk that
	// outlived its line would answer the next line's Up from an old view.
	void end_history_walk() noexcept;

	// The query walk's index (#378), for the tests that assert on it.
	[[nodiscard]] const history_picker& walk_index() const noexcept { return _walk_index; }

	// Entries the held walk has pulled from its cursor. A test instrument: the
	// cost rule ("an Up step must not walk the whole store") is asserted by it.
	[[nodiscard]] std::size_t history_entries_walked() const noexcept { return _walked.size(); }

	// Ctrl-R's door (#251). A `fresh` question opens the picker's index on the
	// history as it is NOW and against the logical `$PWD` the shell holds now;
	// every later question is answered from that index, and `closing` - or the
	// next `end_history_walk` - lets it go. A source this host does not know is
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
	// The address-stable storage the event above points into. Mutable in spirit
	// and in fact: `carry_out` is the only writer and it runs inside a turn.
	completion_result _answer;

	const history_source* _history = nullptr;
	// The held walk and what it has yielded so far, index 0 = newest. The views
	// point into the cursor's snapshot, so they die with it.
	tl::unique<history_cursor> _walk;
	tl::vector<std::string_view> _walked;
	// What the held walk matches (#374): the typed text a query walk started
	// with, or empty for the plain walk.
	tl::small_string _walk_query;
	// A query walk's index (#378): Ctrl-R's, opened for the walk and ordered
	// for its text. Its own object, not `_picker`, so a Ctrl-R opened mid-walk
	// cannot close the snapshot `_walked` points into; its capacity is kept
	// across walks, like the picker's.
	history_picker _walk_index;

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
