// What a widget's function sees and may ask for (#488): the parameters zsh
// makes for the call, `zle WIDGET args` with a widget of the user's or lesh's
// own, `zle -R -M -U -K -I`, and `vared`. `zle -N` and its like, which work
// outside a widget too, are builtin_bindkey.cpp's.

#include "leshtl/decimal.h"
#include "leshtl/inline_vector.h"
#include "leshtl/small_string.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/prompt_escapes.h"
#include "runtime/shell_state.h"
#include "runtime/zle.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr std::string_view kZle{"zle"};
constexpr std::string_view kKeymapHook{"zle-keymap-select"};
constexpr std::string_view kHistoryHook{"zle-history-line-set"};

[[nodiscard]] bool parse_count(std::string_view text, std::uint32_t& out) noexcept {
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
	return error == std::errc{} && end == text.data() + text.size();
}

} // namespace

widget_scope::widget_scope(shell_state& state, editor_console& editor,
                           const editor_console::widget_call& call)
	: _state(state), _editor(editor), _call(call), _outer(editor.scope) {
	if (_outer != nullptr)
		_outer->take();
	_editor.scope = this;
	_state.enter_code_scope();
	// Here only: `show` runs inside the functions too, and what it made local
	// there would be gone when they return.
	for (const std::string_view name :
	     {"WIDGET", "WIDGETFUNC", "KEYS", "CONTEXT", "PREBUFFER", "PREDISPLAY", "ZLE_STATE",
	      "KEYS_QUEUED_COUNT", "region_highlight", "KEYMAP", "MARK", "REGION_ACTIVE",
	      "CUTBUFFER", "POSTDISPLAY", "PENDING", "HISTNO", "LASTWIDGET", "BUFFERLINES"})
		(void)_state.make_local(name);
	set("WIDGET", call.widget);
	set("WIDGETFUNC", call.function);
	set("KEYS", call.keys);
	set("CONTEXT", "start");
	set("PREBUFFER", "");
	set("PREDISPLAY", "");
	set("ZLE_STATE", "globalhistory insert");
	set("KEYS_QUEUED_COUNT", "0");
	if (call.numeric.has_value()) {
		(void)_state.make_local("NUMERIC");
		set("NUMERIC", *call.numeric);
	}
	// Its entries are taken and drawn by nobody: lesh colours the line itself.
	(void)_state.set_array("region_highlight", {});
	show();
}

widget_scope::~widget_scope() {
	take();
	(void)_state.leave_function_scope();
	_editor.scope = _outer;
	if (_outer != nullptr)
		_outer->show();
}

void widget_scope::set(std::string_view name, std::string_view value) {
	(void)_state.set(name, value);
}

void widget_scope::set(std::string_view name, std::size_t value) {
	set(name, tl::decimal{value}.view());
}

void widget_scope::take() {
	std::string_view text;
	std::uint32_t mark = static_cast<std::uint32_t>(_mark);
	if (_state.lookup("MARK", text))
		(void)parse_count(text, mark);
	const bool region = _state.lookup("REGION_ACTIVE", text) ? !text.empty() && text != "0" : _region;
	if (mark != _mark || region != _region) {
		_editor.set_region(mark, region);
		_mark = mark;
		_region = region;
	}
	if (_state.lookup("CUTBUFFER", text) && text != _cut.view()) {
		_cut.assign(text);
		_editor.set_cut(_cut);
	}
}

void widget_scope::count_pending() { set("PENDING", _editor.facts().pending); }

void widget_scope::show() {
	const editor_console::widget_facts now = _editor.facts();
	_mark = now.mark;
	_region = now.region_active;
	_cut.assign(now.cut);
	set("KEYMAP", now.keymap);
	set("MARK", now.mark);
	_editor.region_of_lines = _editor.region_of_lines && _region;
	set("REGION_ACTIVE", !_region ? "0" : _editor.region_of_lines ? "2" : "1");
	set("CUTBUFFER", now.cut);
	set("POSTDISPLAY", now.suggestion);
	set("PENDING", now.pending);
	const std::uint64_t event = _state.history_event() + 1;
	set("HISTNO", static_cast<std::size_t>(event > now.history_back ? event - now.history_back : 0));
	set("LASTWIDGET", _editor.last_widget);
	std::string_view text;
	std::size_t lines = 1;
	if (_editor.read(editor_console::variable::buffer, text))
		for (const char c : text)
			lines += c == '\n';
	set("BUFFERLINES", lines);
}

