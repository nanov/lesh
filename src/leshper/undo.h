#pragma once

#include "leshper/text.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "substrate/assert.h"

#include <cstddef>
#include <string_view>

namespace lesh::leshper {

// The cursor and the selection on one side of an edit (spec §6.3).
//
// The anchor and the flag rather than a `selection`: the type lives in state.h,
// state.h includes this header, and a record that named it would close the
// cycle text.h exists to break. They are stored the way the cursor is - plain
// positions and no history logic - for the reason F-4 gives for the cursor:
// undo restoring the region is a property of the record, not of whoever
// replays it.
struct edit_sides {
	position cursor;
	position anchor;
	bool selection_active = false;

	friend bool operator==(const edit_sides&, const edit_sides&) noexcept = default;
};

// Unlimited linear undo/redo WITHIN A LINE (F-1, as amended by #173), over the
// buffer it is handed.
//
// Linear, not a tree: F-1 says unlimited linear, and a new edit after an undo
// discards the redo tail. That is the behaviour every shell line editor has and
// the one users expect from a prompt.
//
// WITHIN A LINE: the loop calls reset() when a line is accepted or cancelled,
// so undo never walks back into a command that has already run - zsh beeps at
// Ctrl-_ on a fresh prompt and readline frees its undo list at accept, and this
// is the same rule (#173).
//
// The history does not own the buffer or the cursor; it is handed both when
// asked to undo. State ownership stays with A-1's one struct, and the history
// stays testable on its own.
//
// STORAGE IS FLAT AND REUSED (#173). fish's `edit_t` (fish 3.7.1
// `src/reader.cpp`) is the model F-1 cites: a record carries the OLD text so
// undo need not re-derive it, it carries the cursor so F-4's "undo restores
// text AND cursor" is a property of the record, and records coalesce and group.
// What fish keeps as two owned strings per record and a vector per step lives
// here in three members the history owns: one text arena every record's bytes
// are appended to, one vector of fixed-size records holding offsets into it,
// and one vector of step boundaries. reset() CLEARS them and keeps their
// capacity, so once the first lines have warmed them a typed character costs
// the editor no heap at all (`AllocationTest.ATypedCharacterCostsTheEditorNoHeap`).
//
// Bounded across lines, because nothing survives reset(): what is retained is
// the high-water mark of ONE line's history, not the sum of the session's. A
// pathological line grows the capacity once and the next lines reuse it.
class undo_history {
public:
	// Recording is two calls, and apply_edit - the one caller - makes both.
	//
	// stage() copies the replaced and the replacing text into the arena BEFORE
	// the buffer changes: `removed` is a view into the buffer that is about to be
	// overwritten, and `inserted` may be one too. commit() then records the edit
	// with the cursor and selection on both sides, once they are known.
	//
	// Applying and recording are still one direction: an edit is committed only
	// after it was applied. Recording an edit that never was would produce a
	// history that undoes into a buffer state that never existed, which is the
	// failure mode worth designing against.
	void stage(position at, std::string_view removed, std::string_view inserted) {
		drop_redo_tail();
		_staged = record{};
		_staged.at = at;
		_staged.removed_at = _text.size();
		_staged.removed_size = removed.size();
		_text.append(removed);
		_staged.inserted_at = _text.size();
		_staged.inserted_size = inserted.size();
		_text.append(inserted);
	}

	void commit(const edit_sides& before, const edit_sides& after) {
		_staged.before = before;
		_staged.after = after;
		if (_group_depth > 0) {
			_records.push_back(_staged);
			++_open_count;
			// A GROUP'S RECORD ENDS THE TYPING RUN (#268). Without this the run
			// typed before the group stayed live through it, and the first
			// keystroke after `end_group` merged into the group's last record -
			// so one undo took back the keystroke and the whole group with it.
			_coalescing = false;
			return;
		}
		if (coalesce_into_last(_staged))
			return;
		_step_begin.push_back(_records.size());
		_records.push_back(_staged);
		++_done;
	}

	// Forgets everything and keeps the storage: the line boundary (#173).
	void reset() noexcept {
		_text.clear();
		_records.clear();
		_step_begin.clear();
		_done = 0;
		_open_count = 0;
		_group_depth = 0;
		_coalescing = false;
	}

