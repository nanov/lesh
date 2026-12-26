#include "runtime/zle.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace lesh::runtime::zle {

// ---------------------------------------------------------------------------
// Key sequences
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] int digit_value(char c, int base) noexcept {
	int v = -1;
	if (c >= '0' && c <= '9')
		v = c - '0';
	else if (c >= 'a' && c <= 'f')
		v = c - 'a' + 10;
	else if (c >= 'A' && c <= 'F')
		v = c - 'A' + 10;
	return v < base ? v : -1;
}

void append_utf8(std::uint32_t cp, tl::small_string& out) {
	if (cp < 0x80) {
		out.push_back(static_cast<char>(cp));
	} else if (cp < 0x800) {
		out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp < 0x10000) {
		out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	}
}

// Reads up to `most` digits of `base` at `at`, advancing it.
[[nodiscard]] std::uint32_t read_number(std::string_view text, std::size_t& at, int base,
                                        int most) noexcept {
	std::uint32_t value = 0;
	for (int n = 0; n < most && at < text.size(); ++n) {
		const int d = digit_value(text[at], base);
		if (d < 0)
			break;
		value = value * static_cast<std::uint32_t>(base) + static_cast<std::uint32_t>(d);
		++at;
	}
	return value;
}

} // namespace

void parse_keys(std::string_view text, tl::small_string& bytes) {
	bytes.clear();
	bool control = false;
	bool meta = false;
	std::size_t at = 0;
	while (at < text.size()) {
		unsigned char c = static_cast<unsigned char>(text[at++]);
		if (c == '\\' && at < text.size()) {
			const char e = text[at++];
			switch (e) {
			case 'a': c = 0x07; break;
			case 'b': c = 0x08; break;
			case 'e':
			case 'E': c = 0x1B; break;
			case 'f': c = 0x0C; break;
			case 'n': c = 0x0A; break;
			case 'r': c = 0x0D; break;
			case 't': c = 0x09; break;
			case 'v': c = 0x0B; break;
			case 'C':
			case 'M':
				if (at < text.size() && text[at] == '-') {
					++at;
					(e == 'C' ? control : meta) = true;
					continue;
				}
				c = static_cast<unsigned char>(e);
				break;
			case 'x': {
				const std::size_t from = at;
				const std::uint32_t v = read_number(text, at, 16, 2);
				c = at == from ? static_cast<unsigned char>('x') : static_cast<unsigned char>(v);
				break;
			}
			case 'u':
			case 'U': {
				const std::size_t from = at;
				const std::uint32_t v = read_number(text, at, 16, e == 'u' ? 4 : 8);
				if (at == from) {
					c = static_cast<unsigned char>(e);
					break;
				}
				// A code point is several bytes; the modifiers apply to none
				// of them, as in zsh.
				append_utf8(v, bytes);
				control = meta = false;
				continue;
			}
			default:
				if (e >= '0' && e <= '7') {
					--at;
					c = static_cast<unsigned char>(read_number(text, at, 8, 3));
				} else {
					c = static_cast<unsigned char>(e);
				}
				break;
			}
		} else if (c == '^' && at < text.size()) {
			const char next = text[at++];
			c = next == '?' ? 0x7F : static_cast<unsigned char>(next & 0x9F);
		}
		if (control)
			c = c == '?' ? 0x7F : static_cast<unsigned char>(c & 0x9F);
		if (meta)
			c |= 0x80;
		control = meta = false;
		bytes.push_back(static_cast<char>(c));
	}
}

void render_keys(std::string_view bytes, tl::small_string& out) {
	for (const char one : bytes) {
		unsigned char c = static_cast<unsigned char>(one);
		if (c & 0x80) {
			out += "\\M-";
			c &= 0x7F;
		}
		if (c < 32 || c == 0x7F) {
			out.push_back('^');
			c ^= 64;
		} else if (c == '\\' || c == '^') {
			out.push_back('\\');
		}
		out.push_back(static_cast<char>(c));
	}
}

