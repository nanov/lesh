#include "leshper/editor.h"

#include "leshper/keymap.h"
#include "leshper/pager.h"
#include "leshper/registry.h"
#include "leshper/text.h"
#include "leshper/undo.h"
#include "substrate/grapheme.h"
#include "substrate/log.h"
#include "leshtl/small_string.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

namespace lesh::leshper {
namespace {

// THE EVENT HOOK (#109, #120), and the only logging call site in the editor.
//
// Every loop input passes through here on its way into `step()`, which is what
// makes the replay file complete: N-3 asks that a recorded sequence reproduce an
// identical state, and a sequence missing the events some branch forgot to
// record reproduces something else. Recording at the ENTRANCE rather than in the
// branches is the structure that buys that - an eighth kind of event cannot be
// added without passing this line.
//
// TWO SINKS, ONE RECORD. The jsonl object is what the harness replays; the text
// line is what a human reads. They are built from the same `incoming` and there
// is no second event serialization anywhere, which is the bug #109 named.
//
// REDACTION LIVES HERE. `debug` says what KIND of event arrived and how big it
// was; the codepoint a user typed and the text they pasted appear only at
// `trace`, which is compiled out of release entirely. So a `debug` log is safe
// to attach to a bug report and a `trace` log is not, and the difference is
// visible in one place rather than asserted in prose. The replay file is the
// deliberate exception - it necessarily holds the full input, which is what it
// is for, and it is opt-in through its own variable.
//
// The named keys go in as their enumerator's NUMBER rather than a name. There is
// no name table for `named_key` yet and inventing one here would be a second
// vocabulary for keys; #93 brings the keymap's own, and the reader on the far
// side of this file changes with it.
void log_event(const event& incoming) {
	// ONE relaxed atomic load for both questions - see substrate/log.h. This is
	// the keystroke path, and the whole cost of logging being off is this line.
	if (!log::enabled_or_recording(log::level::debug, log::category::event))
		return;

	log::record entry{log::category::event};
	if (const auto* key = std::get_if<key_event>(&incoming)) {
		entry.text("kind", "key")
			.number("cp", static_cast<uint64_t>(key->codepoint))
			.flag("named", key->named)
			.number("key", static_cast<uint64_t>(key->key))
			.flag("shift", key->modifiers.shift)
			.flag("alt", key->modifiers.alt)
			.flag("ctrl", key->modifiers.ctrl);
		LESH_LOG(log::level::debug, log::category::event, "key named=%d modifiers=%d",
		         static_cast<int>(key->named), static_cast<int>(key->modifiers.any()));
		LESH_LOG_TRACE(log::category::event, "key codepoint=U+%04X", static_cast<unsigned>(key->codepoint));
	} else if (const auto* resize = std::get_if<resize_event>(&incoming)) {
		entry.text("kind", "resize")
			.number("columns", static_cast<uint64_t>(resize->columns))
			.number("rows", static_cast<uint64_t>(resize->rows));
		LESH_LOG(log::level::debug, log::category::event, "resize %ux%u",
		         static_cast<unsigned>(resize->columns), static_cast<unsigned>(resize->rows));
	} else if (const auto* result = std::get_if<worker_result>(&incoming)) {
		entry.text("kind", "worker_result").number("gen", result->computed_against.value());
		LESH_LOG(log::level::debug, log::category::event, "worker_result gen=%llu",
		         static_cast<unsigned long long>(result->computed_against.value()));
	} else if (const auto* job = std::get_if<job_notice>(&incoming)) {
		entry.text("kind", "job")
			.number("pid", static_cast<int64_t>(job->pid))
			.number("status", static_cast<int64_t>(job->status));
		LESH_LOG(log::level::debug, log::category::event, "job pid=%d status=%d", job->pid, job->status);
	} else if (const auto* injected = std::get_if<injected_input>(&incoming)) {
		entry.text("kind", "injected").text("text", injected->text);
		LESH_LOG(log::level::debug, log::category::event, "injected %zu bytes", injected->text.size());
		LESH_LOG_TRACE(log::category::event, "injected text=%.*s",
		               static_cast<int>(injected->text.size()), injected->text.data());
	} else if (const auto* signal = std::get_if<signal_event>(&incoming)) {
		entry.text("kind", "signal").number("signal", static_cast<int64_t>(signal->signal_number));
		LESH_LOG(log::level::debug, log::category::event, "signal %d", signal->signal_number);
	} else if (const auto* paste = std::get_if<paste_event>(&incoming)) {
		entry.text("kind", "paste").text("text", paste->text);
		LESH_LOG(log::level::debug, log::category::event, "paste %zu bytes", paste->text.size());
		LESH_LOG_TRACE(log::category::event, "paste text=%.*s",
		               static_cast<int>(paste->text.size()), paste->text.data());
	} else if (const auto* timer = std::get_if<timer_fired>(&incoming)) {
		// The name, only on the logging path: the handle is what the event
		// carries, and turning it back into text is the cost of being logged
		// rather than the cost of firing.
		entry.text("kind", "timer").number("id", timer->id).number("action", static_cast<std::uint64_t>(timer->action));
		LESH_LOG(log::level::debug, log::category::event, "timer id=%llu action=%u",
		         static_cast<unsigned long long>(timer->id),
		         static_cast<unsigned>(timer->action));
	} else if (const auto* written = std::get_if<set_buffer>(&incoming)) {
		// The text is the user's line, so it is `trace`-only on the human sink,
		// as a paste's is.
		entry.text("kind", "set_buffer")
			.number("gen", written->computed_against.value())
			.text("text", written->text)
			.number("cursor", static_cast<std::uint64_t>(written->cursor))
			.number("then", static_cast<std::uint64_t>(written->then.size()));
		LESH_LOG(log::level::debug, log::category::event,
		         "set_buffer %zu bytes cursor=%zu then=%zu", written->text.size(),
		         written->cursor, written->then.size());
		LESH_LOG_TRACE(log::category::event, "set_buffer text=%.*s",
		               static_cast<int>(written->text.size()), written->text.data());
	}
	entry.commit();
}

// Reads one scalar value out of UTF-8 text, answering how many bytes it took.
//
// Used only to drain injected input (F-7) - real keys arrive decoded. A
// malformed byte is handed back as the codepoint of its own value rather than
// dropped or replaced: N-4 asks that malformed bytes degrade gracefully, and
// this degrades, though re-encoding turns one bad byte into two. F-5's
// incremental decoder is the ticket that does this properly, for both producers
// at once.
struct decoded {
	char32_t codepoint;
	size_t length;
};

decoded decode_utf8(std::string_view text) {
	const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
	const unsigned char lead = byte(0);
	const auto continues = [&](size_t i) {
		return i < text.size() && (byte(i) & 0xC0) == 0x80;
	};
	if (lead < 0x80)
		return {lead, 1};
	if ((lead & 0xE0) == 0xC0 && continues(1))
		return {static_cast<char32_t>(((lead & 0x1F) << 6) | (byte(1) & 0x3F)), 2};
	if ((lead & 0xF0) == 0xE0 && continues(1) && continues(2))
		return {static_cast<char32_t>(((lead & 0x0F) << 12) | ((byte(1) & 0x3F) << 6)
		                              | (byte(2) & 0x3F)),
		        3};
	if ((lead & 0xF8) == 0xF0 && continues(1) && continues(2) && continues(3))
		return {static_cast<char32_t>(((lead & 0x07) << 18) | ((byte(1) & 0x3F) << 12)
		                              | ((byte(2) & 0x3F) << 6) | (byte(3) & 0x3F)),
		        4};
	return {lead, 1};
}

// Dispatch: one key event, through the keymap stack and into the action
// registry (#117, #118, spec §6.4).
//
// WHAT USED TO BE HERE was `perform`, a switch over an `action` enum, and it was
// a SECOND implementation of the nine built-ins - builtin_actions.cpp being the
// first, written against the ABI. `LeshperAbiEquivalence` existed to catch the
// two drifting apart. There is one implementation now: this resolves a NAME and
// `loop_harness::invoke` runs whatever is registered under it, so a user's
// rebinding of `backward_char` and the built-in are reached by the identical
// path, which is the whole of what F-13 asks for.
//
// One consequence worth naming, because a test used to pin the opposite: motion
// is grapheme-cluster-wise everywhere now. The enum path stepped scalar values
// through `text_buffer::next_position`; the ABI asks the editor, which asks
// #108's segmenter. `LeshperAbiBuiltins.MotionIsGraphemeWiseWhereTheEnumPathIs
// StillScalarWise` pinned that disagreement and is retired with this ticket -
// the disagreement is gone because one of the two paths is.
void invoke_action(state& current, std::string_view name, std::string_view keys,
                   effects& out) {
	editing_context& context = context_of(current);
	invocation how;
	// The bytes the sequence would have typed, which is what `self_insert`
	// inserts and what the ABI documents `keys` to be. A named key contributes
	// nothing: `<Up>` is not text.
	encoded_keys_as_text(keys, how.keys);
	how.key = last_key_code(keys);
	// THE COUNT (#119), read and CLEARED before the call. An action that leaves
	// a numeric argument behind (`lesh_numeric_argument_set` - vi's digits,
	// emacs's `universal-argument`) is always setting the NEXT dispatch's and
	// never re-reading its own, which is what makes `d2w` two dispatches that
	// compose instead of one that has to remember.
	how.numeric_argument = current.keymaps.pending_count;
	how.has_numeric_argument = current.keymaps.has_pending_count;
	current.keymaps.clear_count();

	action_result ran = context.loop().invoke(current, name, how);
	// A miss is a miss and not a crash (ADR-0008): a keymap naming an action
	// nobody registered leaves the state alone, exactly as an unbound key does.
	if (ran.status == LESH_ERR_NOTFOUND) {
		LESH_LOG(log::level::debug, log::category::dispatch,
		         "no action registered for a bound name");
		return;
	}
	// Taken rather than copied, and the empty case is taken WHOLE. One key
	// producing effects into an empty list is the overwhelmingly common turn, and
	// appending would buy a second allocation on the keystroke path for nothing.
	if (out.empty()) {
		out = std::move(ran.produced);
		return;
	}
	out.append(std::make_move_iterator(ran.produced.begin()),
	           std::make_move_iterator(ran.produced.end()));
}

// --- The count, the operator, and the record: dispatch's three hooks (#119) --

// One dispatch, with everything that has to happen AROUND an action wrapped
// where every caller gets it: `handle_key` and `keymap_expire` both come here.
//
// The three hooks, and what each of them is:
//
//   THE OPERATOR-PENDING CONSUMPTION (#117 decision 6, zle's `viopp` written
//   down). A verb parked its name in `pending_operator` and pushed; the next
//   key's action runs with the anchor dropped where the cursor was, so whatever
//   it moves the cursor to IS the span; then the layer pops, the verb runs on
//   the region, and the slot clears. The verb sees a selection and nothing else,
//   which is why an operator and a visual-mode verb are the same action.
//
//   THE COUNT, handed to the action in its invocation and cleared (see
//   invoke_action).
//
//   THE CHANGE RECORD, accumulated as keys and completed by a generation bump.
//
// Nothing here names vi. An operator slot no mode sets costs one comparison
// against an empty string per keystroke; helix mode, which never sets it, pays
// exactly that and gets the record for its own `.` for free.
void run_binding(state& current, std::string_view name, std::string_view candidate,
                 effects& out) {
	// A key the host has given to somebody else (#488).
	bool given_away = false;
	if (const registry& actions = context_of(current).actions(); actions.on_binding != nullptr)
		[[unlikely]] {
		const std::string_view runs = actions.on_binding(actions.on_binding_data, current, name);
		given_away = runs != name;
		name = runs;
	}

	change_replay& record = current.repeat;
	if (record.in_progress.empty())
		record.begin(current.keymaps.mode(), current.keymaps.layers.size());
	encoded_keys_as_text(candidate, record.in_progress);
	record.in_progress_typable =
		record.in_progress_typable && encoded_keys_are_text(candidate);

	const generation before = current.gen;
	const std::size_t depth_before = current.keymaps.layers.size();
	const bool operator_pending = !current.keymaps.pending_operator.empty();
	if (operator_pending) {
		// EXTEND SEMANTICS, and they are one line because #96 made them one: the
		// anchor goes where the cursor is and the cursor is the head, so a motion
		// that moves is a motion that selected. A text object overrides both ends
		// and is no special case at all.
		current.set_anchor(current.cursor);
	}

	const std::size_t so_far = out.size();
	invoke_action(current, name, candidate, out);
	// A function's changes are still to come, and `settle_change` ends the record
	// behind them. An action that ran here, under another name, is done.
	if (given_away && std::any_of(out.begin() + static_cast<std::ptrdiff_t>(so_far), out.end(),
	                              [](const effect& one) {
		                              return std::holds_alternative<run_shell_function>(one);
	                              })) [[unlikely]]
		return;

	// Consume the pending operator unless the machine is still asking for input.
	// Four ways it can be: the action cleared the slot (an abort, or a doubled
	// form that did not match its verb), it pushed a layer (`f`, waiting for the
	// character to find), it left a count behind (the `2` of `d2w`), or a prefix
	// is being held.
	const bool still_asking = current.keymaps.pending_operator.empty()
	                       || current.keymaps.layers.size() > depth_before
	                       || current.keymaps.has_pending_count
	                       || current.keymaps.holding();
	if (operator_pending && !still_asking) {
		tl::small_string verb;
		verb.swap(current.keymaps.pending_operator);
		current.keymaps.pop();   // the operator-pending layer the verb pushed
		invoke_action(current, verb, {}, out);
	}

	// The record. A generation bump - and only that - completes a change (A-10
	// makes the generation the one honest answer to "did the buffer move").
	if (!(current.gen == before)) {
		record.complete(current.keymaps.mode());
		return;
	}
	// No change, and nothing is waiting for more of this command: the sequence is
	// over and was not a change, so it is forgotten rather than prefixed onto the
	// next one.
	const bool mid_command = current.keymaps.holding()
	                      || !current.keymaps.pending_operator.empty()
	                      || current.keymaps.has_pending_count
	                      || current.keymaps.layers.size() > record.in_progress_depth;
	if (!mid_command)
		record.abandon();
}

// vi's command mode has no place behind a line's last character: after every
// command there the cursor steps back onto it, as zle does, unless a region is
// open or the command wants more keys.
void stay_on_a_character(state& current) {
	const keymap_stack& keys = current.keymaps;
	if (keys.mode() != keymap_registry::vi_command || current.selection_active()
	    || !keys.pending_operator.empty())
		return;
	const std::string_view text = current.buffer.text();
	const std::size_t at = current.cursor.byte_offset();
	if (at == 0 || text[at - 1] == '\n' || (at < text.size() && text[at] != '\n'))
		return;
	current.cursor = position::from_byte_offset(grapheme::prev_boundary(text, at));
}

// A key the open list does not bind (#492): the list goes before the key does
// anything. When the key then changed nothing, an answer still on its way must
// not open the list again: it stays closed for this word, as behind Escape.
class leaving_the_list {
public:
	leaving_the_list(state& current, bool leaves, effects& out) : _current(leaves ? &current : nullptr) {
		if (leaves) [[unlikely]] {
			_was_open = current.pager.open;
			_gen = current.gen;
			_at = current.cursor;
			close_completion(current);
			if (_was_open)
				out.push_back(render_request{});
		}
	}
	~leaving_the_list() {
		if (_current != nullptr && _was_open && _current->gen == _gen && _current->cursor == _at)
			context_of(*_current).actions().popup_dismissed =
				typed_word_start(_current->buffer.text(), _at.byte_offset());
	}
	leaving_the_list(const leaving_the_list&) = delete;
	leaving_the_list& operator=(const leaving_the_list&) = delete;

private:
	state* _current;
	bool _was_open = false;
	generation _gen{};
	position _at{};
};

// How much of `keys` runs once nothing longer can come: the longest start of it
// that is bound, `most` at most. 0 when none is.
std::size_t longest_start(editing_context& context, const state& current,
                          std::string_view keys, std::size_t most, resolution& what) {
	for (std::size_t used = most; used >= encoded_key_size; used -= encoded_key_size) {
		what = resolve_expired_keys(context.keymaps(), current.keymaps, keys.substr(0, used));
		if (what.what == resolution::kind::dispatch)
			return used;
	}
	return 0;
}

// Runs it, and has the keys after it typed again, as zle does. False when no
// start of them is bound: a prefix the user abandoned, and it is DROPPED -
// typing the `x` out of an unfinished `<C-x>x` is the wrong recovery.
bool run_longest_start(state& current, std::string_view keys, std::size_t most, effects& out) {
	editing_context& context = context_of(current);
	resolution what;
	const std::size_t used = longest_start(context, current, keys, most, what);
	const leaving_the_list left{current, what.leaves, out};
	if (used == 0)
		return false;
	if (used != keys.size())
		out.push_back(type_again{tl::small_string{keys.substr(used)}});
	context.actions().running_keys = keys.substr(0, used);
	run_binding(current, what.action, keys.substr(0, used), out);
	stay_on_a_character(current);
	return true;
}

// Alt+key is `ESC key` on the wire, and so is Esc typed right in front of a key
// (#490). zle asks what is bound: where the pair is not, but Esc is, as in vi's
// keymaps, they are two keys. Emacs mode's own Esc only closes an overlay and
// splits nothing.
//
// Nor is it Alt+key when the ESC ends something bound: `<Esc><Esc>` and an `x`
// that came in one read are ESC, Alt-x to the decoder (#418).
bool is_esc_and_a_key(editing_context& context, const state& current, const key_event& key) {
	if (key.named || key.modifiers.ctrl)
		return false;
	const keymap* const mode = context.keymaps().find(current.keymaps.mode());
	tl::small_string encoded;
	const auto pair_is_free = [&] {
		encoded = current.keymaps.pending;
		encode_key(key, encoded);
		const resolution pair = resolve_keys(context.keymaps(), current.keymaps, encoded, false);
		return pair.what == resolution::kind::unbound || pair.by_default;
	};
	if (current.keymaps.holding()) {
		encoded = current.keymaps.pending;
		encode_key(key_event::of(U'\x1b'), encoded);
		const resolution ended = resolve_keys(context.keymaps(), current.keymaps, encoded, false);
		if (ended.what == resolution::kind::dispatch && !ended.by_default)
			return pair_is_free();
		encoded.clear();
	}
	encode_key(key_event::of(U'\x1b'), encoded);
	const tl::small_string* const esc = mode != nullptr ? mode->action_for(encoded) : nullptr;
	if (esc == nullptr || *esc == "dismiss_overlay")
		return false;
	return pair_is_free();
}

[[nodiscard]] bool is_escape(const key_event& key) noexcept {
	return !key.named && key.codepoint == U'\x1b' && key.modifiers == key_modifiers{};
}

// ESC, WHERE ONLY `<Esc><Esc>` IS BOUND BEHIND IT (#539). It would wait 400 ms, and
// leaving vi's insert mode may not. What Esc does by default can be done before it is
// known whether a second one comes. An Esc the user bound to something else waits, and
// so does every Esc once he binds a third thing behind it, `<Esc>x`.
//
// `closes`: it ends something that lies over the line, an open popup, visual mode, a
// box. That is all it does, and the next Esc is the first of two.
enum class lone_escape : std::uint8_t { waits, runs, closes };
lone_escape lone_escape_of(editing_context& context, const state& current, std::string_view held) {
	tl::small_string twice{held};
	twice.append(held);
	const auto another = [&](const keymap::entry& one) {
		const std::string_view keys = one.keys;
		return keys.size() > held.size() && keys.starts_with(held) && keys != twice.view();
	};
	const keymap::entry* row = nullptr;
	bool of_the_mode = false;
	for (std::size_t depth = current.keymaps.layers.size(); depth-- > 0;) {
		const keymap* const map = context.keymaps().find(current.keymaps.layers[depth]);
		if (map == nullptr)
			continue;
		if (std::ranges::any_of(map->entries(), another))
			return lone_escape::waits;
		if (row == nullptr) {
			row = map->row_of(held);
			of_the_mode = depth == 0;
		}
		if (map->opaque)
			break;
	}
	if (row == nullptr)
		return lone_escape::waits;
	if (!of_the_mode)
		return row->origin == 0 ? lone_escape::closes : lone_escape::waits;
	if (row->action != "dismiss_overlay" && row->action != "vi_command_mode"
	    && row->action != "vi_normal_reset")
		return lone_escape::waits;
	return visible_overlay(current) != nullptr ? lone_escape::closes : lone_escape::runs;
}

// A word that a key has just ended may stand for something else (#383). The key is in
// the line, so what it typed and what the word became are two steps to undo, and the
// key's own word is still in the line after the first: `gco `.
void expand_ended_word(state& current, std::string_view action, const key_event& key, effects& out) {
	if (key.named || key.modifiers.ctrl || key.modifiers.alt
	    || std::string_view{" ;|&<>)"}.find(static_cast<char>(key.codepoint)) == std::string_view::npos
	    || key.codepoint >= 0x80 || (action != "self_insert" && action != "pager_self_insert"))
		return;
	const std::string_view text = current.buffer.text();
	const std::size_t at = current.cursor.byte_offset();
	if (at < 2 || text[at - 1] != static_cast<char>(key.codepoint))
		return;
	const registry& host = context_of(current).actions();
	registry::word_expansion found;
	if (!host.expand_word(host.expand_word_data, text, at - 1, found))
		return;
	const position after = position::from_byte_offset(
		found.cursor == registry::no_word ? at - (found.to - found.from) + found.text.size()
		                                  : found.from + found.cursor);
	current.undo.break_coalescing();
	apply_edit(current, position::from_byte_offset(found.from), position::from_byte_offset(found.to),
	           found.text, &after);
	current.undo.break_coalescing();
	// What was suggested for the word is nothing this line begins with, and the next
	// frame would draw it in the middle of the text.
	(void)current.proposals.dismiss(LESH_PROPOSAL_AUTOSUGGESTION, current.marks);
	// The colours are those from before the key, so the key is new to them too.
	current.marks.replaced(found.from, found.to, found.text.size() + 1);
	// What the text joined may be one character with it.
	const std::string_view line = current.buffer.text();
	if (const std::size_t to = after.byte_offset();
	    to != 0 && to < line.size() && grapheme::next_boundary(line, grapheme::prev_boundary(line, to)) != to)
		current.cursor = position::from_byte_offset(grapheme::prev_boundary(line, to));
	out.push_back(render_request{});
	out.push_back(worker_request{current.gen});
}

// The key after such an Esc. True when it was the second.
bool second_escape(state& current, const key_event& key, effects& out) {
	const tl::small_string held = current.keymaps.pending;
	const bool inserting = current.keymaps.escape_left_insert;
	const std::size_t at = current.keymaps.escape_cursor;
	current.keymaps.clear_hold();
	if (!is_escape(key))
		return false;
	if (inserting) {
		current.keymaps.set_mode(keymap_registry::vi_insert);
		current.cursor = position::from_byte_offset(std::min(at, current.buffer.text().size()));
	}
	tl::small_string twice{held};
	twice.append(held);
	editing_context& context = context_of(current);
	const resolution what = resolve_keys(context.keymaps(), current.keymaps, twice, false);
	if (what.what != resolution::kind::dispatch)
		return false;
	context.actions().running_keys = twice;
	run_binding(current, what.action, twice, out);
	stay_on_a_character(current);
	return true;
}

void handle_key(state& current, const key_event& key,
                std::optional<std::chrono::steady_clock::time_point> now, effects& out) {
	editing_context& context = context_of(current);

	if (key.modifiers.alt && is_esc_and_a_key(context, current, key)) [[unlikely]] {
		key_event second = key;
		second.modifiers.alt = false;
		tl::small_string again;
		encode_key(second, again);
		out.push_back(type_again{std::move(again)});
		handle_key(current, key_event::of(U'\x1b'), now, out);
		// Esc is not the start of anything any more.
		if (current.keymaps.escape_ran)
			current.keymaps.clear_hold();
		if (current.keymaps.holding()) {
			const tl::small_string held = std::exchange(current.keymaps.pending, {});
			current.keymaps.clear_hold();
			run_longest_start(current, held, held.size(), out);
		}
		return;
	}

	if (current.keymaps.escape_ran && second_escape(current, key, out)) [[unlikely]]
		return;

	// The candidate is what is held plus what was just pressed. Short by
	// construction - six bytes a key - so the copy stays inside the string's
	// small-buffer and the keystroke path allocates nothing for it.
	tl::small_string candidate = current.keymaps.pending;
	encode_key(key, candidate);

	resolution what = resolve_keys(context.keymaps(), current.keymaps, candidate,
	                               is_self_inserting(key));
	// A CHORD NOTHING IS BOUND TO FALLS BACK TO ITS LEGACY SPELLING (#278): the
	// kitty protocol tells Ctrl-I from Tab, and a table written against legacy
	// bytes binds only Tab. Only on unbound, so a binding for the chord itself
	// wins, and only when the spelling differs - never, for a legacy terminal.
	if (what.what == resolution::kind::unbound) {
		if (const key_event legacy = legacy_spelling(key); !(legacy == key)) {
			candidate = current.keymaps.pending;
			encode_key(legacy, candidate);
			what = resolve_keys(context.keymaps(), current.keymaps, candidate,
			                    is_self_inserting(legacy));
		}
	}
	if (what.what == resolution::kind::hold) {
		const lone_escape lone = is_escape(key) && candidate.size() == encoded_key_size
		                             ? lone_escape_of(context, current, candidate)
		                             : lone_escape::waits;
		if (lone != lone_escape::waits) [[unlikely]] {
			const bool inserting = current.keymaps.mode() == keymap_registry::vi_insert;
			const std::size_t at = current.cursor.byte_offset();
			run_longest_start(current, candidate, candidate.size(), out);
			if (lone == lone_escape::closes)
				return;
			current.keymaps.pending = std::move(candidate);
			current.keymaps.hold_deadline =
				now.has_value() ? std::optional{*now + context.key_timeout} : std::nullopt;
			current.keymaps.escape_ran = true;
			current.keymaps.escape_left_insert = inserting;
			current.keymaps.escape_cursor = at;
			return;
		}
		current.keymaps.pending = std::move(candidate);
		// The deadline is the LOOP's instant plus the configured timeout, never a
		// clock read here (F-5). A caller with no instant to give leaves the hold
		// unarmed, and the next key resolves it.
		// Only what is bound by itself, or begins with what is, waits for a time:
		// Esc, where `<Esc><Left>` is bound too. A bare prefix, `<C-x>`, waits for
		// its key, as in zsh.
		resolution alone;
		current.keymaps.hold_deadline =
			now.has_value()
					&& longest_start(context, current, current.keymaps.pending,
			                         current.keymaps.pending.size(), alone) != 0
				? std::optional{*now + context.key_timeout}
				: std::nullopt;
		return;
	}

	// NOTHING IS BOUND TO THE WHOLE, BUT WHAT WAS HELD MAY BE (#488).
	if (what.what == resolution::kind::unbound && current.keymaps.holding()) {
		const std::size_t held = current.keymaps.pending.size();
		current.keymaps.clear_hold();
		run_longest_start(current, candidate, held, out);
		return;
	}

	current.keymaps.clear_hold();
	const leaving_the_list left{current, what.leaves, out};
	if (what.what == resolution::kind::dispatch) {
		context.actions().running_keys = candidate;
		const generation before = current.gen;
		run_binding(current, what.action, candidate, out);
		if (context.actions().expand_word != nullptr && !(current.gen == before)) [[unlikely]]
			expand_ended_word(current, what.action, key, out);
		stay_on_a_character(current);
	}
}

} // namespace

void settle_change(state& current, generation before) {
	change_replay& record = current.repeat;
	if (record.in_progress.empty())
		return;
	if (current.gen == before)
		record.abandon();
	else
		record.complete(current.keymaps.mode());
}

namespace {

void drain_pending(state& current, effects& out) {
	while (!current.pending.empty()) {
		tl::small_string text;
		text.swap(current.pending.injected);
		std::string_view rest{text};
		while (!rest.empty()) {
			const decoded next = decode_utf8(rest);
			rest.remove_prefix(next.length);
			// No instant: injected text is not something a terminal sent, so
			// there is no arrival time to anchor a hold to. A prefix begun by
			// injected input waits for the next real key rather than for a clock.
			const std::size_t so_far = out.size();
			handle_key(current, key_event::of(next.codepoint), std::nullopt, out);
			if (rest.empty())
				continue;
			// A FUNCTION RUNS WHEN THE TURN CARRIES ITS EFFECTS OUT (#488), so
			// the rest of the text waits for it, in front of what was typed.
			const auto runs = std::find_if(
				out.begin() + static_cast<std::ptrdiff_t>(so_far), out.end(), [](const effect& one) {
					return std::holds_alternative<run_shell_function>(one);
				});
			if (runs == out.end())
				continue;
			type_again later;
			while (!rest.empty()) {
				const decoded one = decode_utf8(rest);
				rest.remove_prefix(one.length);
				encode_key(key_event::of(one.codepoint), later.keys);
			}
			effect function = std::move(*runs);
			*runs = std::move(later);
			out.push_back(std::move(function));
		}
	}
}

} // namespace

namespace {

// The marker rules, and the whole of what an edit does to a selection (#96
// decision 4, spec §6.3). `[begin, end)` is the replaced span, already clamped
// and ordered the way text_buffer::replace clamps and orders it, and `inserted`
// is how many bytes went in.
//
// Three cases, and they are total:
//
//   the edit lies entirely AFTER the anchor  -> the anchor does not move
//   the edit lies entirely BEFORE it         -> the anchor shifts by the delta
//   the anchor is INSIDE the replaced span   -> it clamps to the edit's start
//
// The first branch also settles the gravity question at a pure insertion, where
// `begin == end == anchor` and the other two readings would both apply: the
// anchor stays put and the typed text falls INSIDE the region. That is emacs's
// default marker insertion type, and emacs's mark is the paradigm §6.3 says
// projects onto this one exactly. It is also the only answer under which typing
// into an empty active region grows it rather than leaving it forever empty.
//
// `active` is not consulted and not changed. An inactive selection's anchor
// still tracks the buffer - emacs's mark survives `deactivate-mark` and has to
// still mean something when the region comes back - and a region collapsed to
// nothing by an edit that ate it stays live and renders as nothing.
//
// The one place in leshper outside text_buffer that does position arithmetic,
// and it is here rather than in state.h because a marker rule is a fact about
// an EDIT. text.h's rule survives it: the offsets go straight back into
// position::from_byte_offset and no caller sees a size_t.
void adjust_anchor_for_edit(state& current, position begin, position end, size_t inserted) {
	const size_t anchor = current.selection_anchor().byte_offset();
	const size_t first = begin.byte_offset();
	const size_t last = end.byte_offset();

	if (anchor <= first)
		return;  // the edit is at or after the anchor: nothing moved under it
	if (anchor >= last) {
		// Entirely before: shift by the delta, in two unsigned steps so that a
		// deletion larger than the insertion cannot underflow on the way.
		current.move_anchor(position::from_byte_offset(anchor - (last - first) + inserted));
		return;
	}
	current.move_anchor(begin);  // inside the replaced span
}

} // namespace

// The one buffer mutation. See the note in editor.h for why it is declared
// there: #93's ABI commit is its second caller, and a second copy of these
// eight lines would be a second mutation path.
void apply_edit(state& current, position from, position to, std::string_view with,
                const position* cursor_after) {
	// The span the buffer will actually replace, computed BEFORE the replace
	// because the marker rules are about the old text's coordinates. Clamped and
	// ordered here the same way text_buffer::replace does it internally, so the
	// anchor is adjusted against the edit that happened rather than the edit that
	// was asked for.
	const position begin = current.buffer.clamped(from);
	position end = current.buffer.clamped(to);
	if (end < begin)
		end = begin;

	// Both texts go into the history's arena BEFORE the replace: the removed
	// slice is a view into the bytes about to be overwritten (#173).
	current.undo.stage(from, current.buffer.slice(from, to), with);
	const edit_sides before{current.cursor, current.selection_anchor(),
	                        current.selection_active()};
	const position landed = current.buffer.replace(from, to, with);
	current.cursor = cursor_after != nullptr ? *cursor_after : landed;
	adjust_anchor_for_edit(current, begin, end, with.size());
	current.undo.commit(before, edit_sides{current.cursor, current.selection_anchor(),
	                                       current.selection_active()});
	current.gen.bump();
}

void end_picker(state& current) {
	// THROUGH THE ABI'S CLOSE, so the host hears `closing` and drops its
	// snapshot - the history view it pinned, the arena it filled - whichever
	// way the picker ended (#251's review).
	if (current.picker.active)
		context_of(current).loop().close_picker(current);
}

bool restore_pushed_line(state& current) {
	lesh::tl::vector<pushed_line>& pushed = context_of(current).actions().pushed;
	if (pushed.empty() || !current.buffer.empty())
		return false;
	pushed_line line = std::move(pushed.back());
	pushed.pop_back();
	// The pushing call snapped it to a cluster of this same text.
	const position at = position::from_byte_offset(
		line.cursor < line.text.size() ? line.cursor : line.text.size());
	apply_edit(current, position{}, position{}, line.text.view(), &at);
	return true;
}

// F-5's hold, and the loop's two calls around it. See editor.h.
std::optional<std::chrono::steady_clock::time_point>
keymap_deadline(const state& current) noexcept {
	return current.keymaps.holding() ? current.keymaps.hold_deadline : std::nullopt;
}

effects keymap_expire(state& current, std::chrono::steady_clock::time_point now) {
	effects out;
	if (!current.keymaps.holding())
		return out;
	// An early wake - poll(2) returning on a signal, a replay stepping time
	// coarsely - must not resolve a sequence that was still in flight.
	if (current.keymaps.hold_deadline.has_value() && now < *current.keymaps.hold_deadline)
		return out;

	if (current.keymaps.escape_ran) {
		current.keymaps.clear_hold();
		return out;
	}
	tl::small_string held;
	held.swap(current.keymaps.pending);
	current.keymaps.hold_deadline.reset();
	// The longest exact match is the held sequence's own, if it has one: nothing
	// longer can arrive now. A lone printable that was held only because
	// something longer was bound falls to the floor and types itself, which is
	// what makes `bind gg ...` survivable for anyone who wanted a single `g`.
	(void)run_longest_start(current, held, held.size(), out);
	return out;
}

// A bound shell function's writes, landing (#186).
//
// ONE MUTATION for the whole of what the function assigned, so one undo step
// takes the line back to what it was before the key - however many of
// `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR` it wrote, in whatever order.
// A function that only moved the cursor moves the cursor: no generation bump,
// because the buffer did not change (A-10).
//
// The cursor clamps into the text and snaps BACK onto a cluster boundary, the
// rule `lesh_cursor_set` follows at commit (F-3): `$CURSOR` counts characters
// the way zsh's does, and a character offset can fall inside a cluster that the
// editor never lets the cursor split.
namespace {

// True when the answer was current - applied, or already what the buffer held -
// which is the condition its `then` actions run on.
bool apply_set_buffer(state& current, const set_buffer& written, effects& out) {
	if (!(written.computed_against == current.gen))
		return false;   // N-4: an answer for a buffer that has since moved
	const std::string_view text{written.text};
	std::size_t at = written.cursor < text.size() ? written.cursor : text.size();
	if (at != 0 && at < text.size()
	    && grapheme::next_boundary(text, grapheme::prev_boundary(text, at)) != at)
		at = grapheme::prev_boundary(text, at);
	const position cursor = position::from_byte_offset(at);

	if (current.buffer.text() == text) {
		if (!(current.cursor == cursor)) {
			current.cursor = cursor;
			out.push_back(render_request{});
		}
		return true;
	}
	// Its own undo step, on both sides - a paste's reasoning (below), and for
	// the same reason: this is a mutation, not typing.
	current.undo.break_coalescing();
	apply_edit(current, position{}, current.buffer.end_position(), text, &cursor);
	current.undo.break_coalescing();
	out.push_back(render_request{});
	out.push_back(worker_request{current.gen});
	return true;
}

// A PASTE WHILE A PICKER IS OPEN TYPES INTO ITS QUERY (#251's review), at the
// query's cursor, as fish's `__fish_paste` does into its search field and atuin
// into its own. The picker's keymap is opaque - the buffer under it is untouched
// until the picker closes - so a paste is the picker's as every key is, and it
// goes through the same action the keymap's default runs for a typed one.
//
// ONE LINE OF QUERY. A line break is a space (CRLF one space, not two), and so
// is a tab; every other control byte goes, as fish's `string replace -ra
// [[:cntrl:]] ''` drops it. fish 4.9.3 keeps the newline itself - it types a
// literal line break into the search field, which then matches nothing - and
// that is the half not copied: a paste of two words on two lines is two words.
void paste_into_picker(state& current, std::string_view pasted, effects& out) {
	invocation how;
	how.keys.reserve(pasted.size());
	for (std::size_t at = 0; at < pasted.size(); ++at) {
		const unsigned char byte = static_cast<unsigned char>(pasted[at]);
		if (byte == '\r' && at + 1 < pasted.size() && pasted[at + 1] == '\n')
			continue;   // the CR of a CRLF: its LF is the space
		if (byte == '\r' || byte == '\n' || byte == '\t')
			how.keys.push_back(' ');
		else if (byte >= 0x20 && byte != 0x7F)
			how.keys.push_back(static_cast<char>(byte));
	}
	if (how.keys.empty())
		return;
	action_result ran = context_of(current).loop().invoke(current, "picker_self_insert", how);
	out.append(std::make_move_iterator(ran.produced.begin()),
	           std::make_move_iterator(ran.produced.end()));
}

} // namespace

namespace {

// A byte that ends a word: a blank or an operator's.
constexpr bool ends_word(char c) noexcept {
	switch (c) {
		case ' ': case '\t': case '\n': case ';': case '|':
		case '&': case '<': case '>': case '(': case ')':
			return true;
		default:
			return false;
	}
}

// A key that takes text away behind the cursor, by what it sends: Backspace in
// its three spellings, and Ctrl-W.
bool erases_backward(const key_event& key) noexcept {
	if (key.named)
		return key.key == named_key::backspace;
	if (key.modifiers.ctrl)
		return key.codepoint == 'h' || key.codepoint == 'w';
	return key.codepoint == 0x7F || key.codepoint == 0x08 || key.codepoint == 0x17;
}

// THE OPEN POPUP FOLLOWS THE KEY (#457), in the key's own turn: the rows it was
// gathered with, less the ones the word no longer matches, or a fresh answer
// where the host has it in memory. Otherwise the list stays as it is, `stale`,
// and the pause asks.
void refilter_popup(state& current, effects& out) {
	registry& reg = context_of(current).actions();
	pager_state& pager = current.pager;
	pager.stale = true;
	if (pager.answer == 0 || reg.host == nullptr)
		return;
	const std::string_view text = current.buffer.text();
	const refiltered_candidates answer = reg.host->carry_out(want_refilter{
		text.data(), text.size(), current.cursor.byte_offset(), &reg.completion, pager.answer});
	switch (answer.what) {
		case refiltered_candidates::verdict::later:
			return;
		case refiltered_candidates::verdict::at_once:
			reg.popup_from_held = true;
			invoke_action(current, "popup_open_automatically", {}, out);
			reg.popup_from_held = false;
			return;
		case refiltered_candidates::verdict::rows:
			break;
	}
	refilter_pager(pager, answer, current.cursor);
	if (offers_nothing(pager, text)) {
		reg.popup_returns = typed_word_start(text, current.cursor.byte_offset());
		close_automatic_popup(current);
	}
}

struct line_before {
	generation gen;
	position cursor;
	std::size_t length;
	bool waiting_popup;   // one that opened by itself, with its keys and nobody in it
	bool written;         // a row of the open list stood in the line
};

// THE AUTOMATIC POPUP'S TURN (#453), after everything the event did. Two jobs:
// a typed word arms the pause, and an open popup closes the moment the line is
// no longer the word it was for.
//
// DECIDED FROM WHAT THE EVENT DID and not from which action ran, so a rebound
// key, a paste, an accepted suggestion and a history recall need no list here:
// typing is a self-inserting key after which the cursor moved over exactly the
// bytes the line grew by.
void follow_typing(state& current, const event& incoming, const line_before& before,
                   effects& out) {
	registry& reg = context_of(current).actions();
	pager_state& pager = current.pager;
	const bool on = reg.completion.auto_open;
	const std::string_view text = current.buffer.text();
	const std::size_t at = current.cursor.byte_offset();
	const std::size_t was = before.cursor.byte_offset();
	const bool edited = !(current.gen == before.gen);

	const auto* const key = std::get_if<key_event>(&incoming);
	const bool typed = edited && key != nullptr && is_self_inserting(*key) && at > was
	                   && at - was <= 4 && text.size() == before.length + (at - was);
	const bool erased = edited && key != nullptr && erases_backward(*key) && at < was
	                    && text.size() + (was - at) == before.length;
	const std::size_t start = typed || erased ? typed_word_start(text, at) : at;
	const bool in_word = start < at && (at == text.size() || ends_word(text[at]));

	// WHERE A BACKSPACE MAY BRING THE LIST BACK (#457), for as long as the keys
	// stay in that word.
	if (reg.popup_accepted != lesh_registry::no_word)
		reg.popup_returns = std::exchange(reg.popup_accepted, lesh_registry::no_word);
	else if ((edited || at != was) && (!(typed || erased) || start != reg.popup_returns))
		reg.popup_returns = lesh_registry::no_word;

	// The list's own turn: its edit is a row, or the common part it was opened on.
	if (std::exchange(pager.opening, false))
		return;

	const bool elsewhere = current.picker.active || current.panels.focused() != nullptr;
	const bool was_open = pager.automatic && pager.open;
	if (pager.automatic && pager.open) {
		const std::string_view top = current.keymaps.layers.back();
		bool keep = (on || pager.by_key) && !elsewhere && !std::holds_alternative<signal_event>(incoming)
		            && (top == keymap_registry::pager_auto || top == keymap_registry::pager
		                || (current.keymaps.layers.size() == 1 && top != keymap_registry::vi_command))
		            && (edited ? in_word : at == was);
		// A key the popup has no use for ends it when it changed nothing too, as it
		// ends one that was entered (#492), and for this word.
		if (keep && key != nullptr && !edited && at == was && before.waiting_popup
		    && top == keymap_registry::pager_auto && !current.keymaps.holding()) {
			keep = false;
			reg.popup_dismissed = typed_word_start(text, at);
		}
		// Enter, Ctrl-C, a bound function: whatever writes below the line wants
		// the popup's rows back first.
		for (const effect& one : out)
			keep = keep && !std::holds_alternative<line_accepted>(one)
			       && !std::holds_alternative<line_cancelled>(one)
			       && !std::holds_alternative<end_of_file>(one)
			       && !std::holds_alternative<run_shell_function>(one);
		if (!keep) {
			close_automatic_popup(current);
			out.push_back(render_request{});
		} else if (edited) {
			refilter_popup(current, out);
			if (!pager.stale)
				return;   // it followed, or closed: nothing to wait for
		}
	}

	if (!(on || pager.by_key) || !in_word || elsewhere || current.keymaps.mode() == keymap_registry::vi_command)
		return;
	if (current.keymaps.layers.size() != 1
	    && !(pager.automatic && current.keymaps.layers.size() == 2
	         && current.keymaps.layers.back() == keymap_registry::pager_auto))
		return;
	// BACKSPACE OPENS NOTHING (#457): what is closed stays closed, but for the
	// word above.
	if (erased && !was_open && reg.popup_returns != start)
		return;
	// ESCAPE'S WORD (#453): closed until another word begins, even one begun at
	// the same place.
	if (typed && start == was)
		reg.popup_dismissed = lesh_registry::no_word;
	if (reg.popup_dismissed == start)
		return;
	reg.popup_dismissed = lesh_registry::no_word;
	out.push_back(popup_pause{current.gen, current.cursor, pager.automatic && pager.open});
}

} // namespace

std::size_t typed_word_start(std::string_view text, std::size_t at) noexcept {
	while (at > 0) {
		if (ends_word(text[at - 1])) {
			std::size_t slashes = 0;
			while (slashes + 1 < at && text[at - 2 - slashes] == '\\')
				++slashes;
			if (slashes % 2 == 0)
				break;
		}
		--at;
	}
	return at;
}

bool automatic_popup_wants_its_keys(const state& current) noexcept {
	return current.pager.automatic && current.pager.open && current.keymaps.layers.size() == 1;
}

void give_automatic_popup_its_keys(state& current) {
	if (automatic_popup_wants_its_keys(current))
		current.keymaps.push(keymap_registry::pager_auto);
}

void close_automatic_popup(state& current) {
	if (current.pager.automatic)
		close_completion(current);
}

void close_completion(state& current) {
	if (!current.pager.open && !current.pager.automatic)
		return;
	// Wherever the layer is: a key may have pushed another above it.
	tl::vector<tl::small_string>& layers = current.keymaps.layers;
	for (std::size_t depth = layers.size(); depth-- > 1;) {
		if (layers[depth] == keymap_registry::pager_auto || layers[depth] == keymap_registry::pager) {
			layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(depth));
			break;
		}
	}
	current.pager.clear();
}

