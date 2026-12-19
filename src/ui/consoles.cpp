#include "ui/consoles.h"

#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "substrate/grapheme.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <system_error>

namespace lesh::ui {

// ---------------------------------------------------------------------------
// `bind`
// ---------------------------------------------------------------------------

// The runtime declares `binding_console` because `lesh_runtime` cannot call a
// keymap function - `lesh_runtime` links `lesh_syntax` and nothing above it,
// and the editor must not be reachable from a builtin or every `lesh -c` would
// link it. `lesh_ui` links both halves; this is the implementation.

namespace {

[[nodiscard]] leshper::keymap* keymap_named(leshper::editing_context& context,
                                            std::string_view name) {
	return context.keymaps().find(name.empty() ? leshper::keymap_registry::emacs : name);
}

[[nodiscard]] bool action_exists(leshper::editing_context& context, std::string_view action) {
	std::int32_t exists = 0;
	const tl::small_string name{action};
	return lesh_action_exists(&context.actions(), name.c_str(), &exists) == LESH_OK
	       && exists != 0;
}

// An action name for a function: `function_` and the function's name folded
// into snake_case, the only spelling `lesh_action_register` takes. Folding is
// lossy (`a-b` and `a_b` meet), which is why the caller checks for a collision
// and why `function_of` answers from a table rather than by unfolding.
void action_name_for(std::string_view function, tl::small_string& into) {
	into.assign("function_");
	for (const char c : function) {
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
			into.push_back(c);
		else if (c >= 'A' && c <= 'Z')
			into.push_back(static_cast<char>(c - 'A' + 'a'));
		else
			into.push_back('_');
	}
}

} // namespace

void leshper_binding_console::keymap_names(tl::vector<tl::small_string>& into) const {
	_context->keymaps().names(into);
}

void leshper_binding_console::action_names(tl::vector<tl::small_string>& into) const {
	// The registry's map is already ordered by name.
	into.clear();
	into.reserve(_context->actions().actions.size());
	for (const auto& one : _context->actions().actions)
		into.emplace_back(one.first);
}

runtime::binding_console::outcome
leshper_binding_console::create_keymap(std::string_view name, std::string_view from) {
	return _context->keymaps().create(name, from) != nullptr ? outcome::ok
	                                                         : outcome::no_such_keymap;
}

runtime::binding_console::outcome leshper_binding_console::bind_key(
	std::string_view name, std::string_view notation, std::string_view action) {
	leshper::keymap* map = keymap_named(*_context, name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	// Bound to something that exists, or the binding is a typo that only shows
	// up as a dead key months later.
	if (!action.empty() && !action_exists(*_context, action))
		return outcome::no_such_action;
	map->bind(encoded, action);
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::lookup_key(
	std::string_view name, std::string_view notation, tl::small_string& action_out) const {
	const leshper::keymap* map = keymap_named(*_context, name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	const auto* bound = map->action_for(encoded);
	action_out.assign(bound != nullptr ? bound->view() : std::string_view{});
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::list_bindings(
	std::string_view name, tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const {
	const leshper::keymap* map = keymap_named(*_context, name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	into.clear();
	for (const leshper::keymap::entry& one : map->entries())
		into.emplace_back(leshper::render_key_notation(one.keys), one.action);
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::bind_function(
	std::string_view name, std::string_view notation, std::string_view function) {
	// The keymap and the notation are checked BEFORE anything is registered, so
	// a refused `bind -x` leaves no action behind.
	leshper::keymap* map = keymap_named(*_context, name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	const bound_function* record = record_for_function(function);
	if (record == nullptr)
		return outcome::no_such_action;
	map->bind(encoded, record->action);
	return outcome::ok;
}

bool leshper_binding_console::function_of(std::string_view action,
                                          tl::small_string& function_out) const {
	const bound_function* record = record_for_action(action);
	if (record == nullptr)
		return false;
	function_out = record->function;
	return true;
}

const leshper_binding_console::bound_function*
leshper_binding_console::record_for_action(std::string_view action) const {
	for (const auto& one : _functions)
		if (one->action == action)
			return one.get();
	return nullptr;
}

const leshper_binding_console::bound_function*
leshper_binding_console::record_for_function(std::string_view function) {
	// One action per function for the life of the session: binding the same
	// function to a second key reuses it, and so does re-sourcing an rc file.
	for (const auto& one : _functions)
		if (one->function == function)
			return one.get();

	// A fresh name, then - suffixed past anything already registered, whether
	// that is another function whose name folded the same way or an action a
	// binding happened to call `function_something`.
	tl::small_string action;
	action_name_for(function, action);
	const std::size_t stem = action.size();
	for (unsigned suffix = 2; action_exists(*_context, action); ++suffix) {
		action.resize(stem);
		action += '_';
		action.append(tl::decimal{suffix});
	}

	bound_function& added =
		*_functions.emplace_back(std::make_unique<bound_function>(bound_function{function, action}));
	if (lesh_action_register(&_context->actions(), added.action.c_str(),
	                         &leshper_binding_console::run_bound, &added)
	    != LESH_OK) {
		_functions.pop_back();
		return nullptr;
	}
	return &added;
}

std::int32_t leshper_binding_console::run_bound(lesh_editor* editor, const lesh_invocation*,
                                                void* record) {
	// THE WHOLE BODY: ask the host. Running a shell function is not something an
	// action can do - it is inside a keystroke's dispatch, with the editor's
	// writes still staged and the terminal in raw mode - so it leaves as an
	// effect, after the commit, and the loop performs it (#186).
	return lesh_run_shell_function(editor,
	                               static_cast<const bound_function*>(record)->function.c_str());
}

// ---------------------------------------------------------------------------
// `$BUFFER` and friends
// ---------------------------------------------------------------------------

namespace {

// Characters - code points - before byte `end` of `text`, by
// grapheme::character_length's rule: the one `${#BUFFER}` and the pattern
// matcher count with, so `$'\x80\x80a'` is three characters to all of them, as
// it is to zsh's CURSOR and ${#BUFFER} (#238). Walked over the WHOLE text and
// stopped at `end`, rather than counted in a prefix view: the view's end would
// make two invalid bytes before the cursor an unfinished sequence, one character
// where the line has two.
//
// `end` may fall inside a character - a cursor written in bytes is snapped to a
// CLUSTER, which a run of malformed bytes need not share boundaries with - and a
// character that straddles it counts, as the one the cursor sits on.
[[nodiscard]] std::size_t characters_in(std::string_view text, std::size_t end) noexcept {
	std::size_t at = grapheme::ascii_prefix(text.substr(0, end));
	std::size_t count = at;
	for (; at < end; at += grapheme::character_length(text, at))
		++count;
	return count;
}

// The byte offset of character `n`, or the end when there are fewer.
[[nodiscard]] std::size_t byte_of_character(std::string_view text, std::size_t n) noexcept {
	std::size_t at = 0;
	for (std::size_t seen = 0; at < text.size() && seen < n; ++seen)
		at += grapheme::character_length(text, at);
	return at;
}

} // namespace

void buffer_console::begin(std::string_view text, std::size_t cursor) {
	_text.assign(text);
	_editing = true;
	_written = false;
	_actions.clear();
	set_cursor_bytes(cursor);
}

bool buffer_console::end(tl::small_string& text_out, std::size_t& cursor_out) {
	_editing = false;
	if (!_written)
		return false;
	_written = false;
	text_out.assign(_text);
	cursor_out = _cursor;
	return true;
}

runtime::editor_console::outcome buffer_console::queue_action(std::string_view action) {
	if (!_editing)
		return outcome::not_editing;
	// ONCE, in the order first asked: zsh's accept-line is a flag, and a widget
	// that calls it twice runs its line once (measured, zsh 5.9).
	if (std::find(_actions.begin(), _actions.end(), action) == _actions.end())
		_actions.emplace_back(action);
	return outcome::ok;
}

void buffer_console::take_actions(tl::vector<tl::small_string>& out) {
	out.clear();
	out.swap(_actions);
}

void buffer_console::set_cursor_bytes(std::size_t at) noexcept {
	const std::string_view text{_text};
	if (at > text.size())
		at = text.size();
	// Onto a cluster boundary, backwards - the editor's F-3, kept here too so a
	// read after a write already tells the truth about where the cursor will be.
	if (at != 0 && at < text.size()
	    && grapheme::next_boundary(text, grapheme::prev_boundary(text, at)) != at)
		at = grapheme::prev_boundary(text, at);
	_cursor = at;
}

bool buffer_console::read(variable which, std::string_view& out) {
	if (!_editing)
		return false;
	const std::string_view text{_text};
	switch (which) {
		case variable::buffer:
			out = text;
			return true;
		case variable::lbuffer:
			out = text.substr(0, _cursor);
			return true;
		case variable::rbuffer:
			out = text.substr(_cursor);
			return true;
		case variable::cursor:
			_digits.assign(tl::decimal{characters_in(text, _cursor)});
			out = _digits;
			return true;
	}
	return false;
}

runtime::editor_console::outcome buffer_console::write(variable which, std::string_view value) {
	if (!_editing)
		return outcome::not_editing;

	// Every new text is built in `_scratch` and swapped in, never assigned over
	// `_text` in place: the value may be a view INTO `_text` (`BUFFER=$LBUFFER`),
	// and the old text is what the cursor arithmetic below is measured against.
	switch (which) {
		case variable::buffer: {
			const std::size_t keep = characters_in(_text, _cursor);
			_scratch.assign(value);
			_text.swap(_scratch);
			set_cursor_bytes(byte_of_character(_text, keep));
			break;
		}
		case variable::lbuffer: {
			_scratch.assign(value);
			_scratch.append(std::string_view{_text}.substr(_cursor));
			_text.swap(_scratch);
			set_cursor_bytes(value.size());
			break;
		}
		case variable::rbuffer: {
			_scratch.assign(std::string_view{_text}.substr(0, _cursor));
			_scratch.append(value);
			_text.swap(_scratch);
			set_cursor_bytes(_cursor);
			break;
		}
		case variable::cursor: {
			// An integer, optionally signed; zsh's own clamp does the rest. zsh
			// would evaluate `abc` arithmetically, and `CURSOR=$((...))` is how
			// arithmetic is spelled here.
			const char* const first = value.data();
			const char* const last = value.data() + value.size();
			long long n = 0;
			const auto [end, ec] = std::from_chars(first, last, n);
			if (value.empty() || ec != std::errc{} || end != last)
				return outcome::not_a_number;
			const std::size_t characters =
				n <= 0 ? 0 : static_cast<std::size_t>(n);
			set_cursor_bytes(byte_of_character(_text, characters));
			break;
		}
	}
	_written = true;
	return outcome::ok;
}

} // namespace lesh::ui