void quote(std::string_view text, tl::small_string& out) {
	// Double quotes give a backslash meaning only before `$`, `` ` ``, `"`, `\`
	// and the closing quote, so only there is one doubled: `\^` stays `\^`,
	// a lone `\` at the end becomes `\\`. Measured against zsh 5.9's listing.
	const auto special = [](char c) { return c == '"' || c == '\\' || c == '$' || c == '`'; };
	out.push_back('"');
	for (std::size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\' ? i + 1 == text.size() || special(text[i + 1]) : special(c))
			out.push_back('\\');
		out.push_back(c);
	}
	out.push_back('"');
}

// ---------------------------------------------------------------------------
// Keymaps
// ---------------------------------------------------------------------------

namespace {

struct keymap_row {
	std::string_view zsh;
	std::string_view lesh;
};

// zsh's keymaps lesh has. `command` (execute-named-cmd's prompt) and `.safe`
// have no counterpart, and `menuselect` is what zsh/complist adds - lesh's
// completion menu is always there. `isearch` is Ctrl-R's, which is the
// `history` panel's keymap since ADR-0023 step 4 (#381); `zi`'s `picker`, the
// map it was copied from, has no zsh name.
constexpr keymap_row kKeymaps[] = {
	{"emacs", "emacs"},
	{"viins", "vi_insert"},
	{"vicmd", "vi_command"},
	{"viopp", "vi_operator_pending"},
	{"visual", "vi_visual"},
	{"isearch", "history"},
	{"menuselect", "pager"},
};

} // namespace

std::string_view zsh_keymap_name(std::string_view lesh_name) noexcept {
	for (const keymap_row& row : kKeymaps)
		if (row.lesh == lesh_name)
			return row.zsh;
	return {};
}

std::string_view lesh_keymap_name(std::string_view zsh_name) noexcept {
	for (const keymap_row& row : kKeymaps)
		if (row.zsh == zsh_name)
			return row.lesh;
	return {};
}

family family_of(std::string_view lesh_keymap) noexcept {
	if (lesh_keymap == "history" || lesh_keymap == "picker")
		return family::isearch;
	if (lesh_keymap == "pager")
		return family::menu;
	return family::line;
}

// ---------------------------------------------------------------------------
// Widgets
// ---------------------------------------------------------------------------