effects step(state& current, const event& incoming,
             std::optional<std::chrono::steady_clock::time_point> now) {
	log_event(incoming);   // #109's `event` category, and N-3's replay file
	effects out;
	const line_before before{current.gen, current.cursor, current.buffer.text().size(),
	                         current.pager.automatic && current.keymaps.layers.back() == keymap_registry::pager_auto,
	                         current.pager.written};

	if (const auto* key = std::get_if<key_event>(&incoming)) {
		handle_key(current, *key, now, out);
	} else if (const auto* resize = std::get_if<resize_event>(&incoming)) {
		current.columns = resize->columns;
		current.rows = resize->rows;
		// F-37 keeps full repaints for resize and explicit requests only.
		out.push_back(render_request{});
	} else if (const auto* result = std::get_if<worker_result>(&incoming)) {
		// N-4, and the reason the generation exists at all: a result computed
		// against a buffer the user has since changed is DROPPED, unlooked at.
		// #90 makes the same rule structural on the worker's side - its arena is
		// reset per request, so a stale parse's memory is gone rather than merely
		// ignored. There is nothing to apply yet; #93 gives results a payload.
		if (result->computed_against == current.gen)
			out.push_back(render_request{});
	} else if (std::holds_alternative<job_notice>(incoming)) {
		// F-39: the loop prints the notice above the prompt and the edit line
		// repaints intact beneath it. No editor state changes - that is the
		// requirement, not an omission.
		out.push_back(render_request{});
	} else if (const auto* injected = std::get_if<injected_input>(&incoming)) {
		current.pending.injected += injected->text;
	} else if (std::holds_alternative<signal_event>(incoming)) {
		// The entrance exists, which is what A-9 asks for; the binding does not.
		// #98 settled the behaviour - Ctrl-C while typing runs the rebindable
		// `cancel-line` action AND fires the INT trap, the zsh way - but a signal
		// binding is keymap data like any other, and keymaps are #93's.
	} else if (const auto* timer = std::get_if<timer_fired>(&incoming);
	           timer != nullptr && timer->id == k_keys_waited) {
		out = keymap_expire(current, now.value_or(std::chrono::steady_clock::time_point::max()));
	} else if (timer != nullptr) {
		// #168: THE HOST SAID WHEN, AND THE DISPATCH IS HERE. The driver owns the
		// clock, the due instants and the table of armed timers, so it is the only
		// side that can notice one came due; running the action is dispatch by
		// name through the registry, which is what this function does for a key
		// and which the driver used to do a second time, through a harness of its
		// own, for a timer. One dispatcher.
		//
		// `invoke_action` and not `run_binding`: no keys were typed, so there is
		// no sequence to fold into the change record and nothing for `.` to
		// repeat. A timer runs its action and commits it, which is exactly what
		// the driver's own dispatch did.
		//
		// ONE INDEXED READ turns the handle back into a name, and the name is
		// resolved through the registry here rather than at arm time - which is
		// what keeps a timer armed before its action is registered legal.
		const std::string_view named =
			timer_action_name(context_of(current).actions(), timer->action);
		registry& reg = context_of(current).actions();
		reg.completion_waited = timer->id == k_completion_waited;
		reg.completion_late = timer->id == k_completion_late;
		if (!named.empty())
			invoke_action(current, named, {}, out);
		reg.completion_waited = reg.completion_late = false;
	} else if (const auto* written = std::get_if<set_buffer>(&incoming)) {
		// The writes, then what the function asked for (#186 step 2) - by name,
		// through `invoke_action`, a timer's reasoning: no keys were typed. So
		// `accept_line` here is the action Enter runs, F-35 included: an
		// incomplete line grows a newline rather than running.
		if (apply_set_buffer(current, *written, out))
			for (const tl::small_string& name : written->then)
				invoke_action(current, name, {}, out);
	} else if (const auto* pasted = std::get_if<paste_event>(&incoming)) {
		// F-6, #111's decoder having already established the wholeness: the
		// payload lands through the one apply_edit as ONE buffer mutation, ONE
		// undo entry, ONE generation bump, at the cursor, landing (apply_edit's
		// default) after the inserted text. A pasted newline rides straight into
		// `with` as a newline, not Enter - this is a mutation, not a key, so
		// F-35's accept-or-insert decision never runs.
		//
		// Coalescing is broken on BOTH sides, not just before: breaking only
		// before stops a paste from extending a preceding typing run, but
		// apply_edit's record() would otherwise leave the history "coalescing"
		// again afterwards (a paste is shaped like a plain insertion), letting
		// the next typed character fold into it. A paste is its own undo step,
		// full stop.
		lesh_registry& reg = context_of(current).actions();
		constexpr std::string_view kPaste{"bracketed_paste"};
		std::string_view runs = kPaste;
		if (reg.on_binding != nullptr) [[unlikely]]
			runs = reg.on_binding(reg.on_binding_data, current, kPaste);
		// No key of a list's either (#492): it ends, and the text goes in.
		const leaving_the_list left{
			current, !current.picker.active && current.pager.open
						 && current.keymaps.layers.back() == keymap_registry::pager, out};
		if (current.picker.active) {
			paste_into_picker(current, pasted->text, out);
		} else if (runs != kPaste) {
			reg.pasted.assign(pasted->text);
			invoke_action(current, runs, {}, out);
		} else {
			std::string_view text = pasted->text;
			tl::small_string rewritten;
			const lesh_registry& actions = context_of(current).actions();
			if (actions.rewrite_paste != nullptr &&
			    actions.rewrite_paste(actions.rewrite_paste_data, text, rewritten))
				text = rewritten;
			position behind;
			const bool parts = !text.empty() && current.wants_blank_behind(current.cursor);
			if (parts) {
				behind = position::from_byte_offset(current.cursor.byte_offset() + text.size());
				if (text.data() != rewritten.data())
					rewritten.assign(text.data(), text.size());
				rewritten.push_back(' ');
				text = rewritten;
			}
			current.undo.break_coalescing();
			apply_edit(current, current.cursor, current.cursor, text, parts ? &behind : nullptr);
			current.undo.break_coalescing();
			// Mirrors what a mutating action's commit emits (loop_harness::invoke):
			// a redraw, plus a worker request tagged with the generation the
			// mutation just produced.
			out.push_back(render_request{});
			out.push_back(worker_request{current.gen});
		}
	}

	// Pending input is drained before the next real event is read, so a lesh
	// function that injects text sees it take effect within the turn that
	// injected it rather than on the next keystroke.
	drain_pending(current, out);
	// A word begins (#475), whether or not the popup opens by itself. Behind a name
	// that can still be swapped it does not, until the list closes.
	if (!current.pager.written && (!(current.gen == before.gen) || before.written)) {
		const std::string_view text = current.buffer.text();
		const std::size_t at = current.cursor.byte_offset();
		leshper::host* const host = context_of(current).actions().host;
		if (at > 0 && text[at - 1] == ' ' && host != nullptr)
			host->word_begins(text, at);
	}
	// One branch when `lesh.complete.auto` is off (#453).
	if (context_of(current).actions().completion.auto_open || current.pager.automatic)
		follow_typing(current, incoming, before, out);
	return out;
}

} // namespace lesh::leshper