	// Opens an edit group: every record until the matching end lands in one step.
	//
	// A step is usually one record. It is more than one when a group is open,
	// which is how a single user-visible operation that touches the buffer twice
	// - accepting a completion that first deletes the stem, a bracketed paste
	// that F-6 requires be ONE undo step - undoes as one.
	//
	// Nestable, because the callers that will want it nest. #92's atomic
	// write-back opens a group around a user action, and an action calling
	// another action (F-15) opens a second inside it; only the outermost close
	// commits the step.
	void begin_group() { ++_group_depth; }

	void end_group() {
		if (_group_depth == 0)
			return;
		--_group_depth;
		if (_group_depth > 0 || _open_count == 0)
			return;
		_step_begin.push_back(_records.size() - _open_count);
		_open_count = 0;
		++_done;
	}

	[[nodiscard]] bool group_open() const noexcept { return _group_depth > 0; }

	// True when the next plain insertion would extend the current step rather
	// than starting a new one. Exists so the coalescing rule can be asserted
	// directly (F-4) instead of inferred from a step count.
	[[nodiscard]] bool coalescing() const noexcept { return _coalescing; }

	// Breaks the typing run. Any action that is not a plain insertion calls this,
	// so that typing `ab`, moving the cursor, and typing `cd` is two undo steps
	// and not one - the cursor move happened in between and the user will expect
	// undo to stop there.
	void break_coalescing() noexcept { _coalescing = false; }

	[[nodiscard]] bool can_undo() const noexcept { return _done > 0; }
	[[nodiscard]] bool can_redo() const noexcept { return _done < _step_begin.size(); }
	[[nodiscard]] size_t step_count() const noexcept { return _done; }

	// What undoing the last step would put back, when that step is one edit.
	struct last_edit {
		position at;
		std::string_view removed;   // into the arena: good until the next edit
		std::size_t inserted_size = 0;
		position cursor;
	};
	[[nodiscard]] bool peek(last_edit& out) const noexcept {
		if (_done == 0 || _open_count > 0 || step_end(_done - 1) != _step_begin[_done - 1] + 1)
			return false;
		const record& edit = _records[_step_begin[_done - 1]];
		out = {edit.at, removed_of(edit), edit.inserted_size, edit.before.cursor};
		return true;
	}

	// Undoes one step: restores the text, the cursor and the selection (F-4,
	// spec §6.3). Answers false when there is nothing to undo, so the editor can
	// leave the generation alone - and while a group holds records of its own,
	// whose offsets were computed against the buffer the step below left.
	//
	// Four out-parameters rather than a `state&`, and for the reason the class
	// comment already gives: the history does not own what it restores, it is
	// handed it. That is also what keeps the history testable against a bare
	// buffer with no editor anywhere.
	bool undo(text_buffer& buffer, position& cursor, position& anchor, bool& selection_active) {
		if (_done == 0 || _open_count > 0)
			return false;
		const size_t step = _done - 1;
		// Reverse order: the records of a group were applied front to back, and
		// each one's offsets were computed against the buffer the previous one
		// left behind.
		for (size_t i = step_end(step); i-- > _step_begin[step];) {
			const record& edit = _records[i];
			buffer.replace(edit.at, edit.end_after_insertion(), removed_of(edit));
			cursor = edit.before.cursor;
			anchor = edit.before.anchor;
			selection_active = edit.before.selection_active;
		}
		--_done;
		_coalescing = false;
		return true;
	}

	bool redo(text_buffer& buffer, position& cursor, position& anchor, bool& selection_active) {
		if (!can_redo())
			return false;
		const size_t step = _done;
		for (size_t i = _step_begin[step]; i < step_end(step); ++i) {
			const record& edit = _records[i];
			buffer.replace(edit.at,
			               position::from_byte_offset(edit.at.byte_offset() + edit.removed_size),
			               inserted_of(edit));
			cursor = edit.after.cursor;
			anchor = edit.after.anchor;
			selection_active = edit.after.selection_active;
		}
		++_done;
		_coalescing = false;
		return true;
	}