namespace {

// zsh's widgets that ARE a lesh action, for the line editor's keymaps. The
// first row naming an action is the name a listing prints for it, so each
// group leads with the widget zsh binds by default.
//
// The #374 rows (zsh's word, case, transpose and history-search widgets, the
// contrib `edit-command-line` and `*-line-or-beginning-search`) are zsh's
// behaviour with one recorded difference each: words follow `$WORDCHARS` but
// treat all non-ASCII as word characters, case mapping is ASCII-only, and a
// `up-line-or-beginning-search` that finds nothing leaves the cursor where it
// was rather than at the end of the line.
//
// Four rows bind to a lesh action that does a little more than zsh's widget,
// and on purpose: `forward-char`, `end-of-line`, `forward-word` and
// `emacs-forward-word` accept a shown autosuggestion first, as lesh's own keys
// for them do and as zsh-autosuggestions makes the same four widgets do. With
// no suggestion shown each is the plain motion. `forward-word` lands where
// `emacs-forward-word` does, at the end of the word, which is the one motion
// lesh has for it.
constexpr widget_row kLine[] = {
	// history
	{"up-line-or-history", "up_line_or_history"},
	{"down-line-or-history", "down_line_or_history"},
	{"up-line-or-search", "up_line_or_search"},
	{"down-line-or-search", "down_line_or_search"},
	{"vi-up-line-or-history", "vi_up_line_or_history"},
	{"vi-down-line-or-history", "vi_down_line_or_history"},
	{"up-history", "previous_history"},
	{"down-history", "next_history"},
	{"up-line", "up_line"},
	{"down-line", "down_line"},
	{"history-incremental-search-backward", "history_search"},
	{"history-incremental-search-forward", "history_search"},
	{"history-incremental-pattern-search-backward", "history_search"},
	{"history-incremental-pattern-search-forward", "history_search"},
	{"vi-history-search-backward", "history_search"},
	{"vi-history-search-forward", "history_search"},
	{"history-search-backward", "history_search_backward"},
	{"history-search-forward", "history_search_forward"},
	{"history-beginning-search-backward", "history_beginning_search_backward"},
	{"history-beginning-search-forward", "history_beginning_search_forward"},
	{"up-line-or-beginning-search", "up_line_or_beginning_search"},
	{"down-line-or-beginning-search", "down_line_or_beginning_search"},
	// motion
	{"backward-char", "backward_char"},
	{"forward-char", "accept_suggestion_or_forward_char"},
	{"beginning-of-line", "beginning_of_line"},
	{"end-of-line", "accept_suggestion_or_end_of_line"},
	{"forward-word", "accept_suggestion_or_forward_word"},
	{"emacs-forward-word", "accept_suggestion_or_forward_word"},
	{"backward-word", "backward_word"},
	{"emacs-backward-word", "backward_word"},
	{"vi-backward-char", "vi_backward_char"},
	{"vi-forward-char", "vi_forward_char"},
	{"vi-beginning-of-line", "beginning_of_line"},
	{"vi-end-of-line", "end_of_line"},
	{"vi-first-non-blank", "vi_first_nonblank"},
	{"vi-forward-word", "accept_suggestion_or_word_start_next"},
	{"vi-forward-word-end", "accept_suggestion_or_word_end_next"},
	{"vi-backward-word", "vi_word_prev"},
	{"vi-forward-blank-word", "vi_blank_word_next"},
	{"vi-backward-blank-word", "vi_blank_word_prev"},
	{"vi-forward-blank-word-end", "vi_blank_word_end"},
	{"vi-find-next-char", "vi_find_forward"},
	{"vi-find-prev-char", "vi_find_backward"},
	{"vi-find-next-char-skip", "vi_till_forward"},
	{"vi-find-prev-char-skip", "vi_till_backward"},
	{"vi-repeat-find", "vi_find_repeat"},
	{"vi-rev-repeat-find", "vi_find_repeat_reverse"},
	{"vi-digit-or-beginning-of-line", "vi_digit_or_line_start"},
	{"digit-argument", "vi_digit_argument"},
	// editing
	{"self-insert", "self_insert"},
	{"magic-space", "self_insert"},  // a space; no history expansion on it
	{"backward-delete-char", "delete_backward_char"},
	{"vi-backward-delete-char", "delete_backward_char"},
	{"vi-backward-delete-char", "vi_backward_delete_char"},  // `X`, which cuts
	{"backward-kill-word", "delete_backward_word"},
	{"vi-backward-kill-word", "delete_backward_word"},
	{"backward-kill-line", "unix_line_discard"},
	{"kill-line", "kill_line"},
	{"kill-word", "kill_word"},
	{"kill-whole-line", "kill_whole_line"},
	{"delete-char", "delete_char"},
	{"delete-char-or-list", "delete_char_or_list"},
	{"transpose-chars", "transpose_chars"},
	{"transpose-words", "transpose_words"},
	{"capitalize-word", "capitalize_word"},
	{"up-case-word", "up_case_word"},
	{"down-case-word", "down_case_word"},
	{"push-line", "push_line"},
	{"push-input", "push_line"},
	{"vi-kill-eol", "vi_delete_to_line_end"},
	{"yank", "yank"},
	{"insert-last-word", "insert_last_word"},
	{"copy-prev-shell-word", "copy_previous_shell_word"},
	{"undo", "undo"},
	{"vi-undo-change", "undo"},
	{"redo", "redo"},
	{"vi-delete-char", "vi_delete_char"},
	{"vi-delete", "vi_delete_operator"},
	{"vi-change", "vi_change_operator"},
	{"vi-yank", "vi_yank_operator"},
	{"vi-change-eol", "vi_change_to_line_end"},
	{"vi-yank-whole-line", "vi_yank_line"},
	{"vi-substitute", "vi_substitute_char"},
	{"vi-replace-chars", "vi_replace_char"},
	{"vi-swap-case", "vi_toggle_case"},
	{"vi-put-after", "vi_put_after"},
	{"vi-put-before", "vi_put_before"},
	{"vi-repeat-change", "vi_repeat"},
	// modes
	{"vi-cmd-mode", "vi_command_mode"},
	{"vi-insert", "vi_insert_mode"},
	{"vi-insert-bol", "vi_insert_at_line_start"},
	{"vi-add-next", "vi_append"},
	{"vi-add-eol", "vi_append_at_line_end"},
	{"vi-open-line-below", "vi_open_below"},
	{"vi-open-line-above", "vi_open_above"},
	{"visual-mode", "vi_visual_mode"},
	// the line
	{"accept-line", "accept_line"},
	{"send-break", "cancel_line"},
	{"expand-or-complete", "complete_word"},
	{"complete-word", "complete_word"},
	{"menu-complete", "complete_word"},
	{"reverse-menu-complete", "reverse_menu_complete"},
	{"clear-screen", "clear_screen"},
	{"edit-command-line", "edit_command_line"},
	{"sudo-command-line", "toggle_sudo"},  // oh-my-zsh's
	// zsh-autosuggestions' widgets, which lesh's native suggestion answers
	{"autosuggest-accept", "accept_autosuggestion"},
	{"autosuggest-clear", "dismiss_autosuggestion"},
	{"autosuggest-execute", "execute_autosuggestion"},
};

// The history search's keymap (zsh's `isearch`, lesh's `history`), and the
// `picker` map `zi` keeps: the same actions.
constexpr widget_row kIsearch[] = {
	{"accept-line", "picker_accept_line"},
	{"accept-search", "picker_accept"},
	{"send-break", "picker_cancel"},
	{"self-insert", "picker_self_insert"},
	{"backward-delete-char", "picker_backward_delete_char"},
	{"vi-backward-delete-char", "picker_backward_delete_char"},
	{"delete-char", "picker_delete_char"},
	{"backward-kill-word", "picker_backward_kill_word"},
	{"backward-kill-line", "picker_kill_to_start"},
	{"kill-line", "picker_kill_to_end"},
	{"backward-char", "picker_backward_char"},
	{"forward-char", "picker_forward_char"},
	{"beginning-of-line", "picker_beginning_of_line"},
	{"end-of-line", "picker_end_of_line"},
	{"up-line-or-history", "picker_previous"},
	{"up-history", "picker_previous"},
	{"down-line-or-history", "picker_next"},
	{"down-history", "picker_next"},
};

// The completion menu's (zsh's `menuselect`, lesh's `pager`).
constexpr widget_row kMenu[] = {
	{"accept-line", "pager_accept"},
	{"send-break", "pager_close"},
	{"self-insert", "pager_self_insert"},
	{"backward-delete-char", "pager_backspace"},
	{"vi-backward-delete-char", "pager_backspace"},
	{"menu-complete", "pager_next"},
	{"forward-char", "pager_next"},
	{"vi-forward-char", "pager_next"},
	{"expand-or-complete", "pager_next"},
	{"complete-word", "pager_next"},
	{"reverse-menu-complete", "pager_previous"},
	{"backward-char", "pager_previous"},
	{"vi-backward-char", "pager_previous"},
	{"down-line-or-history", "pager_next_row"},
	{"vi-down-line-or-history", "pager_next_row"},
	{"down-history", "pager_next_row"},
	{"down-line", "pager_next_row"},
	{"up-line-or-history", "pager_previous_row"},
	{"vi-up-line-or-history", "pager_previous_row"},
	{"up-history", "pager_previous_row"},
	{"up-line", "pager_previous_row"},
};

// Every widget zsh 5.9 ships (`zle -la`, 193 names), the contrib functions
// configs bind by name (`up-line-or-beginning-search`, `edit-command-line`),
// and zsh-autosuggestions'. A name here and in no table above is one lesh has
// no equivalent for. Sorted, for the binary search.
constexpr std::string_view kKnown[] = {
	"accept-and-hold", "accept-and-infer-next-history", "accept-and-menu-complete",
	"accept-line", "accept-line-and-down-history", "accept-search", "argument-base",
	"auto-suffix-remove", "auto-suffix-retain", "autosuggest-accept", "autosuggest-clear",
	"autosuggest-disable", "autosuggest-enable", "autosuggest-execute", "autosuggest-fetch",
	"autosuggest-toggle", "backward-char", "backward-delete-char", "backward-delete-word",
	"backward-kill-line", "backward-kill-word", "backward-word", "beep",
	"beginning-of-buffer-or-history", "beginning-of-history", "beginning-of-line",
	"beginning-of-line-hist", "bracketed-paste", "capitalize-word", "clear-screen",
	"complete-word", "copy-prev-shell-word", "copy-prev-word", "copy-region-as-kill",
	"deactivate-region", "delete-char", "delete-char-or-list", "delete-word",
	"describe-key-briefly", "digit-argument", "down-case-word", "down-history", "down-line",
	"down-line-or-beginning-search", "down-line-or-history", "down-line-or-search",
	"edit-command-line", "emacs-backward-word", "emacs-forward-word",
	"end-of-buffer-or-history", "end-of-history", "end-of-line", "end-of-line-hist",
	"end-of-list", "exchange-point-and-mark", "execute-last-named-cmd", "execute-named-cmd",
	"expand-cmd-path", "expand-history", "expand-or-complete", "expand-or-complete-prefix",
	"expand-word", "forward-char", "forward-word", "get-line", "gosmacs-transpose-chars",
	"history-beginning-search-backward", "history-beginning-search-forward",
	"history-incremental-pattern-search-backward",
	"history-incremental-pattern-search-forward", "history-incremental-search-backward",
	"history-incremental-search-forward", "history-search-backward",
	"history-search-forward", "infer-next-history", "insert-last-word", "kill-buffer",
	"kill-line", "kill-region", "kill-whole-line", "kill-word", "list-choices",
	"list-expand", "magic-space", "menu-complete", "menu-expand-or-complete",
	"neg-argument", "overwrite-mode", "pound-insert", "push-input", "push-line",
	"push-line-or-edit", "put-replace-selection", "quote-line", "quote-region",
	"quoted-insert", "read-command", "recursive-edit", "redisplay", "redo", "reset-prompt",
	"reverse-menu-complete", "run-help", "select-a-blank-word", "select-a-shell-word",
	"select-a-word", "select-in-blank-word", "select-in-shell-word", "select-in-word",
	"self-insert", "self-insert-unmeta", "send-break", "set-local-history",
	"set-mark-command", "spell-word", "split-undo", "sudo-command-line", "transpose-chars", "transpose-words",
	"undefined-key", "undo", "universal-argument", "up-case-word", "up-history", "up-line",
	"up-line-or-beginning-search", "up-line-or-history", "up-line-or-search", "vi-add-eol",
	"vi-add-next", "vi-backward-blank-word", "vi-backward-blank-word-end",
	"vi-backward-char", "vi-backward-delete-char", "vi-backward-kill-word",
	"vi-backward-word", "vi-backward-word-end", "vi-beginning-of-line",
	"vi-caps-lock-panic", "vi-change", "vi-change-eol", "vi-change-whole-line",
	"vi-cmd-mode", "vi-delete", "vi-delete-char", "vi-digit-or-beginning-of-line",
	"vi-down-case", "vi-down-line-or-history", "vi-end-of-line", "vi-fetch-history",
	"vi-find-next-char", "vi-find-next-char-skip", "vi-find-prev-char",
	"vi-find-prev-char-skip", "vi-first-non-blank", "vi-forward-blank-word",
	"vi-forward-blank-word-end", "vi-forward-char", "vi-forward-word", "vi-forward-word-end",
	"vi-goto-column", "vi-goto-mark", "vi-goto-mark-line", "vi-history-search-backward",
	"vi-history-search-forward", "vi-indent", "vi-insert", "vi-insert-bol", "vi-join",
	"vi-kill-eol", "vi-kill-line", "vi-match-bracket", "vi-open-line-above",
	"vi-open-line-below", "vi-oper-swap-case", "vi-pound-insert", "vi-put-after",
	"vi-put-before", "vi-quoted-insert", "vi-repeat-change", "vi-repeat-find",
	"vi-repeat-search", "vi-replace", "vi-replace-chars", "vi-rev-repeat-find",
	"vi-rev-repeat-search", "vi-set-buffer", "vi-set-mark", "vi-substitute", "vi-swap-case",
	"vi-undo-change", "vi-unindent", "vi-up-case", "vi-up-line-or-history", "vi-yank",
	"vi-yank-eol", "vi-yank-whole-line", "visual-line-mode", "visual-mode",
	"what-cursor-position", "where-is", "which-command", "yank", "yank-pop",
};

static_assert(std::is_sorted(std::begin(kKnown), std::end(kKnown)),
              "kKnown is binary-searched");

// Actions of lesh's own that do in their keymap what zsh's widget does there.
constexpr widget_row kListed[] = {
	{"select-in-word", "vi_object_inner_word"},
	{"select-in-blank-word", "vi_object_inner_blank_word"},
	{"select-a-word", "vi_object_a_word"},
	{"select-a-blank-word", "vi_object_a_blank_word"},
	{"down-line", "vi_line_down"},
	{"up-line", "vi_line_up"},
	{"vi-forward-word", "vi_word_next"},
	{"vi-forward-word-end", "vi_word_end"},
	{"vi-forward-blank-word", "vi_blank_word_next"},
	{"vi-forward-blank-word-end", "vi_blank_word_end"},
	{"vi-cmd-mode", "vi_normal_reset"},
	{"deactivate-region", "vi_visual_exit"},
	{"exchange-point-and-mark", "vi_visual_swap_ends"},
	{"vi-delete", "vi_visual_delete"},
	{"vi-change", "vi_visual_change"},
	{"vi-yank", "vi_visual_yank"},
	{"forward-char", "forward_char"},
	{"forward-word", "forward_word"},
};
struct table_view {
	const widget_row* rows;
	std::size_t size;
};

[[nodiscard]] constexpr table_view table_of(family in) noexcept {
	switch (in) {
	case family::isearch: return {kIsearch, std::size(kIsearch)};
	case family::menu: return {kMenu, std::size(kMenu)};
	case family::line: break;
	}
	return {kLine, std::size(kLine)};
}

} // namespace

