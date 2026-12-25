// bash's `bind` (#469): readline's key strings, function names and variables,
// over lesh's keymaps.
//
// Like `bindkey` it reaches the editor through `binding_console` alone, and
// translates as it binds: a key string into bytes, a function name into a lesh
// action. The listings read the keymap back, so they show what lesh's keys do.
// A function lesh has no action for is accepted, as bash accepts even a name
// readline does not have, and the key keeps what it had.
//
// lesh's own `bind KEYS ACTION` goes on working in the bash preset: the two
// ways of writing it have no command line in common that both could mean
// (is_lesh_bind).

#include "runtime/bash_tables.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <sys/stat.h>
#include <utility>

namespace lesh::runtime {

namespace {

// The line editor functions `bind` knows by name, in the order it lists them.
constexpr std::string_view kFunctions[] = {
	"abort", "accept-line", "alias-expand-line", "arrow-key-prefix", "backward-byte",
	"backward-char", "backward-delete-char", "backward-kill-line", "backward-kill-word",
	"backward-word", "bash-vi-complete", "beginning-of-history", "beginning-of-line",
	"bracketed-paste-begin", "call-last-kbd-macro", "capitalize-word", "character-search",
	"character-search-backward", "clear-display", "clear-screen", "complete", "complete-command",
	"complete-filename", "complete-hostname", "complete-into-braces", "complete-username",
	"complete-variable", "copy-backward-word", "copy-forward-word", "copy-region-as-kill",
	"dabbrev-expand", "delete-char", "delete-char-or-list", "delete-horizontal-space",
	"digit-argument", "display-shell-version", "do-lowercase-version", "downcase-word",
	"dump-functions", "dump-macros", "dump-variables", "dynamic-complete-history",
	"edit-and-execute-command", "emacs-editing-mode", "end-kbd-macro", "end-of-history",
	"end-of-line", "exchange-point-and-mark", "execute-named-command", "export-completions",
	"fetch-history", "forward-backward-delete-char", "forward-byte", "forward-char",
	"forward-search-history", "forward-word", "glob-complete-word", "glob-expand-word",
	"glob-list-expansions", "history-and-alias-expand-line", "history-expand-line",
	"history-search-backward", "history-search-forward", "history-substring-search-backward",
	"history-substring-search-forward", "insert-comment", "insert-completions",
	"insert-last-argument", "kill-line", "kill-region", "kill-whole-line", "kill-word",
	"magic-space", "menu-complete", "menu-complete-backward", "next-history", "next-screen-line",
	"non-incremental-forward-search-history", "non-incremental-forward-search-history-again",
	"non-incremental-reverse-search-history", "non-incremental-reverse-search-history-again",
	"old-menu-complete", "operate-and-get-next", "overwrite-mode", "possible-command-completions",
	"possible-completions", "possible-filename-completions", "possible-hostname-completions",
	"possible-username-completions", "possible-variable-completions", "previous-history",
	"previous-screen-line", "print-last-kbd-macro", "quoted-insert", "re-read-init-file",
	"redraw-current-line", "reverse-search-history", "revert-line", "self-insert", "set-mark",
	"shell-backward-kill-word", "shell-backward-word", "shell-expand-line", "shell-forward-word",
	"shell-kill-word", "shell-transpose-words", "skip-csi-sequence", "spell-correct-word",
	"start-kbd-macro", "tab-insert", "tilde-expand", "transpose-chars", "transpose-words",
	"tty-status", "undo", "universal-argument", "unix-filename-rubout", "unix-line-discard",
	"unix-word-rubout", "upcase-word", "vi-append-eol", "vi-append-mode", "vi-arg-digit",
	"vi-bWord", "vi-back-to-indent", "vi-backward-bigword", "vi-backward-word", "vi-bword",
	"vi-change-case", "vi-change-char", "vi-change-to", "vi-char-search", "vi-column",
	"vi-complete", "vi-delete", "vi-delete-to", "vi-eWord", "vi-edit-and-execute-command",
	"vi-editing-mode", "vi-end-bigword", "vi-end-word", "vi-eof-maybe", "vi-eword", "vi-fWord",
	"vi-fetch-history", "vi-first-print", "vi-forward-bigword", "vi-forward-word", "vi-fword",
	"vi-goto-mark", "vi-insert-beg", "vi-insertion-mode", "vi-match", "vi-movement-mode",
	"vi-next-word", "vi-overstrike", "vi-overstrike-delete", "vi-prev-word", "vi-put", "vi-redo",
	"vi-replace", "vi-rubout", "vi-search", "vi-search-again", "vi-set-mark", "vi-subst",
	"vi-tilde-expand", "vi-undo", "vi-unix-word-rubout", "vi-yank-arg", "vi-yank-pop",
	"vi-yank-to", "yank", "yank-last-arg", "yank-nth-arg", "yank-pop",
};

// The lesh action each function is, for the ones it has. The first row of an
// action names it in a listing; a row whose function is another's again only
// says that lesh's own keys of that action are listed under it.
struct function_action {
	std::string_view function;
	std::string_view action;
};
constexpr function_action kActions[] = {
	{"abort", "cancel_line"},
	{"accept-line", "accept_line"},
	{"backward-char", "backward_char"},
	{"backward-byte", "backward_char"},
	{"backward-delete-char", "delete_backward_char"},
	{"unix-word-rubout", "delete_backward_word"},
	{"backward-kill-word", "delete_backward_word"},
	{"shell-backward-kill-word", "delete_backward_word"},
	{"unix-line-discard", "unix_line_discard"},
	{"backward-kill-line", "unix_line_discard"},
	{"backward-word", "backward_word"},
	{"shell-backward-word", "backward_word"},
	{"beginning-of-line", "beginning_of_line"},
	{"capitalize-word", "capitalize_word"},
	{"clear-screen", "clear_screen"},
	{"clear-display", "clear_screen"},
	{"complete", "complete_word"},
	{"menu-complete", "complete_word"},
	{"menu-complete-backward", "reverse_menu_complete"},
	{"delete-char", "delete_char"},
	{"delete-char-or-list", "delete_char_or_list"},
	{"downcase-word", "down_case_word"},
	{"edit-and-execute-command", "edit_command_line"},
	{"vi-edit-and-execute-command", "edit_command_line"},
	{"end-of-line", "accept_suggestion_or_end_of_line"},
	{"end-of-line", "end_of_line"},
	{"forward-char", "accept_suggestion_or_forward_char"},
	{"forward-char", "forward_char"},
	{"forward-byte", "accept_suggestion_or_forward_char"},
	{"forward-word", "accept_suggestion_or_forward_word"},
	{"forward-word", "forward_word"},
	{"shell-forward-word", "accept_suggestion_or_forward_word"},
	{"reverse-search-history", "history_search"},
	{"forward-search-history", "history_search"},
	{"history-search-backward", "history_beginning_search_backward"},
	{"history-search-forward", "history_beginning_search_forward"},
	{"kill-line", "kill_line"},
	{"kill-whole-line", "kill_whole_line"},
	{"kill-word", "kill_word"},
	{"shell-kill-word", "kill_word"},
	{"next-history", "next_history"},
	{"next-history", "down_line_or_history"},
	{"next-history", "down_line_or_search"},
	{"next-screen-line", "down_line"},
	{"previous-history", "previous_history"},
	{"previous-history", "up_line_or_history"},
	{"previous-history", "up_line_or_search"},
	{"previous-screen-line", "up_line"},
	{"self-insert", "self_insert"},
	{"transpose-chars", "transpose_chars"},
	{"transpose-words", "transpose_words"},
	{"undo", "undo"},
	{"vi-undo", "undo"},
	{"upcase-word", "up_case_word"},
	{"yank", "yank"},
	{"vi-append-eol", "vi_append_at_line_end"},
	{"vi-append-mode", "vi_append"},
	{"vi-arg-digit", "vi_digit_argument"},
	{"vi-backward-word", "vi_word_prev"},
	{"vi-bword", "vi_word_prev"},
	{"vi-prev-word", "vi_word_prev"},
	{"vi-backward-bigword", "vi_blank_word_prev"},
	{"vi-bWord", "vi_blank_word_prev"},
	{"vi-change-case", "vi_toggle_case"},
	{"vi-change-char", "vi_replace_char"},
	{"vi-change-to", "vi_change_operator"},
	{"vi-delete", "vi_delete_char"},
	{"vi-delete-to", "vi_delete_operator"},
	{"vi-end-word", "accept_suggestion_or_word_end_next"},
	{"vi-eword", "accept_suggestion_or_word_end_next"},
	{"vi-end-bigword", "vi_blank_word_end"},
	{"vi-eWord", "vi_blank_word_end"},
	{"vi-first-print", "vi_first_nonblank"},
	{"vi-back-to-indent", "vi_first_nonblank"},
	{"vi-forward-word", "accept_suggestion_or_word_start_next"},
	{"vi-fword", "accept_suggestion_or_word_start_next"},
	{"vi-next-word", "accept_suggestion_or_word_start_next"},
	{"vi-forward-bigword", "vi_blank_word_next"},
	{"vi-fWord", "vi_blank_word_next"},
	{"vi-insert-beg", "vi_insert_at_line_start"},
	{"vi-insertion-mode", "vi_insert_mode"},
	{"vi-movement-mode", "vi_command_mode"},
	{"vi-put", "vi_put_after"},
	{"vi-redo", "vi_repeat"},
	{"vi-subst", "vi_substitute_char"},
	{"vi-yank-to", "vi_yank_operator"},
};

// readline's variables, in the order `bind -v` has them, and their defaults.
// Two are the shell's, not a script's to have recorded: editing-mode and
// keymap. The rest are remembered and listed, and lesh's editor reads none.
struct line_variable {
	std::string_view name;
	std::string_view value;
};
constexpr line_variable kVariables[] = {
	{"bind-tty-special-chars", "on"}, {"blink-matching-paren", "off"}, {"byte-oriented", "off"},
	{"colored-completion-prefix", "off"}, {"colored-stats", "off"},
	{"completion-ignore-case", "off"}, {"completion-map-case", "off"}, {"convert-meta", "off"},
	{"disable-completion", "off"}, {"echo-control-characters", "on"},
	{"enable-active-region", "on"}, {"enable-bracketed-paste", "on"}, {"enable-keypad", "off"},
	{"enable-meta-key", "on"}, {"expand-tilde", "off"}, {"force-meta-prefix", "off"},
	{"history-preserve-point", "off"}, {"horizontal-scroll-mode", "off"}, {"input-meta", "on"},
	{"mark-directories", "on"}, {"mark-modified-lines", "off"},
	{"mark-symlinked-directories", "off"}, {"match-hidden-files", "on"},
	{"menu-complete-display-prefix", "off"}, {"meta-flag", "on"}, {"output-meta", "on"},
	{"page-completions", "on"}, {"prefer-visible-bell", "on"},
	{"print-completions-horizontally", "off"}, {"revert-all-at-newline", "off"},
	{"search-ignore-case", "off"}, {"show-all-if-ambiguous", "off"},
	{"show-all-if-unmodified", "off"}, {"show-mode-in-prompt", "off"},
	{"skip-completed-text", "off"}, {"visible-stats", "off"},
	{"active-region-end-color", "\\e[27m"}, {"active-region-start-color", "\\e[7m"},
	{"bell-style", "audible"}, {"comment-begin", "#"}, {"completion-display-width", "-1"},
	{"completion-prefix-display-length", "0"}, {"completion-query-items", "100"},
	{"editing-mode", "emacs"}, {"emacs-mode-string", "@"}, {"history-size", "-1"},
	{"keymap", "emacs"}, {"keyseq-timeout", "500"}, {"vi-cmd-mode-string", "(cmd)"},
	{"vi-ins-mode-string", "(ins)"},
};
[[nodiscard]] bool is_flag(const line_variable& v) noexcept {
	return v.value == "on" || v.value == "off";
}

struct keymap_name {
	std::string_view bash;
	std::string_view lesh;
	std::string_view before;  // the keys that lead to it
};
constexpr keymap_name kKeymaps[] = {
	{"emacs", "emacs", ""}, {"emacs-standard", "emacs", ""}, {"emacs-meta", "emacs", "\x1b"},
	{"emacs-ctlx", "emacs", "\x18"}, {"vi", "vi_command", ""}, {"vi-move", "vi_command", ""},
	{"vi-command", "vi_command", ""}, {"vi-insert", "vi_insert", ""},
};

// The name of the widget a `bind -x` command is, and what marks it as one for
// run_bash_key_command.
constexpr std::string_view kCommandMark = "bind -x: ";

constexpr char kUsage[] =
	"bind: usage: bind [-lpsvPSVX] [-m keymap] [-f filename] [-q name] [-u name] [-r keyseq] "
	"[-x keyseq:shell-command] [keyseq:readline-function or readline-command]\n";

// --- text ---------------------------------------------------------------------------

[[nodiscard]] constexpr char lower(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}
[[nodiscard]] bool same(std::string_view a, std::string_view b) noexcept {
	return a.size() == b.size() &&
	       std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}
[[nodiscard]] bool blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }
void skip_blanks(std::string_view& text) noexcept {
	while (!text.empty() && blank(text.front()))
		text.remove_prefix(1);
}
[[nodiscard]] std::string_view take_word(std::string_view& text) noexcept {
	size_t n = 0;
	while (n < text.size() && !blank(text[n]))
		++n;
	const std::string_view word = text.substr(0, n);
	text.remove_prefix(n);
	return word;
}
[[nodiscard]] constexpr char control(char c) noexcept {
	return c == '?' ? '\x7f' : static_cast<char>(c & 0x1f);
}

// The text between double quotes, `text` past the first of them. It is left
// past the closing one; false when there is none.
bool take_quoted(std::string_view& text, std::string_view& inside) noexcept {
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\\')
			++i;
		else if (text[i] == '"') {
			inside = text.substr(0, i);
			text.remove_prefix(i + 1);
			return true;
		}
	}
	return false;
}

