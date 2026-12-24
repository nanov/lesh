#pragma once

// THE HOST, as the editor sees it (#168 Phase B).
//
// ONE DOOR WHERE THERE WERE THREE. Before this, leshper declared `completer`,
// `shell_knowledge` and `history_source` - three abstract interfaces, three
// borrowed pointers hung off the registry and the request token, each with its
// own null-means-nothing rule. All three are `lesh::ui` types now
// (`ui/completion.h`, `ui/shell_knowledge.h`, `ui/history_search.h`), and two of
// them never cross into the editor at all: the history is walked by a reactor
// that is the host's own, and the searcher goes with it.
//
// All three were the same idea said three times: the editor asking the
// side that knows the shell a question it cannot answer itself. So there is one
// interface now, `registry::host` is the one field, and the shapes the questions
// and answers travel in are the effect and event types the rest of the boundary
// already uses.
//
// WHY THE QUESTIONS ARE EFFECT VALUES AND THE ANSWERS ARE EVENT VALUES, on a
// door that is called and returns. Because that is the vocabulary, and a second
// vocabulary for the synchronous half would mean the day one of these moves to a
// worker is the day its callers are rewritten. `want_completion` carries a
// generation for the same reason `worker_request` does, and
// `completion_candidates` is droppable on it, even though today the round trip
// is inside one turn and the generation provably cannot have moved.
//
// TWO CALLERS, AND THEY ASK DIFFERENT QUESTIONS. `classify_command` is asked
// from a REACTOR - it is `lesh_request_command_kind`'s answer and the highlighter
// is the caller (F-22 put the `$PATH` sweep off the keystroke path on purpose).
// `carry_out` is asked from the LOOP, inside an action, because `lesh_complete`
// answers a count the same call reads back. An implementation therefore has to
// make the first re-entrant and read-only, and may keep the second's scratch in
// a plain member. ADR-0009 is what makes reading shell tables from either
// legal: the shell is the sole writer of its own state and nothing executes
// while the editor turns.
//
// NULL IS NOT AN ERROR. A leshper with no host attached is a leshper embedded in
// something that is not this shell: names classify as unknown and Tab finds
// nothing, which is the ordinary nothing rather than a diagnostic.

#include "leshper/effect.h"
#include "leshtl/heap.h"
#include "leshper/event.h"

#include <cstdint>
#include <string_view>

namespace lesh::leshper {

class host {
public:
	host() = default;
	virtual ~host() = default;
	LESH_TL_CLASS_HEAP

	host(const host&) = delete;
	host& operator=(const host&) = delete;

	// What a command name IS, as one of abi.h's `LESH_COMMAND_*` values.
	//
	// A `std::uint32_t` and not an enum, because the enum is the HOST's
	// (`ui::command_kind`) and the ABI's constants are what leshper knows the
	// space by. `LESH_COMMAND_UNKNOWN` is the answer for a name no table and no
	// `$PATH` directory holds, and it is also the answer this interface gives
	// when it has nothing to look in - a caller that ignores a status reads the
	// harmless answer rather than a confident wrong one.
	//
	// THE `$PATH` WALK IS BEHIND THIS, which is the change #168 Phase B made.
	// leshper used to do the sweep itself over a `$PATH` the shell lent it: a
	// `stat` per directory, in the editor, off a borrowed `string_view`. The
	// sweep is filesystem knowledge and it is the host's now, whole. What stayed
	// on leshper's side is the MEMO (`command_kind_memo`), because it is a cost
	// cache with the life of one request and it can never change an answer.
	//
	// Const, and asked from a worker: see the header.
	// `k_not_known` when only a slow disk or a server has the answer (#474): this
	// is asked between two keys, and nothing between two keys may wait for one.
	static constexpr std::uint32_t k_not_known = ~std::uint32_t{0};
	[[nodiscard]] virtual std::uint32_t classify_command(std::string_view name) const = 0;

	// The same for an accepted line's last frame (#462). False is not known.
	[[nodiscard]] virtual bool classify_command_at_once(std::string_view name,
	                                                    std::uint32_t& kind) const {
		kind = classify_command(name);
		return kind != k_not_known;
	}

	// Perform `what` NOW and fill `answer`.
	//
	// False when the host has no completer wired up, which `lesh_complete`
	// reports as LESH_ERR_NOTFOUND and `complete_word` treats as the ordinary
	// nothing Tab on an unmatched prefix is. `answer` is untouched on false.
	//
	// THE ANSWER'S STORAGE IS THE HOST'S and outlives the call: see
	// `completion_candidates` for the lifetime rule (valid until the next
	// `want_completion` this host carries out).
	[[nodiscard]] virtual bool carry_out(const want_completion& what,
	                                     completion_candidates& answer) = 0;

	// An edit left a blank in front of the cursor (#475): a word may begin here,
	// and what completing it needs may be fetched ahead. NOTHING MAY WAIT in it.
	virtual void word_begins(std::string_view line, std::size_t cursor) {
		(void)line;
		(void)cursor;
	}

	// The rows of the last automatic answer that the word still matches (#457).
	// ON THE KEY PATH: no allocation, no directory read, no Lua. The default is
	// `later`: a host that cannot filter is asked again after the pause.
	[[nodiscard]] virtual refiltered_candidates carry_out(const want_refilter& what) {
		(void)what;
		return {};
	}

	// The `what.index`-th entry (1 = newest) of the history walk this host is
	// holding (#253), or false when the walk has no such entry - past the
	// oldest, or no history at all. `what.fresh` starts a new walk: the host
	// drops the snapshot it held and takes the current one.
	//
	// NOT PURE, and the default is the ordinary nothing: a host with no history
	// answers no entries, which `lesh_history_move` reports as "did not move".
	// `answer` is untouched on false.
	//
	// THE COST RULE IS THE HOST'S TO KEEP: a step must not re-walk the store.
	// `ui::editor_host` indexes into a walk it materializes lazily, so Up is
	// amortised O(1) and Down is a read of an entry it already has.
	[[nodiscard]] virtual bool carry_out(const want_history& what, history_entry& answer) {
		(void)what;
		(void)answer;
		return false;
	}

	// A window of the picker's rows (#251): matches `[what.first, what.first +
	// what.count)` of `what.query` under `what.filter`, from the snapshot this
	// host took at the last `fresh` question. False when the host has no such
	// source, which closes the picker; a source with no matches answers TRUE
	// with `total` 0. `what.closing` asks nothing and lets the snapshot go.
	//
	// NOT PURE, and the default is "no such source", for `want_history`'s reason.
	//
	// THE COST RULE IS THE HOST'S TO KEEP, and it is the ticket's: a keystroke
	// must stay inside an interactive budget over 100k entries. `ui::editor_host`
	// answers from an index built once per picker session.
	[[nodiscard]] virtual bool carry_out(const want_picker& what, picker_rows& answer) {
		(void)what;
		(void)answer;
		return false;
	}

	// A window of a panel's rows (ADR-0023, #381): `want_picker`'s door for
	// every panel with a source. False when the host has no such source, which
	// closes the panel; NOT PURE, and the default is "no such source".
	[[nodiscard]] virtual bool carry_out(const want_panel& what, panel_rows& answer) {
		(void)what;
		(void)answer;
		return false;
	}
};

} // namespace lesh::leshper