namespace {

// The function of the widget NAME, run with ARGS. Its status.
int run_function(shell_state& state, std::string_view function,
                 std::span<const std::string_view> args) {
	if (!state.has_function(function)) {
		report_zsh(kZle, "No such shell function `%.*s'", static_cast<int>(function.size()),
		           function.data());
		return 1;
	}
	int status = 0;
	(void)state.call_function(function, args, status);
	return status;
}

// `zle-keymap-select`, at once, when the keymap is not `was` any more.
void tell_of_keymap(shell_state& state, binding_console* console, editor_console& editor,
                    std::string_view was) {
	tl::small_string function;
	if (console == nullptr || editor.facts().keymap == was ||
	    !console->widget_function(kKeymapHook, function) || function.empty() ||
	    !state.has_function(function))
		return;
	const tl::small_string old{was};
	const std::string_view args[] = {old};
	(void)run_function(state, function, args);
}

// `zle-history-line-set`, at once, when the line is another entry now.
void tell_of_entry(shell_state& state, binding_console* console, editor_console& editor,
                   std::size_t was) {
	tl::small_string function;
	if (console != nullptr && editor.facts().history_back != was &&
	    console->widget_function(kHistoryHook, function) && !function.empty() &&
	    state.has_function(function))
		(void)run_function(state, function, {});
}

struct call_options {
	std::optional<std::uint32_t> numeric;
	bool no_numeric = false;  // -N
	bool own_name = false;    // -w: $WIDGET is the called one
	bool not_last = false;    // -f nolast
};

int run_action(shell_state& state, binding_console* console, editor_console& editor,
               std::string_view action, const call_options& how) {
	// A script asks for the motion, not for the suggestion a key of lesh's takes
	// first.
	constexpr std::string_view kOrSuggestion{"accept_suggestion_or_"};
	if (action.starts_with(kOrSuggestion)) {
		action.remove_prefix(kOrSuggestion.size());
		if (action == "word_start_next")
			action = "vi_word_next";
		else if (action == "word_end_next")
			action = "vi_word_end";
	}
	std::optional<std::uint32_t> numeric = how.numeric;
	std::string_view text;
	std::uint32_t n = 0;
	if (!numeric.has_value() && !how.no_numeric && editor.scope != nullptr &&
	    state.lookup("NUMERIC", text) && parse_count(text, n))
		numeric = n;
	widget_scope* const scope = editor.scope;
	if (scope != nullptr)
		scope->take();
	const tl::small_string was{editor.facts().keymap};
	const std::size_t entry = editor.facts().history_back;
	const bool ran = editor.run_action(action, numeric) == editor_console::outcome::ok;
	if (scope != nullptr)
		scope->show();
	tell_of_keymap(state, console, editor, was);
	tell_of_entry(state, console, editor, entry);
	return ran ? 0 : 1;
}

// zsh's three url functions (#418) are lesh's own code behind `self-insert`
// and `bracketed-paste`, not functions to call.
[[nodiscard]] bool is_magic(std::string_view function) noexcept {
	return function == "url-quote-magic" || function == "bracketed-paste-magic" ||
	       function == "bracketed-paste-url-magic";
}

// zsh's region widgets that lesh has no action for. The region is from the mark
// to the cursor, the character there included in vi's command mode.
[[nodiscard]] bool call_region_widget(editor_console& editor, std::string_view name,
                                      std::span<const std::string_view> args) {
	const bool kill = name == "kill-region";
	const bool copy = name == "copy-region-as-kill";
	const bool swap = name == "exchange-point-and-mark";
	const bool off = name == "deactivate-region";
	const bool set = name == "set-mark-command";
	const bool lines = name == "visual-line-mode";
	if (!kill && !copy && !swap && !off && !set && !lines)
		return false;
	if (editor.scope != nullptr)
		editor.scope->take();
	const editor_console::widget_facts now = editor.facts();
	std::string_view digits;
	std::uint32_t cursor = 0;
	if (editor.read(editor_console::variable::cursor, digits))
		(void)parse_count(digits, cursor);
	std::string_view text;
	(void)editor.read(editor_console::variable::buffer, text);
	const std::size_t mark = now.mark;
	if (off) {
		editor.set_region(mark, false);
	} else if (lines) {
		const bool was = editor.region_of_lines;
		editor.region_of_lines = !was;
		editor.set_region(now.region_active ? mark : cursor, !was);
	} else if (set) {
		editor.set_region(cursor, true);
	} else if (swap) {
		(void)editor.write(editor_console::variable::cursor, tl::decimal{mark});
		editor.set_region(cursor, true);
	} else if (copy && !args.empty()) {
		editor.set_cut(args[0]);
	} else {
		const std::size_t first = std::min<std::size_t>(mark, cursor);
		const std::size_t last = std::max<std::size_t>(mark, cursor) + (now.keymap == "vicmd" ? 1 : 0);
		const std::size_t from = grapheme::advance_characters(text, 0, first);
		const std::size_t to = grapheme::advance_characters(text, from, last - first);
		const tl::small_string cut{text.substr(from, to - from)};
		if (kill) {
			tl::small_string rest{text.substr(0, from)};
			rest.append(text.substr(to));
			(void)editor.write(editor_console::variable::buffer, rest);
			(void)editor.write(editor_console::variable::cursor, tl::decimal{first});
			editor.set_region(first, false);
		}
		editor.set_cut(cut);
	}
	if (editor.scope != nullptr)
		editor.scope->show();
	return true;
}

// `zle WIDGET [-n NUM] [-Nw] [-K KEYMAP] [-f nolast] [--] [ARG...]`.
int call_widget(shell_state& state, binding_console* console, editor_console& editor, char** at) {
	std::string_view name{*at++};
	call_options how;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		const std::string_view word{*at};
		if (word == "--") {
			++at;
			break;
		}
		for (std::size_t i = 1; i < word.size(); ++i) {
			const char letter = word[i];
			if (letter == 'N') {
				how.no_numeric = true;
				continue;
			}
			if (letter == 'w') {
				how.own_name = true;
				continue;
			}
			if (letter != 'n' && letter != 'K' && letter != 'f') {
				report_zsh(kZle, "unknown option: %s", *at);
				return 1;
			}
			// Its value: the rest of the word, or the next one.
			std::string_view value = word.substr(i + 1);
			if (value.empty()) {
				if (at[1] == nullptr) {
					report_zsh(kZle, letter == 'n'   ? "number expected after -n"
					                 : letter == 'K' ? "keymap expected after -K"
					                                 : "flag expected after -f");
					return 1;
				}
				value = *++at;
			}
			std::uint32_t n = 0;
			if (letter == 'n') {
				if (!parse_count(value, n)) {
					report_zsh(kZle, "number expected after -n");
					return 1;
				}
				how.numeric = n;
			} else if (letter == 'f') {
				how.not_last = how.not_last || value == "nolast";
			}
			break;
		}
	}
	tl::inline_vector<std::string_view, 8> args;
	for (; *at != nullptr; ++at)
		args.push_back(*at);