// A key string's bytes. A meta key is ESC and the key, which is what a
// terminal sends for one.
void read_keys(std::string_view text, tl::small_string& bytes) {
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] != '\\' || i + 1 == text.size()) {
			bytes.push_back(text[i]);
			continue;
		}
		bool controlled = false, meta = false;
		// `\C-` and `\M-`, in either order.
		while (i + 3 < text.size() && text[i] == '\\' && text[i + 2] == '-' &&
		       (text[i + 1] == 'C' || text[i + 1] == 'M')) {
			(text[i + 1] == 'C' ? controlled : meta) = true;
			i += 3;
		}
		char c = text[i];
		if (c == '\\' && i + 1 < text.size()) {
			c = text[++i];
			switch (c) {
				case 'a': c = '\a'; break;
				case 'b': c = '\b'; break;
				case 'd': c = '\x7f'; break;
				case 'e': c = '\x1b'; break;
				case 'f': c = '\f'; break;
				case 'n': c = '\n'; break;
				case 'r': c = '\r'; break;
				case 't': c = '\t'; break;
				case 'v': c = '\v'; break;
				case 'x': {
					unsigned value = 0;
					int digits = 0;
					for (; digits < 2 && i + 1 < text.size(); ++digits) {
						const char d = lower(text[i + 1]);
						if (!((d >= '0' && d <= '9') || (d >= 'a' && d <= 'f')))
							break;
						value = value * 16 + static_cast<unsigned>(d <= '9' ? d - '0' : d - 'a' + 10);
						++i;
					}
					if (digits != 0)
						c = static_cast<char>(value);
					break;
				}
				default:
					if (c >= '0' && c <= '7') {
						unsigned value = static_cast<unsigned>(c - '0');
						for (int digits = 1; digits < 3 && i + 1 < text.size() &&
						                     text[i + 1] >= '0' && text[i + 1] <= '7';
						     ++digits)
							value = value * 8 + static_cast<unsigned>(text[++i] - '0');
						c = static_cast<char>(value);
					}
					break;
			}
		}
		if (controlled)
			c = control(c);
		if (meta)
			bytes.push_back('\x1b');
		bytes.push_back(c);
	}
}

