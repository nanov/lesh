// The widgets zsh's editor runs by itself - `zle-line-init`, `zle-line-finish`,
// `zle-keymap-select`, `zle-line-pre-redraw`, `zle-history-line-set` (#488) -
// and what a widget's function asks of the editor while it runs.
//
// A HOOK IS NOT A BOUND KEY. `run_bound_function` erases the frame and gives the
// terminal away, which is right for a key that may start fzf and wrong for code
// that runs at every key: it would flicker, and the keys typed meanwhile would
// echo. A hook runs with the frame standing and the terminal in the editor's
// modes, as in zsh. What it leaves is applied and the next frame shows it.
//
// NOTHING IS PAID WITHOUT ONE: `event_loop` tests one byte of the binding
// console (`line_hooks`) where a hook would run.

#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "runtime/cooperation.h"
#include "runtime/diagnostic.h"
#include "runtime/zle.h"
#include "substrate/grapheme.h"
#include "substrate/high_fd.h"
#include "substrate/log.h"
#include "ui/consoles.h"
#include "ui/loop.h"
#include "ui/shell_side.h"

#include <algorithm>
#include <csignal>
#include <fcntl.h>
#include <iterator>
#include <unistd.h>

namespace lesh::ui {

namespace {

using leshper::keymap_registry;

// What ends the line, opens a list or waits for another key: such an action
// runs when the function is over, in the order asked.
constexpr std::string_view kAfterTheFunction[] = {
	"accept_line", "cancel_line", "clear_screen", "complete_word", "copy_kill_to_clipboard",
	"copy_to_clipboard", "directory_picker", "edit_command_line", "end_of_file",
	"execute_autosuggestion", "history_search", "reverse_menu_complete",
};

constexpr std::string_view kVisual{"vi_visual"};

[[nodiscard]] bool in_visual(const leshper::state& state) noexcept {
	return !state.keymaps.layers.empty() && state.keymaps.layers.back() == kVisual;
}

// zsh's region is a flag that vi's command mode looks at; lesh's visual mode is a
// keymap on top of it. One follows the other.
void follow_region(leshper::state& state, bool active) {
	if (active && !in_visual(state) && state.keymaps.mode() == keymap_registry::vi_command)
		state.keymaps.push(kVisual);
	else if (!active && in_visual(state))
		(void)state.keymaps.pop();
}

[[nodiscard]] bool waits_for_the_end(std::string_view action) noexcept {
	return std::binary_search(std::begin(kAfterTheFunction), std::end(kAfterTheFunction), action);
}

} // namespace

std::string_view event_loop::zsh_keymap() const noexcept {
	const std::string_view mode = _state.keymaps.mode();
	if (mode == keymap_registry::vi_command || mode == "vi_visual")
		return "vicmd";
	if (mode == keymap_registry::emacs || mode == keymap_registry::vi_insert)
		return "main";
	const std::string_view known = runtime::zle::zsh_keymap_name(mode);
	return known.empty() ? mode : known;
}

// ---------------------------------------------------------------------------
// The line, while a function runs
// ---------------------------------------------------------------------------

void event_loop::line_console::commit() {
	std::size_t cursor = 0;
	if (!take_writes(_written, cursor) || call.reads_only)
		return;
	leshper::state& state = _loop._state;
	const shell_executing_flag::pause reading{*_loop._executing};
	_loop.keep_effects(step(state, leshper::set_buffer{state.gen, _written, cursor}, {}));
	refresh(state.buffer.text(), state.cursor.byte_offset());
}

runtime::editor_console::widget_facts event_loop::line_console::facts() {
	const leshper::state& state = _loop._state;
	widget_facts now;
	now.keymap = _loop.zsh_keymap();
	if (const auto* const cut = state.kills.get(leshper::kill_store::unnamed))
		// The newline a line of vi's was cut with is not in $CUTBUFFER.
		now.cut = std::string_view{cut->text}.substr(
			0, cut->text.size()
				   - ((cut->flags & leshper::kill_linewise) != 0 && cut->text.view().ends_with('\n') ? 1 : 0));
	const std::string_view line = state.buffer.text();
	now.mark = characters(line, state.selection_anchor().byte_offset());
	now.region_active = state.selection_active();
	if (state.walk.active)
		now.history_back = state.walk.index;
	now.pending = _loop._keys_behind + _typed.size();
	if (const auto* const offer = state.proposals.find(LESH_PROPOSAL_AUTOSUGGESTION, 0);
	    offer != nullptr && text() == line && std::string_view{offer->bytes}.starts_with(line))
		now.suggestion = std::string_view{offer->bytes}.substr(line.size());
	return now;
}

void event_loop::line_console::set_region(std::size_t mark, bool active) {
	commit();
	leshper::state& state = _loop._state;
	const std::string_view line = state.buffer.text();
	const std::size_t at = bytes_of(line, mark);
	state.set_selection(
		state.buffer.clamped(leshper::position::from_byte_offset(at)), active);
	follow_region(state, active);
}

void event_loop::line_console::set_cut(std::string_view cut) {
	_loop._state.kills.put(leshper::kill_store::unnamed, cut, leshper::kill_charwise);
}

runtime::editor_console::outcome event_loop::line_console::run_action(
	std::string_view action, std::optional<std::uint32_t> numeric) {
	if (!editing())
		return outcome::not_editing;
	leshper::state& state = _loop._state;
	// Up is lesh's own `up-line-or-history`: a function the key was given does with
	// `zle .up-line-or-history` what the key does.
	if (!call.stands_for.empty() && action == runtime::zle::widget(call.widget, runtime::zle::family::line).action)
		action = call.stands_for;
	if (action == "delete_backward_char" && call.widget == "vi-backward-delete-char"
	    && state.keymaps.mode() == keymap_registry::vi_command)
		action = "vi_backward_delete_char";
	const bool region = state.selection_active();
	if (action == "vi_command_mode" && state.keymaps.mode() == keymap_registry::vi_command)
		return outcome::not_editing;  // it is on: no step to the left, and status 1
	if (action == "vi_visual_mode" && region) {
		state.set_selection(state.selection_anchor(), false);
		follow_region(state, false);
		return outcome::ok;
	}
	if (region && in_visual(state)) {
		if (action == "vi_delete_operator" || action == "vi_delete_char")
			action = "vi_visual_delete";
		else if (action == "vi_change_operator" || action == "vi_substitute_char")
			action = "vi_visual_change";
		else if (action == "vi_yank_operator")
			action = "vi_visual_yank";
	}
	const bool reads = reads_more(action);
	if (waits_for_the_end(action) || (reads && !_loop.may_read_nested()))
		return queue_action(action);
	commit();
	if (action == "bracketed_paste") {
		const shell_executing_flag::pause reading{*_loop._executing};
		_loop.keep_effects(step(state, leshper::paste_event{_loop._registry->pasted}, {}));
		refresh(state.buffer.text(), state.cursor.byte_offset());
		return outcome::ok;
	}
	leshper::invocation how;
	how.keys = scope != nullptr ? scope->call().keys : call.keys;
	how.numeric_argument = numeric.value_or(1);
	how.has_numeric_argument = numeric.has_value();
	if (reads) {
		const outcome read = _loop.read_rest_of(action, how);
		refresh(state.buffer.text(), state.cursor.byte_offset());
		return read;
	}
	{
		const shell_executing_flag::pause reading{*_loop._executing};
		leshper::action_result ran = context_of(state).loop().invoke(state, action, how);
		if (ran.status == LESH_ERR_NOTFOUND)
			return outcome::not_editing;
		_loop.keep_effects(std::move(ran.produced));
	}
	refresh(state.buffer.text(), state.cursor.byte_offset());
	return outcome::ok;
}

std::string_view event_loop::line_console::paste() { return _loop._registry->pasted; }

bool event_loop::line_console::use_keymap(std::string_view zsh_name) {
	leshper::keymap_registry& maps = context_of(_loop._state).keymaps();
	std::string_view name = runtime::zle::lesh_keymap_name(zsh_name);
	if (zsh_name == "main")
		name = _loop._options.line_mode.empty() ? keymap_registry::emacs
		                                        : std::string_view{_loop._options.line_mode};
	else if (name.empty())
		name = zsh_name;
	if (maps.find(name) == nullptr)
		return false;
	if (_loop._state.keymaps.mode() != name)
		_loop._state.keymaps.set_mode(name);
	return true;
}

void event_loop::line_console::type(std::string_view bytes) {
	// In front of what an earlier `zle -U` of the same function left.
	tl::small_string all{bytes};
	all.append(_typed);
	_typed.swap(all);
}

// First what `zle -U` pushed, then the keys that came behind the one the widget
// is bound to: they are this function's if it reads any.
bool event_loop::line_console::next_typed(tl::string& out) {
	if (_typed.empty()) {
		tl::vector<leshper::event>& behind = _loop._typeahead;
		if (behind.empty())
			_loop.take_this_walks_tail(behind);
		if (behind.empty())
			return false;
		if (const auto* const key = std::get_if<leshper::key_event>(&behind.front()))
			(void)leshper::append_legacy_bytes(*key, _typed);
		else if (const auto* const paste = std::get_if<leshper::paste_event>(&behind.front()))
			_typed.append(paste->text);
		if (_typed.empty())
			return false;
		behind.erase(behind.begin());
		if (_loop._keys_behind != 0)
			--_loop._keys_behind;
	}
	const std::string_view all{_typed};
	const std::size_t length = grapheme::character_length(all, 0);
	out.append(all.substr(0, length));
	tl::small_string rest{all.substr(length)};
	_typed.swap(rest);
	return true;
}

void event_loop::line_console::show_message(std::string_view text) {
	_loop._message_passes = false;
	_loop._message.clear();
	for (const char c : text) {
		const auto b = static_cast<unsigned char>(c);
		if (c == '\n' || b >= 0x20)
			_loop._message.push_back(c);
		else
			_loop._message.push_back(' ');
	}
}

void event_loop::line_console::reset_prompt() {
	// `vared`'s prompt is not made of the shell's.
	if (_loop._shell == nullptr || _loop._editing_value)
		return;
	const shell_executing_flag::pause reading{*_loop._executing};
	_loop._shell->render_prompt();
	_loop._prompt_reset = true;
}

void event_loop::line_console::make_room() {
	if (_loop._have_previous)
		_loop.erase_frame();
}

void event_loop::line_console::redisplay(std::string_view text) {
	if (!text.empty() || _loop._message_passes)
		show_message(text);
	_loop._message_passes = !text.empty();
	if (_loop._picking || _loop._fds.output < 0)
		return;
	commit();
	// A bound key's function has the terminal and no frame: this one stands until
	// it ends, and `run_bound_function` takes it away.
	std::fflush(stdout);
	const shell_executing_flag::pause reading{*_loop._executing};
	_loop.render();
}

bool event_loop::command_complete() const noexcept {
	const leshper::keymap_stack& keys = _state.keymaps;
	return keys.pending_operator.empty() && keys.layers.size() <= _command_depth
	       && !keys.has_pending_count && !keys.holding();
}

runtime::editor_console::outcome event_loop::read_rest_of(std::string_view action,
                                                          const leshper::invocation& how) {
	using outcome = runtime::editor_console::outcome;
	const shell_executing_flag::pause reading{*_executing};
	_command_depth = _state.keymaps.layers.size();
	leshper::action_result ran = context_of(_state).loop().invoke(_state, action, how);
	keep_effects(std::move(ran.produced));
	if (command_complete())
		return outcome::ok;
	std::fflush(stdout);
	// What came behind the key is the rest of it.
	take_walk_tail(_typeahead);
	open_nested_read();
	_reading_command = true;
	turn_nested();
	const bool done = command_complete();
	_reading_command = false;
	close_nested_read();
	if (!done) {
		_state.keymaps.clear_hold();
		_state.keymaps.clear_count();
		if (!_state.keymaps.pending_operator.empty())
			_state.drop_selection();
		_state.keymaps.pending_operator.clear();
		while (_state.keymaps.layers.size() > _command_depth)
			(void)_state.keymaps.pop();
	}
	return done && (_widgets == nullptr || _widgets->action_read() != "vi_operator_abort")
		? outcome::ok
		: outcome::not_editing;
}

void event_loop::keep_effects(leshper::effects&& made) {
	for (leshper::effect& one : made)
		if (!std::holds_alternative<leshper::render_request>(one))
			_function_effects.push_back(std::move(one));
}

// ---------------------------------------------------------------------------
// One call
// ---------------------------------------------------------------------------

void event_loop::open_line_console() {
	_function_effects.clear();
	_prompt_reset = false;
	_keys_behind = _typeahead.size();
	if (_walk_depth == 1 && _walk_at + 1 < _carried_events.size())
		_keys_behind += _carried_events.size() - _walk_at - 1;
	else if (_walk_depth == 2 && _nested_at + 1 < _nested_events.size())
		_keys_behind += _nested_events.size() - _nested_at - 1;
	// A hook comes after the key it is run for, and a key's function is the key.
	if (_widgets != nullptr) {
		tl::small_string scratch;
		_editor_console.last_widget.assign(_in_hook ? _widgets->widget_now(scratch)
		                                            : _widgets->widget_before(scratch));
	}
	_editor_console.begin(_state.buffer.text(), _state.cursor.byte_offset());
}

event_loop::function_answer event_loop::close_line_console(const line_mark& before) {
	function_answer left;
	left.written = _editor_console.end(_function_text, left.cursor);
	_editor_console.take_actions(left.then);
	// vi's command mode has no place behind the last character, and a function
	// may leave the cursor there.
	if (_state.keymaps.mode() == keymap_registry::vi_command && !_state.selection_active()) {
		const std::string_view text = left.written ? std::string_view{_function_text}
		                                           : std::string_view{_state.buffer.text()};
		const std::size_t at = left.written ? left.cursor : _state.cursor.byte_offset();
		if (at > 0 && text[at - 1] != '\n' && (at == text.size() || text[at] == '\n')) {
			if (!left.written)
				_function_text.assign(text);
			left.cursor = grapheme::prev_boundary(_function_text, at);
			left.written = true;
		}
	}
	std::uint32_t kinds = 0;
	if (!(_state.gen == before.gen))
		kinds |= LESH_EVENT_BUFFER_CHANGED;
	if (!(_state.cursor == before.cursor))
		kinds |= LESH_EVENT_CURSOR_MOVED;
	if (!(_state.selection_anchor() == before.anchor) || _state.selection_active() != before.region)
		kinds |= LESH_EVENT_SELECTION_CHANGED;
	left.moved = kinds;
	return left;
}

void event_loop::take_typed_by_function(tl::vector<leshper::event>& into) {
	tl::small_string& typed = _editor_console.typed();
	if (typed.empty())
		return;
	leshper::input_decoder decoder;
	const leshper::input_instant now{};
	const auto sink = [&](leshper::event&& one) { into.push_back(std::move(one)); };
	decoder.feed_to(typed, now, sink);
	decoder.expire_to(now + std::chrono::hours{1}, sink);
	typed.clear();
}

bool event_loop::may_run_in_place() const noexcept {
	return _shell != nullptr && _widgets != nullptr && !_in_hook && !_exiting && !_stopping
	       && !_editor_console.editing()
	       && (_picking ? _editing_value : _phase == phase::editing);
}

bool event_loop::run_line_hook(line_hook which, std::string_view argument, bool with_argument) {
	runtime::editor_console::widget_call& call = _editor_console.call;
	if (!may_run_in_place() || !_widgets->widget_function(kLineHooks[which], call.function)
	    || call.function.empty())
		return false;
	call.widget.assign(kLineHooks[which]);
	call.argument.assign(argument);
	call.has_argument = with_argument;
	call.stands_for = {};
	call.numeric.reset();
	call.keys.assign(which == hook_line_init ? std::string_view{} : std::string_view{_hook_keys});
	run_in_place(which == hook_line_finish ? in_place::finish : in_place::hook);
	return true;
}

void event_loop::set_stdin_aside() noexcept {
	if (_saved_stdin >= 0)
		return;
	if (_own_input < 0) {
		if (_fds.input != STDIN_FILENO)
			return;
		_own_input = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
		_null_input = move_high(::open("/dev/null", O_RDONLY | O_CLOEXEC));
		if (_own_input < 0)
			return;
		_fds.input = _own_input;
		_terminal.go_through(_own_input);
	}
	if (_null_input < 0)
		return;
	_saved_stdin = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
	if (_saved_stdin < 0)
		return;
	(void)::dup2(_null_input, STDIN_FILENO);
	runtime::g_give_stdin_back_data = this;
	runtime::g_give_stdin_back = +[](void* self) {
		event_loop& me = *static_cast<event_loop*>(self);
		if (!me._in_hook)
			me.give_stdin_back();
	};
}

void event_loop::give_stdin_back() noexcept {
	if (_saved_stdin < 0)
		return;
	(void)::dup2(_saved_stdin, STDIN_FILENO);
	(void)::close(_saved_stdin);
	_saved_stdin = -1;
	runtime::g_give_stdin_back = nullptr;
}

void event_loop::forget_deferred_interrupt() noexcept {
	const auto at = std::find(_deferred_signals.begin(), _deferred_signals.end(), SIGINT);
	if (at != _deferred_signals.end())
		_deferred_signals.erase(at);
}

void event_loop::give_line_up() {
	forget_deferred_interrupt();
	_function_effects.clear();
	_hook_interrupted = true;
	_events.push_back(leshper::signal_event{SIGINT});
}

void event_loop::run_in_place(in_place what) {
	const bool nested = _picking;
	const phase was = _phase;
	// THE SHAPE THE EDITOR WANTS GOES FIRST (#405), so that a hook that sets
	// another one has the last word.
	write_cursor_shape();

	// THE EMITTERS READ WHAT THE HOOK MAY CHANGE, so none of them is in the
	// middle of a walk meanwhile. Who still owed an answer is asked again after.
	supersede_reactors();
	bool parked[std::size(kQuietGroups)];
	for (std::size_t i = 0; i < std::size(kQuietGroups); ++i) {
		const std::uint8_t group = group_index(kQuietGroups[i]);
		parked[i] = _sched.group_parked(group);
		if (!parked[i])
			_sched.park_group(group);
	}
	_phase = phase::executing;

	// A turn taken while the hook runs starts by clearing both.
	tl::vector<leshper::event> held;
	held.swap(_events);

	const line_mark before = mark_of_line();
	const bool completes = what == in_place::completion;
	_in_hook = what != in_place::key && !completes;
	open_line_console();
	_in_hook = true;
	// A trap that waits runs with the function's first command, and the terminal is
	// its input: `vared` cannot run it before. And so it is bash's functions':
	// fzf looks for files itself only when nothing is piped to it.
	if (completes)
		give_stdin_back();
	else if (_shell_knowledge != nullptr && _shell_knowledge->trap_owed(true)) [[unlikely]]
		give_stdin_back();
	else
		set_stdin_aside();
	const auto complaint = runtime::g_before_diagnostic;
	if (completes)
		set_output_aside();
	else
		runtime::g_before_diagnostic = +[](void* self) {
			static_cast<event_loop*>(self)->_editor_console.make_room();
		};
	void* const complaint_of = std::exchange(runtime::g_before_diagnostic_data, this);
	const std::int32_t status = run_the_line(completes ? kCompletion : kWidgetCall, true);
	runtime::g_before_diagnostic = complaint;
	runtime::g_before_diagnostic_data = complaint_of;
	function_answer left = close_line_console(before);
	if (completes) {
		take_output_back();
		// The line is the editor's to change, by the answer.
		left = {};
		_editor_console.call.reads_only = false;
	}

	held.insert(held.end(), std::make_move_iterator(_events.begin()),
	            std::make_move_iterator(_events.end()));
	_events.swap(held);
	_phase = was;
	// `vared` in a hook, or a command that changed the modes behind it.
	if (_options.manage_terminal && !_terminal.raw())
		(void)enter_raw();
	for (std::size_t i = 0; i < std::size(kQuietGroups); ++i)
		if (!parked[i])
			_sched.resume_group(group_index(kQuietGroups[i]));
	_in_hook = false;
	_needs_render = true;
	if (_stopping || _exiting) {
		_exiting = true;
		return;
	}
	if (what == in_place::key)
		settle_change(_state, before.gen);
	if (nested && _pick_interrupted)
		return;

	// CTRL-C WHILE A HOOK RAN cancels the line, as in zsh. The shell has answered
	// the signal for the function; the line's half is `handle`'s.
	// Asked of the shell and not read off the status: a function may return 130.
	if (completes ? status == 128 + SIGINT : _shell->line_given_up()) {
		if (completes || nested)
			forget_deferred_interrupt();
		if (completes)
			return;  // that was all it ended
		if (nested) {
			// The command that waits in `vared` ends as well, with its line.
			_shell->keep_line();
			_pick_interrupted = true;
			(void)::raise(SIGINT);
			return;
		}
		give_line_up();
		if (what == in_place::key)
			take_this_walks_tail(_events);
		return;
	}

	if (!_function_effects.empty()) {
		leshper::effects made;
		made.swap(_function_effects);
		carry_out(made);
	}
	if (left.moved != 0 && !nested)
		notify_reactors(left.moved);
	if (left.written) {
		// HERE AND NOW, and not as an event behind the keys still to be walked:
		// they are typed into the line the hook left.
		turn_result ignored;
		handle(leshper::set_buffer{_state.gen, _function_text, left.cursor}, ignored);
	}
	if (!nested)
		ask_reactors_again();
	if (!left.then.empty() && what != in_place::finish) {
		leshper::set_buffer answer{_state.gen, tl::small_string{_state.buffer.text()},
		                           _state.cursor.byte_offset()};
		answer.then = std::move(left.then);
		_events.push_back(std::move(answer));
	}
	take_typed_by_function(_events);
	// The keys behind this one come after what it asked for.
	if (what == in_place::key && !_events.empty())
		take_this_walks_tail(_events);
}

// ---------------------------------------------------------------------------
// A completion function (#487)
// ---------------------------------------------------------------------------

void event_loop::set_output_aside() noexcept {
	if (_said < 0) {
		std::string_view directory;
		if (_shell_knowledge == nullptr || !_shell_knowledge->variable("TMPDIR", directory)
		    || directory.empty())
			directory = "/tmp";
		tl::small_string name{directory};
		name += "/lesh-said.XXXXXX";
		const int fd = ::mkstemp(name.data());
		if (fd < 0)
			return;
		(void)::unlink(name.c_str());
		(void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
		// Two descriptors, and children of theirs, write at its end.
		(void)::fcntl(fd, F_SETFL, O_RDWR | O_APPEND);
		_said = move_high(fd);
	}
	std::fflush(stdout);
	std::fflush(stderr);
	(void)::ftruncate(_said, 0);
	_saved_stdout = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
	_saved_stderr = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 10);
	if (_saved_stdout >= 0)
		(void)::dup2(_said, STDOUT_FILENO);
	if (_saved_stderr >= 0)
		(void)::dup2(_said, STDERR_FILENO);
	_output_was_stdout = _fds.output == STDOUT_FILENO && _saved_stdout >= 0;
	if (_output_was_stdout)
		_fds.output = _saved_stdout;
}

namespace {

// `said` as text for the screen: no control sequence, no control character but
// a newline and a tab. Empty when nothing of it can be seen.
void append_plain(std::string_view said, tl::small_string& out) {
	bool seen = false;
	for (std::size_t i = 0; i < said.size(); ++i) {
		const auto c = static_cast<unsigned char>(said[i]);
		if (c == 0x1b && i + 1 < said.size()) {
			const char kind = said[++i];
			if (kind == '[')
				while (i + 1 < said.size() && !(said[++i] >= '@' && said[i] <= '~')) {}
			else if (kind == ']')
				while (i + 1 < said.size() && said[++i] != '\a' && said[i] != '\x1b') {}
			continue;
		}
		if (c == '\n')
			out += "\r\n";
		else if (c == '\t' || (c >= 0x20 && c != 0x7f))
			out.push_back(said[i]);
		seen = seen || (c > 0x20 && c != 0x7f);
	}
	if (!seen)
		out.clear();
	else if (!std::string_view{out}.ends_with('\n'))
		out += "\r\n";
}

} // namespace

void event_loop::take_output_back() {
	if (_said < 0)
		return;
	std::fflush(stdout);
	std::fflush(stderr);
	if (_output_was_stdout)
		_fds.output = STDOUT_FILENO;
	for (const auto& [saved, fd] : {std::pair{&_saved_stdout, STDOUT_FILENO}, {&_saved_stderr, STDERR_FILENO}})
		if (*saved >= 0) {
			(void)::dup2(*saved, fd);
			(void)::close(std::exchange(*saved, -1));
		}
	tl::small_string shown;
	if (const ::off_t length = ::lseek(_said, 0, SEEK_END); length > 0) {
		tl::vector<char> bytes;
		bytes.resize(static_cast<std::size_t>(std::min<::off_t>(length, 64 * 1024)));
		const ::ssize_t got = ::pread(_said, bytes.data(), bytes.size(), 0);
		if (got > 0)
			append_plain({bytes.data(), static_cast<std::size_t>(got)}, shown);
	}
	if (!shown.empty() && _fds.output >= 0) {
		erase_frame();
		write_all(_fds.output, shown);
		return;
	}
	// A program that draws on the terminal itself, as fzf does, leaves the cursor
	// where it was and not always what stood below. The frame is drawn anew, over
	// what the next one erases first: nothing flickers.
	settle_save_under();
	append_frame_erase(_integration_owed);
	_have_previous = false;
}

void event_loop::run_completion_function(const leshper::completion_wait& wait) {
	_completion_due.reset();
	if (may_run_in_place()) {
		_editor_console.call = {};
		_editor_console.call.widget.assign("complete-word");
		_editor_console.call.reads_only = true;
		run_in_place(in_place::completion);
	}
	// The action again, now that there is an answer - and with none, the other
	// sources'. In front of the keys typed behind the Tab. A turn has to come
	// even when the function left the shell: it is the one that ends the loop.
	take_this_walks_tail(_typeahead);
	_typeahead.insert(_typeahead.begin(),
	                  leshper::timer_fired{leshper::k_completion_waited, wait.action});
}

event_loop::line_mark event_loop::mark_of_line() const noexcept {
	return {_state.gen, _state.cursor, _state.selection_anchor(), _state.selection_active(),
	        _state.walk.active ? _state.walk.index : 0};
}

void event_loop::run_hooks_after(const leshper::event& incoming, std::string_view keymap_before,
                                 std::size_t entry_before) {
	if (_picking ? !_editing_value || _reading_command : _phase != phase::editing)
		return;
	// $KEYS is what was pressed last.
	if (const auto* const key = std::get_if<leshper::key_event>(&incoming)) {
		_hook_keys.clear();
		append_key(*key, _hook_keys);
	}
	if (_state.walk.active ? _state.walk.index != entry_before : entry_before != 0)
		if (has_line_hook(hook_history_line_set))
			(void)run_line_hook(hook_history_line_set, {}, false);
	if (has_line_hook(hook_keymap_select) && zsh_keymap() != keymap_before)
		(void)run_line_hook(hook_keymap_select, keymap_before, true);
	// A key that waited for another one, and none came, is run by the clock.
	const auto* const timer = std::get_if<leshper::timer_fired>(&incoming);
	_redraw_hook_owed = _redraw_hook_owed || std::holds_alternative<leshper::key_event>(incoming)
	                    || std::holds_alternative<leshper::paste_event>(incoming)
	                    || (timer != nullptr && timer->id == leshper::k_keys_waited);
}

void event_loop::run_redraw_hook() {
	_redraw_hook_owed = false;
	if (has_line_hook(hook_line_pre_redraw))
		(void)run_line_hook(hook_line_pre_redraw, kLineHooks[hook_line_pre_redraw], true);
}

bool event_loop::run_finish_hooks() {
	if (_redraw_hook_owed)
		run_redraw_hook();
	if (has_line_hook(hook_line_finish) && !_hook_interrupted)
		(void)run_line_hook(hook_line_finish, {}, false);
	return !_hook_interrupted && !_exiting;
}

// ---------------------------------------------------------------------------
// `vared`
// ---------------------------------------------------------------------------

runtime::editor_console::edited event_loop::line_console::edit_value(
	tl::small_string& text, std::string_view prompt, std::string_view right_prompt,
	std::string_view keymap, bool eof_ends) {
	return _loop.edit_value(text, prompt, right_prompt, keymap, eof_ends);
}

runtime::editor_console::edited event_loop::edit_value(tl::small_string& text,
                                                       std::string_view prompt,
                                                       std::string_view right_prompt,
                                                       std::string_view keymap, bool eof_ends) {
	using edited = runtime::editor_console::edited;
	if (!may_read_nested())
		return edited::unavailable;

	// `pick`'s way in and out: a command's own read, with the editor's state put
	// back whole when it is over.
	const shell_executing_flag::pause reading{*_executing};
	std::fflush(stdout);
	open_nested_read();
	leshper::state saved = _state;
	_state.marks.clear();
	_state.proposals.clear();
	leshper::close_completion(_state);
	apply_edit(_state, leshper::position{}, _state.buffer.end_position(), text);
	_state.cursor = _state.buffer.end_position();
	_state.set_selection(leshper::position{}, false);
	_state.undo.reset();
	_state.walk.end();
	_state.keymaps.clear_hold();
	if (!keymap.empty())
		_state.keymaps.set_mode(keymap);
	else
		_state.keymaps.set_mode(_options.line_mode.empty() ? keymap_registry::emacs
		                                                   : std::string_view{_options.line_mode});
	refresh_size_from_terminal();

	tl::small_string saved_prompt = std::move(_options.prompt);
	tl::small_string saved_right = std::move(_options.right_prompt);
	tl::small_string saved_continuation = std::move(_options.continuation);
	tl::small_string saved_message = std::move(_message);
	_options.prompt.assign(prompt);
	_options.right_prompt.assign(right_prompt);
	_options.continuation.clear();
	const std::uint8_t hidden = std::exchange(_right_hidden, std::uint8_t{2});
	_message.clear();
	take_walk_tail(_typeahead);
	erase_frame();

	_value_end = value_end::open;
	_value_eof_ends = eof_ends;
	_editing_value = true;
	const bool line_waits = std::exchange(_init_hook_owed, !_editor_console.editing());
	_editor_console.commands_stay = true;
	turn_nested();
	_editor_console.commands_stay = false;
	// The command goes on, unless `vared` ran in a hook.
	if (!_in_hook)
		give_stdin_back();
	_init_hook_owed = line_waits;
	_redraw_hook_owed = false;
	_hook_interrupted = false;
	_editing_value = false;
	edited ended = _stopping ? edited::left
	               : _pick_interrupted || _exiting || _poll_failed ? edited::interrupted
	               : _value_end == value_end::ended              ? edited::ended
	                                                             : edited::accepted;
	if (ended == edited::accepted)
		text.assign(_state.buffer.text());
	// The line stays on the screen, as an accepted one does.
	if (_have_previous && _fds.output >= 0) {
		_last_frame = true;
		render();
		_last_frame = false;
		write_all(_fds.output, "\r\n");
	}
	_have_previous = false;

	_options.prompt = std::move(saved_prompt);
	_options.right_prompt = std::move(saved_right);
	_right_hidden = hidden;
	_options.continuation = std::move(saved_continuation);
	_message = std::move(saved_message);
	_state = std::move(saved);
	close_nested_read();
	return ended;
}

} // namespace lesh::ui