	tl::small_string function;
	bool plain = name.starts_with('.');
	tl::small_string real_name;
	if (!plain && console != nullptr && console->widget_function(name, function)) {
		if (const std::string_view action = console->widget_alias(name); action.starts_with('.')) {
			real_name.assign(action);
			name = real_name;
			plain = true;
		} else if (!action.empty()) {
			return run_action(state, console, editor, action, how);
		} else if (is_magic(function)) {
			name = function == "url-quote-magic" ? "self-insert" : "bracketed-paste";
		} else if (!function.empty()) {
			int status = 0;
			const std::span<const std::string_view> words{args.data(), args.size()};
			// `-N` takes away a count, and one is what is left.
			if (how.no_numeric && editor.scope != nullptr && editor.scope->call().numeric.has_value())
				how.numeric = 1;
			if (editor.scope == nullptr || how.own_name || how.numeric.has_value()) {
				editor_console::widget_call call;
				if (editor.scope != nullptr)
					call = editor.scope->call();
				if (how.own_name || call.widget.empty()) {
					call.widget.assign(name);
					call.function = function;
				}
				if (how.numeric.has_value())
					call.numeric = how.numeric;
				const widget_scope scope{state, editor, call};
				status = run_function(state, function, words);
			} else {
				status = run_function(state, function, words);
			}
			if (!how.not_last) {
				editor.last_widget.assign(name);
				if (editor.scope != nullptr) {
					editor.scope->take();
					editor.scope->show();
				}
			}
			return status;
		}
	}
	const std::string_view bare = plain ? name.substr(1) : name;
	if (call_region_widget(editor, bare, {args.data(), args.size()}))
		return 0;
	if (bare == "reset-prompt") {
		editor.reset_prompt();
		return 0;
	}
	if (bare == "redisplay") {
		editor.redisplay();
		return 0;
	}
	if (bare == "bracketed-paste") {
		// With a name, the text goes there and not into the line.
		if (args.empty())
			return run_action(state, console, editor, "bracketed_paste", how);
		if (!state.set(args[0], editor.paste())) {
			shell_state::report_readonly(kZle, args[0]);
			return 1;
		}
		return 0;
	}
	const zle::widget_answer answer = zle::widget(name, zle::family::line);
	if (answer.what == zle::widget_answer::kind::mapped && !answer.action.empty())
		// `.self-insert` quotes nothing, whatever `self-insert` is (#418).
		return run_action(state, console, editor,
		                  plain && answer.action == "self_insert" ? ".self_insert" : answer.action, how);
	if (answer.what == zle::widget_answer::kind::unbind)
		return 1;
	if (answer.what == zle::widget_answer::kind::unmapped) {
		report("zle: %.*s: no lesh equivalent for this widget", static_cast<int>(name.size()),
		       name.data());
		return 1;
	}
	// An action by lesh's name for it.
	if (console != nullptr && !plain) {
		tl::vector<tl::small_string> actions;
		console->action_names(actions);
		for (const tl::small_string& one : actions)
			if (one == name)
				return run_action(state, console, editor, name, how);
	}
	report_zsh(kZle, "No such widget `%.*s'", static_cast<int>(name.size()), name.data());
	return 1;
}

} // namespace