// `Control-x`, `Meta-Rubout`, `TAB`: one key by name.
void read_key_name(std::string_view name, tl::small_string& bytes) {
	bool controlled = false, meta = false;
	for (bool any = true; any;) {
		any = false;
		for (const auto& [prefix, is_meta] : {std::pair<std::string_view, bool>{"control-", false},
		                                      {"ctrl-", false}, {"c-", false}, {"meta-", true},
		                                      {"m-", true}})
			if (name.size() > prefix.size() && same(name.substr(0, prefix.size()), prefix)) {
				(is_meta ? meta : controlled) = true;
				name.remove_prefix(prefix.size());
				any = true;
				break;
			}
	}
	char c = name.empty() ? '\0' : name.front();
	for (const auto& [word, value] :
	     {std::pair<std::string_view, char>{"del", '\x7f'}, {"rubout", '\x7f'}, {"esc", '\x1b'},
	      {"escape", '\x1b'}, {"lfd", '\n'}, {"newline", '\n'}, {"ret", '\r'}, {"return", '\r'},
	      {"space", ' '}, {"spc", ' '}, {"tab", '\t'}})
		if (same(name, word))
			c = value;
	if (controlled)
		c = control(c);
	if (meta)
		bytes.push_back('\x1b');
	bytes.push_back(c);
}