widget_answer widget(std::string_view name, family in) noexcept {
	if (name.starts_with('.'))
		name.remove_prefix(1);
	if (name == "undefined-key")
		return {widget_answer::kind::unbind, {}};
	const table_view table = table_of(in);
	for (std::size_t i = 0; i < table.size; ++i)
		if (table.rows[i].widget == name)
			return {widget_answer::kind::mapped, table.rows[i].action};
	if (std::binary_search(std::begin(kKnown), std::end(kKnown), name))
		return {widget_answer::kind::unmapped, {}};
	return {widget_answer::kind::unknown, {}};
}

std::string_view listed_widget(std::string_view action, family in) noexcept {
	if (const std::string_view widget = widget_for(action, in); !widget.empty())
		return widget;
	for (const widget_row& row : kListed)
		if (row.action == action)
			return row.widget;
	return {};
}

key_widget key_widget_of(std::string_view action) noexcept {
	key_widget out;
	for (const widget_row& row : kLine) {
		if (row.action != action)
			continue;
		if (out.plain.empty())
			out.plain = row.widget;
		if (out.vi.empty() && row.widget.starts_with("vi-"))
			out.vi = row.widget;
	}
	if (out.plain.empty())
		out.plain = listed_widget(action, family::line);
	if (out.vi.empty())
		out.vi = out.plain;
	return out;
}

std::size_t actions_of(std::string_view widget, std::span<std::string_view> out) noexcept {
	std::size_t n = 0;
	const auto add = [&](std::span<const widget_row> rows) {
		for (const widget_row& row : rows)
			if (row.widget == widget && n < out.size())
				out[n++] = row.action;
	};
	add(kLine);
	add(kListed);
	return n;
}

std::string_view widget_for(std::string_view action, family in) noexcept {
	const table_view table = table_of(in);
	for (std::size_t i = 0; i < table.size; ++i)
		if (table.rows[i].action == action)
			return table.rows[i].widget;
	return {};
}

std::size_t widget_rows(family in, const widget_row*& rows) noexcept {
	const table_view table = table_of(in);
	rows = table.rows;
	return table.size;
}

std::size_t known_widgets(const std::string_view*& names) noexcept {
	names = kKnown;
	return std::size(kKnown);
}

} // namespace lesh::runtime::zle