builtin_result zle_in_widget(shell_state& state, char** at) {
	const std::string_view first = *at != nullptr ? std::string_view{*at} : std::string_view{};
	editor_console* const editor = state.editor();
	const bool words = first == "-M" || first == "-U" || first == "-K";
	if (editor == nullptr || !editor->editing()) {
		if (words)
			report_zsh(kZle, "can only be called from widget function");
		// Alone it is a question: whether the line editor is on. -R and -I ask
		// it too.
		else if (!first.empty() && !first.starts_with('-'))
			report("zle: widgets can only be called when ZLE is active");
		return {1};
	}
	if (first.empty())
		return {0};
	if (first == "-I") {
		editor->make_room();
		return {0};
	}
	if (first == "-R") {
		char** word = at + 1;
		if (*word != nullptr && std::string_view{*word} == "-c") {
			editor->show_message({});
			++word;
		}
		// The line of text, then the list.
		tl::small_string text;
		for (std::size_t i = 0; word[i] != nullptr; ++i)
			text.append(i == 0 ? "" : i == 1 ? "\n" : "  ").append(word[i]);
		editor->redisplay(text);
		return {0};
	}
	if (words) {
		if (at[1] != nullptr && ends_options(state, at[1]))
			++at;
		if (at[1] == nullptr) {
			report_zsh(kZle, "not enough arguments for %.*s", static_cast<int>(first.size()),
			           first.data());
			return {1};
		}
		if (first == "-M") {
			editor->show_message(at[1]);
			return {0};
		}
		if (first == "-U") {
			editor->type(at[1]);
			return {0};
		}
		if (editor->scope != nullptr)
			editor->scope->take();
		const tl::small_string was{editor->facts().keymap};
		if (!editor->use_keymap(at[1]))
			return {1};
		if (editor->scope != nullptr)
			editor->scope->show();
		tell_of_keymap(state, state.console(), *editor, was);
		return {0};
	}
	if (first.starts_with('-')) {
		report_zsh(kZle, "bad option: %s", *at);
		return {1};
	}
	return {call_widget(state, state.console(), *editor, at)};
}