// The bytes as a listing writes them, to be read by read_keys.
void put_keys(output_sink& out, std::string_view bytes) {
	for (const char c : bytes) {
		const auto byte = static_cast<unsigned char>(c);
		if (c == '\x1b') {
			out.put("\\e");
		} else if (byte < 0x20 || byte == 0x7f) {
			out.put("\\C-");
			out.put(byte == 0x7f ? '?' : lower(static_cast<char>(byte | 0x40)));
		} else if (byte >= 0x80) {
			out.put('\\');
			out.put(static_cast<char>('0' + (byte >> 6)));
			out.put(static_cast<char>('0' + ((byte >> 3) & 7)));
			out.put(static_cast<char>('0' + (byte & 7)));
		} else {
			if (c == '"' || c == '\\')
				out.put('\\');
			out.put(c);
		}
	}
}

// readline's own complaints name neither the shell nor `bind`, and leave the
// status alone.
[[gnu::cold]] void complain(std::string_view what, std::string_view why) {
	std::fprintf(stderr, "readline: %.*s%.*s\n", static_cast<int>(what.size()), what.data(),
	             static_cast<int>(why.size()), why.data());
}

// --- the call -----------------------------------------------------------------------

class bind_call {
public:
	bind_call(shell_state& state, binding_console& console)
		: _state(state), _console(console), _out(state.captured_output()) {}

	int run(char** argv);

private:
	using key_rows = tl::vector<std::pair<tl::small_string, tl::small_string>>;

	[[nodiscard]] bool vi() const { return is_bash_option_on(_state, "vi"); }
	void use_keymap(std::string_view name);
	[[nodiscard]] key_rows& rows();
	[[nodiscard]] static std::string_view action_of(std::string_view function) noexcept;
	[[nodiscard]] static bool runs(std::string_view function, std::string_view action) noexcept;
	void bind(std::string_view keys, std::string_view action);
	void forget_command(std::string_view keys);

	void list_functions(char** only, bool readable);
	int query(std::string_view function);
	int unbind_function(std::string_view function);
	void list_macros(bool readable);
	void list_variables(bool readable);
	void list_commands();
	int read_file(std::string_view name, int depth);
	int bind_command(std::string_view text);
	void take_line(std::string_view line);
	void take_directive(std::string_view line, int depth);
	void set_variable(std::string_view rest);
	[[nodiscard]] std::string_view value_of(const line_variable& v) const;
	void record(std::string_view name, std::string_view value);

	shell_state& _state;
	binding_console& _console;
	output_sink _out;
	keymap_name _map = kKeymaps[0];
	key_rows _rows;
	// A row per `$if` that is open: whether the text around it counts, and
	// whether its branch holds.
	struct branch {
		bool outside, holds;
		[[nodiscard]] bool counts() const noexcept { return outside && holds; }
	};
	tl::vector<branch> _branches;
	[[nodiscard]] bool counts() const noexcept {
		return _branches.empty() || _branches.back().counts();
	}
};

void bind_call::use_keymap(std::string_view name) {
	for (const keymap_name& one : kKeymaps)
		if (same(one.bash, name))
			_map = one;
}

// What the keymap holds, as bytes and lesh's actions, sorted by the bytes.
bind_call::key_rows& bind_call::rows() {
	(void)_console.list_bytes(_map.lesh, _rows);
	// A prefix keymap lists what stands behind its prefix.
	if (!_map.before.empty()) {
		tl::erase_if(_rows, [&](const auto& row) {
			return row.first.size() <= _map.before.size() ||
			       !row.first.view().starts_with(_map.before);
		});
		for (auto& row : _rows)
			row.first = tl::small_string{row.first.view().substr(_map.before.size())};
	}
	return _rows;
}