	// Equal when the same edits are undoable and redoable with the same texts.
	// The layout is a function of the operations that built it, so the offsets
	// are compared as the texts they name rather than as numbers.
	friend bool operator==(const undo_history& a, const undo_history& b) noexcept {
		if (a._done != b._done || a._step_begin != b._step_begin
		    || a._records.size() != b._records.size() || a._open_count != b._open_count
		    || a._group_depth != b._group_depth || a._coalescing != b._coalescing)
			return false;
		for (size_t i = 0; i < a._records.size(); ++i) {
			const record& x = a._records[i];
			const record& y = b._records[i];
			if (x.at != y.at || x.before != y.before || x.after != y.after
			    || a.removed_of(x) != b.removed_of(y) || a.inserted_of(x) != b.inserted_of(y))
				return false;
		}
		return true;
	}

private:
	// One replacement of a buffer range: fixed size, its texts in the arena.
	struct record {
		position at;              // where the replaced range begins
		size_t removed_at = 0;    // what was there, restored on undo
		size_t removed_size = 0;
		size_t inserted_at = 0;   // what replaced it, restored on redo
		size_t inserted_size = 0;
		edit_sides before;
		edit_sides after;

		// A pure insertion of new text at the cursor - what typing produces, and
		// the only shape that coalesces.
		[[nodiscard]] bool is_plain_insertion() const noexcept {
			return removed_size == 0 && inserted_size != 0;
		}

		[[nodiscard]] position end_after_insertion() const noexcept {
			return position::from_byte_offset(at.byte_offset() + inserted_size);
		}
	};

	[[nodiscard]] std::string_view removed_of(const record& r) const noexcept {
		return _text.substr(r.removed_at, r.removed_size);
	}
	[[nodiscard]] std::string_view inserted_of(const record& r) const noexcept {
		return _text.substr(r.inserted_at, r.inserted_size);
	}

	// One past the last record of `step`. The last committed step ends where an
	// open group's records begin.
	[[nodiscard]] size_t step_end(size_t step) const noexcept {
		return step + 1 < _step_begin.size() ? _step_begin[step + 1]
		                                     : _records.size() - _open_count;
	}

	// A new edit discards what could have been redone - records AND their text,
	// which is the tail of both arrays because redoable steps are always the last.
	void drop_redo_tail() noexcept {
		if (_done == _step_begin.size())
			return;
		const size_t first = _step_begin[_done];
		_text.resize(_records[first].removed_at);
		_records.resize(first);
		_step_begin.resize(_done);
	}

	// Coalescing, F-4's "runs of plain typing collapse into one step".
	//
	// The run continues only while every condition holds: this edit is a plain
	// insertion, the last step ended in one, and this one begins exactly where
	// that one ended. Anything else - a deletion, a cursor move, an edit
	// somewhere else in the buffer - ends the run, which is why the editor calls
	// break_coalescing() on every non-inserting action.
	//
	// Deletions deliberately do NOT coalesce: fish coalesces single-character
	// insertions and nothing else, and a run of backspaces collapsing into one
	// step surprises people who expect undo to give the word back a piece at a
	// time.
	//
	// Merging costs nothing: the previous record is the last one, so its
	// inserted text is the arena's tail, and stage() has just appended this
	// edit's text right behind it. Extending a length is the whole merge.
	bool coalesce_into_last(const record& edit) {
		if (!_coalescing || !edit.is_plain_insertion() || _done == 0) {
			_coalescing = edit.is_plain_insertion();
			return false;
		}
		record& previous = _records.back();
		if (!previous.is_plain_insertion() || previous.end_after_insertion() != edit.at) {
			_coalescing = true;
			return false;
		}
		LESH_ASSERT(previous.inserted_at + previous.inserted_size == edit.inserted_at);
		previous.inserted_size += edit.inserted_size;
		// The merged record ends where the LAST keystroke of the run left things,
		// selection included. Undoing a coalesced run puts the region back where
		// it was before the first keystroke, which is the state the user watched
		// the run begin from.
		previous.after = edit.after;
		return true;
	}

	tl::small_string _text;        // every record's removed and inserted bytes
	tl::vector<record> _records;     // every step's records, in step order
	tl::vector<size_t> _step_begin;  // first record of each step
	size_t _done = 0;                // steps [0, _done) undo; the rest redo
	size_t _open_count = 0;          // records at the tail in an open group
	int _group_depth = 0;
	bool _coalescing = false;
	record _staged;
};

} // namespace lesh::leshper