namespace {

constexpr std::string_view kVared{"vared"};

struct vared_options {
	bool create = false;       // -c
	bool array = false;        // -a
	bool hash = false;         // -A
	bool eof_ends = false;     // -e
	const char* prompt = "";   // -p
	const char* right = "";    // -r
	const char* keymap = "";   // -M
};

[[nodiscard]] bool separates(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }

// One element behind the others: a separator or a backslash in it gets a
// backslash.
void add_element(std::string_view element, tl::small_string& out) {
	if (!out.empty())
		out.push_back(' ');
	for (const char c : element) {
		if (separates(c) || c == '\\')
			out.push_back('\\');
		out.push_back(c);
	}
}

// The edited line as an Array again.
void split_elements(std::string_view text, tl::vector<tl::small_string>& out) {
	bool open = false;
	for (std::size_t i = 0; i < text.size(); ++i) {
		if (separates(text[i])) {
			open = false;
			continue;
		}
		if (!open)
			out.emplace_back();
		open = true;
		if (text[i] == '\\' && i + 1 < text.size() && (separates(text[i + 1]) || text[i + 1] == '\\'))
			++i;
		out.back().push_back(text[i]);
	}
}

// The words of `vared`, up to its name. False when it was refused, and said.
[[nodiscard]] bool parse_vared(const shell_state& state, char**& at, vared_options& o) {
	for (; is_option_word(state, *at); ++at) {
		if (ends_options(state, *at)) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			switch (*c) {
			case 'a': o.array = true; continue;
			case 'A': o.hash = true; continue;
			case 'c': o.create = true; continue;
			case 'e': o.eof_ends = true; continue;
			case 'g':
			case 'h': continue;
			default: break;
			}
			const char** value = nullptr;
			const char* ignored = nullptr;
			if (*c == 'p')
				value = &o.prompt;
			else if (*c == 'r')
				value = &o.right;
			else if (*c == 'M')
				value = &o.keymap;
			else if (*c == 'm' || *c == 'i' || *c == 'f' || *c == 't')
				value = &ignored;
			if (value == nullptr) {
				report_zsh(kVared, "bad option: -%c", *c);
				return false;
			}
			*value = c[1] != '\0' ? c + 1 : *++at;
			if (*value == nullptr) {
				report_zsh(kVared, "argument expected: -%c", *c);
				return false;
			}
			break;
		}
	}
	return true;
}

} // namespace

// The editor reads fd 0, which in the last stage of a pipeline is the pipe: the
// terminal is there while a value is edited (#523).
class keys_on_stdin {
public:
	explicit keys_on_stdin(const shell_state& state) noexcept {
		if (g_stage_watch == 0 || state.tty_fd() < 0 || ::isatty(STDIN_FILENO) != 0) [[likely]]
			return;
		_pipe = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
		if (_pipe >= 0)
			(void)::dup2(state.tty_fd(), STDIN_FILENO);
	}
	~keys_on_stdin() {
		if (_pipe < 0)
			return;
		(void)::dup2(_pipe, STDIN_FILENO);
		::close(_pipe);
	}
	keys_on_stdin(const keys_on_stdin&) = delete;
	keys_on_stdin& operator=(const keys_on_stdin&) = delete;

private:
	int _pipe = -1;
};