std::string_view bind_call::action_of(std::string_view function) noexcept {
	for (const function_action& one : kActions)
		if (same(one.function, function))
			return one.action;
	return {};
}

bool bind_call::runs(std::string_view function, std::string_view action) noexcept {
	return std::any_of(std::begin(kActions), std::end(kActions), [&](const function_action& one) {
		return one.action == action && same(one.function, function);
	});
}

// An empty action unbinds.
void bind_call::bind(std::string_view keys, std::string_view action) {
	if (keys.empty())
		return;
	tl::small_string all{_map.before};
	all.append(keys);
	forget_command(all);
	if (_console.bind_bytes(_map.lesh, all, action) != binding_console::outcome::ok)
		report("bind: no key sends these bytes");
}

void bind_call::forget_command(std::string_view keys) {
	if (const bash_tables* const tables = _state.bash_tables_or_null();
	    tables == nullptr || tables->commands.empty())
		return;
	tl::erase_if(_state.writable_bash_tables().commands, [&](const bash_binding& one) {
		return one.keymap == _map.lesh && one.keys == keys;
	});
}

// `bind -p` and `-P`: every function, or the ones in `only`.
void bind_call::list_functions(char** only, bool readable) {
	const key_rows& all = rows();
	const bool some = only != nullptr && *only != nullptr;
	if (!some)
		_out.put('\n');
	const auto unbound = [&](std::string_view name) {
		_out.put(readable ? "# " : "");
		_out.put(name);
		_out.put(readable ? " (not bound)\n" : " is not bound to any keys\n");
	};
	const auto one = [&](std::string_view name) {
		size_t listed = 0;
		for (const auto& [keys, action] : all) {
			if (!runs(name, action))
				continue;
			if (readable) {
				_out.put('"');
				put_keys(_out, keys);
				_out.put("\": ");
				_out.put(name);
				_out.put('\n');
			} else if (listed < 5) {
				if (listed == 0)
					_out.put(name);
				_out.put(listed == 0 ? " can be found on \"" : ", \"");
				put_keys(_out, keys);
				_out.put('"');
			}
			++listed;
		}
		if (listed == 0) {
			unbound(name);
		} else if (!readable) {
			_out.put(listed > 5 ? ", ...\n" : ".\n");
		}
	};
	if (some)
		for (; *only != nullptr; ++only)
			one(*only);
	else
		for (const std::string_view name : kFunctions)
			// Two names of one action: its keys are listed once.
			if (const std::string_view action = action_of(name);
			    action.empty() || std::find_if(std::begin(kActions), std::end(kActions),
			                                   [&](const function_action& row) {
				                                   return row.action == action;
			                                   })->function == name)
				one(name);
			else
				unbound(name);
}

[[nodiscard]] bool known_function(std::string_view name) {
	const bool known = std::any_of(std::begin(kFunctions), std::end(kFunctions),
	                               [&](std::string_view one) { return same(one, name); });
	if (!known)
		report("bind: `%.*s': unknown function name", static_cast<int>(name.size()), name.data());
	return known;
}

int bind_call::query(std::string_view function) {
	if (!known_function(function))
		return 1;
	size_t listed = 0;
	for (const auto& [keys, action] : rows()) {
		if (!runs(function, action))
			continue;
		if (listed == 0)
			_out.put(function);
		if (listed < 5) {
			_out.put(listed == 0 ? " can be invoked via \"" : ", \"");
			put_keys(_out, keys);
			_out.put('"');
		}
		++listed;
	}
	if (listed == 0)
		_out.put(function);
	_out.put(listed == 0 ? " is not bound to any keys.\n" : listed > 5 ? ", ...\n" : ".\n");
	return listed == 0 ? 1 : 0;
}

int bind_call::unbind_function(std::string_view function) {
	if (!known_function(function))
		return 1;
	const key_rows all = std::move(rows());
	for (const auto& [keys, action] : all)
		if (runs(function, action))
			bind(keys, {});
	return 0;
}

void bind_call::list_macros(bool readable) {
	tl::small_string text;
	for (const auto& [keys, action] : rows()) {
		if (_console.made_by(action, text) != binding_console::maker::macro)
			continue;
		_out.put(readable ? "\"" : "");
		put_keys(_out, keys);
		_out.put(readable ? "\": \"" : " outputs ");
		put_keys(_out, text);
		_out.put(readable ? "\"\n" : "\n");
	}
}

std::string_view bind_call::value_of(const line_variable& v) const {
	if (v.name == "editing-mode")
		return vi() ? "vi" : "emacs";
	if (const bash_tables* const tables = _state.bash_tables_or_null(); tables != nullptr)
		for (const bash_line_variable& one : tables->variables)
			// `set -o vi` since then has left the emacs keymaps.
			if (one.name == v.name &&
			    !(v.name == "keymap" && vi() && one.value.view().starts_with("emacs")))
				return one.value;
	return v.name == "keymap" ? (vi() ? "vi-insert" : "emacs") : v.value;
}

void bind_call::list_variables(bool readable) {
	for (const line_variable& one : kVariables) {
		_out.put(readable ? "set " : "");
		_out.put(one.name);
		_out.put(readable ? " " : " is set to `");
		_out.put(value_of(one));
		_out.put(readable ? "\n" : "'\n");
	}
}

