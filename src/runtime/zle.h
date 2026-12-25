#pragma once

// zsh's line-editor vocabulary, as data (#369, #298).
//
// `bindkey` and `zle` speak zsh: key sequences are BYTE strings in zsh's own
// escape syntax (`^X`, `\e`, `\C-x`, `\M-x`, `\033`), keymaps are zsh's names
// (`main`, `viins`, `vicmd`, `isearch`, `menuselect`), and widgets are zsh's
// names (`backward-kill-word`). lesh's editor speaks none of it: its keys are
// decoded key events, its keymaps and actions are snake_case. This file is the
// translation, and only data and pure string work - no keymap, no editor - so
// the runtime can hold it without linking the editor, and `bind` (#298) reads
// the same widget table `bindkey` does.
//
// EVERY NAME IS RESOLVED AT BIND TIME. A widget name becomes an action name
// here, the key string becomes bytes here and key events in the console; what
// the keymap holds is exactly what `bind` would have written. A keypress never
// looks a zsh name up.

#include "leshtl/small_string.h"

#include <cstddef>
#include <span>
#include <string_view>

namespace lesh::runtime::zle {

// ---------------------------------------------------------------------------
// Key sequences
// ---------------------------------------------------------------------------

// zsh's bindkey key-string syntax, read into the bytes it stands for (zsh's
// `getkeystring` with GETKEYS_BINDKEY):
//
//   ^X           the control character: `^A` is 0x01, `^[` ESC, `^?` DEL
//   \C-x         the same, spelled the other way; `\C-?` is DEL
//   \M-x         x with the meta bit set (0x80 | x), as zsh has it
//   \e \E        ESC
//   \a \b \f \n \r \t \v   the C escapes
//   \NNN         up to three octal digits
//   \xNN         up to two hex digits
//   \uNNNN \UNNNNNNNN      a code point, as UTF-8
//   \c           any other character after a backslash is itself
//
// A `^` or `\` with nothing after it is itself. Nothing here can fail: zsh
// refuses only the empty sequence, which is the caller's check.
void parse_keys(std::string_view text, tl::small_string& bytes);

// The bytes, written the way zsh's listing writes them (`bindztrdup`): a byte
// with the high bit as `\M-` and the rest, a control character as `^X`, DEL as
// `^?`, `\` and `^` behind a backslash. Unquoted.
void render_keys(std::string_view bytes, tl::small_string& out);

// `text` in double quotes, with `"`, `$` and the backquote escaped, and a `\`
// doubled only where double quotes would read it - how zsh's listing quotes a
// rendered key and a `-s` string.
void quote(std::string_view text, tl::small_string& out);

// ---------------------------------------------------------------------------
// Keymaps
// ---------------------------------------------------------------------------

// Which family of action a keymap's keys run: the line editor's own, the
// history search's (zsh's `isearch`, lesh's `picker`) or the completion menu's
// (zsh's `menuselect`, lesh's `pager`). A widget name means a different action
// in each: `accept-line` in `isearch` accepts the match.
enum class family : unsigned char { line, isearch, menu };

// zsh's name for lesh's keymap `lesh_name`, or empty when it has none
// (`vi_find_char`, a keymap `bindkey -N` made).
[[nodiscard]] std::string_view zsh_keymap_name(std::string_view lesh_name) noexcept;

// lesh's keymap for zsh's name `zsh_name`, or empty when zsh has no such name
// lesh can serve. `main` is not answered here: it follows `set -o vi`, which is
// the caller's to read.
[[nodiscard]] std::string_view lesh_keymap_name(std::string_view zsh_name) noexcept;

// The family a lesh keymap's keys belong to.
[[nodiscard]] family family_of(std::string_view lesh_keymap) noexcept;

// ---------------------------------------------------------------------------
// Widgets
// ---------------------------------------------------------------------------

struct widget_answer {
	enum class kind : unsigned char {
		mapped,     // `action` is the lesh action the widget is
		unbind,     // `undefined-key`: binding it removes the binding
		unmapped,   // a zsh widget lesh has no equivalent for
		unknown,    // not a name zsh ships
	};
	kind what = kind::unknown;
	std::string_view action;
};

// What zsh's widget `name` is in a keymap of `in`. A leading `.` (zsh's name
// for the builtin a user widget may shadow) is ignored.
[[nodiscard]] widget_answer widget(std::string_view name, family in) noexcept;

// zsh's name for lesh's action `action` in a keymap of `in` - the first row of
// the table that maps to it - or empty when no widget is it.
[[nodiscard]] std::string_view widget_for(std::string_view action, family in) noexcept;
// The same for a listing, which also names what lesh does its own way.
[[nodiscard]] std::string_view listed_widget(std::string_view action, family in) noexcept;

// The widget a key running `action` runs in zsh (#488), where several are one
// action of lesh's: Backspace is `backward-delete-char`, and
// `vi-backward-delete-char` in a keymap of vi's. Empty for an action zsh has no
// name for.
struct key_widget {
	std::string_view plain;
	std::string_view vi;
};
[[nodiscard]] key_widget key_widget_of(std::string_view action) noexcept;
// The line editor's actions that are `widget`, into `out`; how many.
[[nodiscard]] std::size_t actions_of(std::string_view widget,
                                     std::span<std::string_view> out) noexcept;

// The table, for the tests: every row of family `in`'s table, and every name
// that is a zsh widget lesh leaves unmapped.
struct widget_row {
	std::string_view widget;
	std::string_view action;
};
[[nodiscard]] std::size_t widget_rows(family in, const widget_row*& rows) noexcept;
[[nodiscard]] std::size_t known_widgets(const std::string_view*& names) noexcept;

} // namespace lesh::runtime::zle