// `vared NAME`: a parameter's value edited as a line.
builtin_result builtin_vared(shell_state& state, char** argv) {
	vared_options o;
	char** at = argv + 1;
	if (!parse_vared(state, at, o))
		return {1};
	if (at[0] == nullptr || at[1] != nullptr) {
		report_zsh(kVared, at[0] == nullptr ? "not enough arguments" : "too many arguments");
		return {1};
	}
	const std::string_view name{*at};
	const std::string_view bare = name.substr(0, name.find('['));
	const bool element = bare.size() != name.size();
	if (!shell_name::is(bare) || (element && !name.ends_with(']'))) {
		report_zsh(kVared, "invalid parameter name: %s", *at);
		return {1};
	}

	const stage_terminal terminal{state, state.tty_fd()};
	parameter_value now;
	const bool there = state.lookup_value(bare, now);
	if (!there && !o.create && !element) {
		report_zsh(kVared, "no such variable: %s", *at);
		return {1};
	}
	tl::small_string text;
	enum class shape : std::uint8_t { scalar, array, hash } into = shape::scalar;
	if (element) {
		// The parameter's own subscript rules, both ways, through its own syntax.
		state.enter_code_scope();
		(void)state.make_local("REPLY");
		tl::small_string code{"REPLY=\"${"};
		code.append(name).append("}\"");
		const bool stays = state.run_in_builtin(code);
		std::string_view value;
		if (state.lookup("REPLY", value))
			text.assign(value);
		(void)state.leave_function_scope();
		if (!stays)
			return {1};
	} else if (there && !(o.create && ((o.array && !now.is_array) || (o.hash && !now.is_hash())))) {
		into = !now.is_array ? shape::scalar : now.is_hash() ? shape::hash : shape::array;
		if (!now.is_array)
			text.assign(now.scalar);
		array_view keys;
		if (into == shape::hash)
			(void)state.lookup_keys(bare, now.elements, keys);
		for (std::uint32_t i = 0; now.is_array && i < now.elements.count; ++i) {
			if (i < keys.count)
				add_element(keys[i], text);
			add_element(now.elements[i], text);
		}
	} else {
		into = o.hash ? shape::hash : o.array ? shape::array : shape::scalar;
	}

	editor_console* const editor = state.editor();
	editor_console::edited ended = editor_console::edited::unavailable;
	if (editor != nullptr) {
		tl::string left;
		tl::string right;
		expand_prompt(state, o.prompt, prompt_expansion::full, left);
		expand_prompt(state, o.right, prompt_expansion::full, right);
		std::string_view keymap = zle::lesh_keymap_name(o.keymap);
		if (keymap.empty() && std::string_view{o.keymap} != "main")
			keymap = o.keymap;
		if (binding_console* const maps = state.console();
		    !keymap.empty() && (maps == nullptr || !maps->has_keymap(keymap))) {
			report_zsh(kVared, "no such keymap `%s'", o.keymap);
			return {1};
		}
		const keys_on_stdin keys{state};
		ended = editor->edit_value(text, left, right, keymap, o.eof_ends);
	}
	if (ended == editor_console::edited::unavailable) {
		report_zsh(kVared, "no line editor on this terminal");
		return {1};
	}
	if (ended != editor_console::edited::accepted)
		return {ended == editor_console::edited::left ? state.last_status() : 1};

	if (element) {
		state.enter_code_scope();
		(void)state.make_local("REPLY");
		(void)state.set("REPLY", text);
		tl::small_string code{name};
		code.append("=$REPLY");
		int status = 0;
		const bool stays = state.run_in_builtin(code, &status);
		(void)state.leave_function_scope();
		return {stays ? status : 1};
	}
	bool kept = false;
	if (into == shape::scalar) {
		kept = state.set(bare, text);
	} else {
		tl::vector<tl::small_string> words;
		split_elements(text, words);
		if (into == shape::array) {
			tl::vector<std::string_view> views;
			for (const tl::small_string& one : words)
				views.push_back(one);
			kept = state.set_array(bare, {views.data(), views.size()});
		} else if (words.size() % 2 != 0) {
			report_zsh(kVared, "bad set of key/value pairs for associative array");
			return {1};
		} else {
			kept = state.make_hash(bare);
			for (std::size_t i = 0; kept && i < words.size(); i += 2)
				kept = state.set_key(bare, words[i], words[i + 1], false);
		}
	}
	if (!kept) {
		shell_state::report_readonly(kVared, bare);
		return {1};
	}
	return {0};
}

} // namespace lesh::runtime