void bind_call::list_commands() {
	const bash_tables* const tables = _state.bash_tables_or_null();
	if (tables == nullptr)
		return;
	for (const bash_binding& one : tables->commands) {
		if (one.keymap != _map.lesh || !one.keys.view().starts_with(_map.before))
			continue;
		_out.put('"');
		put_keys(_out, one.keys.view().substr(_map.before.size()));
		_out.put("\" \"");
		for (const char c : one.command) {
			if (c == '"' || c == '\\')
				_out.put('\\');
			_out.put(c);
		}
		_out.put("\"\n");
	}
}

void bind_call::record(std::string_view name, std::string_view value) {
	auto& all = _state.writable_bash_tables().variables;
	for (bash_line_variable& one : all)
		if (one.name == name) {
			one.value.assign(value);
			return;
		}
	all.push_back({tl::small_string{name}, tl::small_string{value}});
}

// `set NAME VALUE`.
void bind_call::set_variable(std::string_view rest) {
	skip_blanks(rest);
	const std::string_view name = take_word(rest);
	skip_blanks(rest);
	const line_variable* const known = std::find_if(
		std::begin(kVariables), std::end(kVariables),
		[&](const line_variable& one) { return same(one.name, name); });
	if (known == std::end(kVariables)) {
		complain(name, ": unknown variable name");
		return;
	}
	if (is_flag(*known)) {
		const std::string_view value = take_word(rest);
		record(known->name, value.empty() || same(value, "on") || value == "1" ? "on" : "off");
		return;
	}
	while (!rest.empty() && blank(rest.back()))
		rest.remove_suffix(1);
	const auto refused = [&] {
		std::fprintf(stderr, "readline: %.*s: could not set value to `%.*s'\n",
		             static_cast<int>(known->name.size()), known->name.data(),
		             static_cast<int>(rest.size()), rest.data());
	};
	if (known->name == "editing-mode") {
		if (!same(rest, "vi") && !same(rest, "emacs"))
			return refused();
		(void)set_bash_option(_state, same(rest, "vi") ? "vi" : "emacs", true);
		if (_state.bash_tables_or_null() != nullptr)
			tl::erase_if(_state.writable_bash_tables().variables,
			              [](const bash_line_variable& one) { return one.name == "keymap"; });
		use_keymap(vi() ? "vi-insert" : "emacs");
		return;
	}
	if (known->name == "keymap") {
		if (std::none_of(std::begin(kKeymaps), std::end(kKeymaps),
		                 [&](const keymap_name& one) { return same(one.bash, rest); }))
			return refused();
		use_keymap(rest);
		record(known->name, _map.bash);
		return;
	}
	if (known->name == "bell-style" && !same(rest, "none") && !same(rest, "visible"))
		rest = "audible";
	record(known->name, rest);
}

// One line of an inputrc file, or one operand.
void bind_call::take_line(std::string_view line) {
	skip_blanks(line);
	if (line.empty() || line.front() == '#')
		return;
	const std::string_view whole = line;
	if (line.size() > 3 && same(line.substr(0, 3), "set") && blank(line[3]))
		return set_variable(line.substr(4));
	if (same(line, "set"))
		return set_variable({});
	tl::small_string keys;
	if (line.front() == '"') {
		line.remove_prefix(1);
		std::string_view inside;
		if (!take_quoted(line, inside))
			return complain(whole, ": no closing `\"' in key binding");
		read_keys(inside, keys);
		skip_blanks(line);
		if (!line.empty() && line.front() == ':')
			line.remove_prefix(1);
	} else {
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos)
			return complain(whole, ": no key sequence terminator");
		std::string_view name = line.substr(0, colon);
		while (!name.empty() && blank(name.back()))
			name.remove_suffix(1);
		read_key_name(name, keys);
		line.remove_prefix(colon + 1);
	}
	skip_blanks(line);
	if (line.empty())
		return;
	tl::small_string action;
	if (line.front() == '"' || line.front() == '\'') {
		const std::string_view text = line;
		std::string_view inside;
		const char quote = line.front();
		line.remove_prefix(1);
		if (quote == '"' ? !take_quoted(line, inside) : line.find('\'') == std::string_view::npos)
			return complain(text, ": missing closing quote for macro");
		if (quote == '\'')
			inside = line.substr(0, line.find('\''));
		tl::small_string typed;
		read_keys(inside, typed);
		if (!_console.macro_action(typed, action))
			return report("bind: the editor took no macro");
		return bind(keys, action);
	}
	// A name lesh has no action for leaves the key alone.
	if (const std::string_view found = action_of(take_word(line)); !found.empty())
		bind(keys, found);
}

// `$if`, `$else`, `$endif` and `$include`.
void bind_call::take_directive(std::string_view line, int depth) {
	line.remove_prefix(1);
	const std::string_view word = take_word(line);
	skip_blanks(line);
	while (!line.empty() && blank(line.back()))
		line.remove_suffix(1);
	if (same(word, "if")) {
		bool holds = same(line, "bash");
		std::string_view term;
		if (line.starts_with("mode="))
			holds = same(line.substr(5), vi() ? "vi" : "emacs");
		else if (line.starts_with("term=") && _state.lookup("TERM", term))
			holds = same(line.substr(5), term) || same(line.substr(5), term.substr(0, term.find('-')));
		_branches.push_back({counts(), holds});
	} else if (same(word, "else") || same(word, "endif")) {
		if (_branches.empty())
			complain(word, ": no matching $if");
		else if (same(word, "else"))
			_branches.back().holds = !_branches.back().holds;
		else
			_branches.pop_back();
	} else if (same(word, "include")) {
		if (counts())
			(void)read_file(line, depth + 1);
	} else {
		complain(word, ": unknown parser directive");
	}
}

// An inputrc file. The status.
int bind_call::read_file(std::string_view name, int depth) {
	constexpr int kMaxIncludes = 16;
	const tl::small_string path{name};
	std::FILE* const file = depth > kMaxIncludes ? nullptr : std::fopen(path.c_str(), "r");
	struct stat about {};
	const bool directory =
		file != nullptr && ::fstat(::fileno(file), &about) == 0 && S_ISDIR(about.st_mode);
	if (file == nullptr || directory) {
		if (depth == 0)
			report("bind: %s: cannot read: %s", path.c_str(), std::strerror(directory ? EISDIR : errno));
		if (file != nullptr)
			std::fclose(file);
		return 1;
	}
	tl::string text;
	char block[4096];
	for (size_t n = 0; (n = std::fread(block, 1, sizeof block, file)) != 0;)
		text.append({block, n});
	std::fclose(file);
	for (std::string_view rest = text; !rest.empty();) {
		const size_t end = std::min(rest.find('\n'), rest.size());
		std::string_view line = rest.substr(0, end);
		rest.remove_prefix(std::min(end + 1, rest.size()));
		skip_blanks(line);
		if (!line.empty() && line.front() == '$')
			take_directive(line, depth);
		else if (counts())
			take_line(line);
	}
	return 0;
}

// `bind -x '"KEYS": COMMAND'`, or `"KEYS" "COMMAND"` as `-X` lists one.
int bind_call::bind_command(std::string_view text) {
	const std::string_view whole = text;
	skip_blanks(text);
	const auto refuse = [&](const char* why) {
		report(why, static_cast<int>(whole.size()), whole.data());
		return 1;
	};
	if (text.empty() || text.front() != '"')
		return refuse("bind: %.*s: first non-whitespace character is not `\"'");
	text.remove_prefix(1);
	std::string_view inside;
	if (!take_quoted(text, inside))
		return refuse("bind: no closing `\"' in %.*s");
	const bool separated = !text.empty() && text.front() == ':';
	if (separated)
		text.remove_prefix(1);
	if (!separated && (text.empty() || !blank(text.front())))
		return refuse("bind: %.*s: missing separator");
	skip_blanks(text);
	tl::small_string keys, command;
	if (std::string_view quoted, rest = text.substr(std::min<size_t>(text.size(), 1));
	    !text.empty() && text.front() == '"' && take_quoted(rest, quoted)) {
		for (size_t i = 0; i < quoted.size(); ++i) {
			if (quoted[i] == '\\' && i + 1 < quoted.size() &&
			    (quoted[i + 1] == '"' || quoted[i + 1] == '\\'))
				++i;
			command.push_back(quoted[i]);
		}
	} else if (separated) {
		command.assign(text);
	} else {
		return refuse("bind: %.*s: command is not between double quotes");
	}
	read_keys(inside, keys);
	tl::small_string widget{kCommandMark};
	widget.append(command);
	tl::small_string action;
	if (!_console.define_widget(widget, widget) || !_console.widget_action(widget, action))
		return refuse("bind: %.*s: the editor took no command");
	bind(keys, action);
	tl::small_string all{_map.before};
	all.append(keys);
	auto& commands = _state.writable_bash_tables().commands;
	const auto after = std::find_if(commands.begin(), commands.end(), [&](const bash_binding& one) {
		return one.keys.view() > all.view();
	});
	commands.insert(after, bash_binding{tl::small_string{_map.lesh}, all, command});
	return 0;
}

int bind_call::run(char** argv) {
	bool functions = false, keys = false, readable_keys = false, macros = false;
	bool readable_macros = false, variables = false, readable_variables = false, commands = false;
	const char* keymap = nullptr;
	const char* file = nullptr;
	const char* asked = nullptr;
	const char* taken = nullptr;
	const char* removed = nullptr;
	const char* command = nullptr;
	const auto usage = [] {
		std::fputs(kUsage, stderr);
		return 2;
	};
	char** word = argv + 1;
	for (; *word != nullptr && (*word)[0] == '-' && (*word)[1] != '\0'; ++word) {
		if (std::strcmp(*word, "--") == 0) {
			++word;
			break;
		}
		for (const char* letter = *word + 1; *letter != '\0'; ++letter) {
			const char** operand = nullptr;
			switch (*letter) {
				case 'l': functions = true; break;
				case 'p': readable_keys = true; break;
				case 'P': keys = true; break;
				case 's': readable_macros = true; break;
				case 'S': macros = true; break;
				case 'v': readable_variables = true; break;
				case 'V': variables = true; break;
				case 'X': commands = true; break;
				case 'm': operand = &keymap; break;
				case 'f': operand = &file; break;
				case 'q': operand = &asked; break;
				case 'u': operand = &taken; break;
				case 'r': operand = &removed; break;
				case 'x': operand = &command; break;
				default:
					report("bind: -%c: invalid option", *letter);
					return usage();
			}
			if (operand == nullptr)
				continue;
			*operand = letter[1] != '\0' ? letter + 1 : word[1];
			if (*operand == nullptr) {
				report("bind: -%c: option requires an argument", *letter);
				return usage();
			}
			word += letter[1] == '\0' ? 1 : 0;
			break;
		}
	}

	use_keymap(vi() ? "vi-insert" : "emacs");
	for (const line_variable& one : kVariables)
		if (one.name == "keymap")
			use_keymap(value_of(one));
	if (keymap != nullptr) {
		const std::string_view name{keymap};
		if (std::none_of(std::begin(kKeymaps), std::end(kKeymaps),
		                 [&](const keymap_name& one) { return same(one.bash, name); })) {
			report("bind: `%s': invalid keymap name", keymap);
			return 1;
		}
		use_keymap(name);
	}

	int status = 0;
	if (functions)
		for (const std::string_view name : kFunctions) {
			_out.put(name);
			_out.put('\n');
		}
	if (readable_keys)
		list_functions(word, true);
	if (keys)
		list_functions(word, false);
	if (readable_keys || keys)
		while (*word != nullptr)
			++word;
	if (readable_macros)
		list_macros(true);
	if (macros)
		list_macros(false);
	if (readable_variables)
		list_variables(true);
	if (variables)
		list_variables(false);
	if (file != nullptr && read_file(file, 0) != 0)
		return 1;
	if (asked != nullptr)
		status = query(asked);
	if (taken != nullptr)
		status = unbind_function(taken);
	if (removed != nullptr) {
		tl::small_string bytes;
		std::string_view text{removed};
		if (text.size() > 1 && text.front() == '"' && text.back() == '"')
			text = text.substr(1, text.size() - 2);
		read_keys(text, bytes);
		bind(bytes, {});
	}
	if (command != nullptr)
		status = bind_command(command);
	if (commands)
		list_commands();
	for (; *word != nullptr; ++word) {
		std::string_view line{*word};
		skip_blanks(line);
		if (!line.empty() && line.front() == '$')
			take_directive(line, 0);
		else
			take_line(line);
	}
	return status;
}

// `<C-x>r`: keys as lesh writes them.
[[nodiscard]] bool in_brackets(std::string_view text) noexcept {
	return text.starts_with('<') && text.find('>') != std::string_view::npos &&
	       text.find(':') == std::string_view::npos;
}

} // namespace

std::span<const std::string_view> line_editor_functions() noexcept { return kFunctions; }

bool is_lesh_bind(char* const* argv) noexcept {
	size_t at = 1;
	for (; argv[at] != nullptr && argv[at][0] == '-' && argv[at][1] != '\0'; ++at) {
		if (std::strcmp(argv[at], "--") == 0) {
			++at;
			break;
		}
		for (const char* letter = argv[at] + 1; *letter != '\0'; ++letter) {
			if (*letter == 'a' || *letter == 'N')
				return true;
			if (std::strchr("mfqurx", *letter) == nullptr)
				continue;
			const char* const operand = letter[1] != '\0' ? letter + 1 : argv[at + 1];
			if (operand == nullptr)
				return false;
			if (*letter == 'r')
				return in_brackets(operand);
			// `-x KEYS FUNCTION`.
			if (*letter == 'x') {
				std::string_view text{operand};
				skip_blanks(text);
				const size_t next = letter[1] != '\0' ? at + 1 : at + 2;
				return !text.empty() && text.front() != '"' && text.front() != '-' && argv[next] != nullptr &&
				       argv[next + 1] == nullptr;
			}
			at += letter[1] == '\0' ? 1 : 0;
			break;
		}
	}
	// `KEYS ACTION`, and `<C-x>` to ask about.
	if (argv[at] == nullptr)
		return false;
	const std::string_view first{argv[at]};
	if (argv[at + 1] == nullptr)
		return in_brackets(first);
	return argv[at + 2] == nullptr && first.find(':') == std::string_view::npos &&
	       !first.starts_with("set ") && first.find_first_of("\"$#") != 0;
}

builtin_result run_bash_bind(shell_state& state, char** argv) {
	if (!state.interactive())
		report("bind: warning: line editing not enabled");
	binding_console* const console = state.console();
	if (console == nullptr) {
		report("bind: no line editor in this shell");
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	return {bind_call{state, *console}.run(argv), control_flow::normal, 1,
	        failure_kind::operational};
}

bool run_bash_key_command(shell_state& state, std::string_view name, source_runner run,
                          void* self) {
	if (!name.starts_with(kCommandMark))
		return false;
	// $READLINE_LINE and $READLINE_POINT are bash's $BUFFER and $CURSOR: set
	// for the command, and read back when it is done.
	using part = editor_console::variable;
	constexpr std::pair<std::string_view, part> kParts[] = {{"READLINE_LINE", part::buffer},
	                                                        {"READLINE_POINT", part::cursor}};
	editor_console* const editor = state.editor();
	std::string_view text;
	if (editor != nullptr)
		for (const auto& [variable, which] : kParts)
			if (editor->read(which, text) && state.set(variable, tl::small_string{text}))
				state.mark_exported(variable);
	const tl::string command{name.substr(kCommandMark.size())};
	(void)run(self, command);
	if (editor != nullptr)
		for (const auto& [variable, which] : kParts)
			if (state.lookup(variable, text))
				(void)editor->write(which, tl::small_string{text});
	for (const auto& [variable, which] : kParts)
		(void)state.unset(variable);
	return true;
}

} // namespace lesh::runtime
