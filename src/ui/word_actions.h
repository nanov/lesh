#pragma once

// WHAT A FEW ZSH KEYS DO TO THE LINE (#418), as text in and text out: `insert-last-word`
// (Alt-.) and `copy-prev-shell-word` (Alt-m in oh-my-zsh). A word is the shell's
// here, `"a b"` and `$(date +%s)` being one each, so this is the session's and
// not the editor's. The actions are in session.cpp.

#include "leshtl/small_string.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

// The word of `entry` that `insert-last-word` takes with a count of `count`:
// 1 is the last word, 2 the one before it, 0 the first, -1 the second. An
// operator is a word, as in zsh. False when there is no such word.
[[nodiscard]] bool history_word(std::string_view entry, std::int64_t count, tl::small_string& out);

// The word of `line` before `cursor`, the `count`-th going back: the one the
// cursor is at the end of, or the one before when it is inside a word. The first
// word for a cursor with none before it. Operators right before the cursor are
// passed over. False when there is no such word.
[[nodiscard]] bool previous_shell_word(std::string_view line, std::size_t cursor,
                                       std::int64_t count, tl::small_string& out);

// oh-my-zsh's sudo key: `line` with `sudo` before it, or without it when it is
// there. A line that edits a file with `editor` (`$EDITOR`'s words) becomes
// `sudo -e` and the file, and comes back. `alias` is what the line's first word
// stands for, or empty. Blanks at the start stay. `cursor` moves with its text.
void toggle_sudo(std::string_view line, std::string_view editor, std::string_view alias,
                 tl::small_string& out, std::size_t& cursor);
// The first word of `line` as `toggle_sudo` takes it.
[[nodiscard]] std::string_view first_word(std::string_view line) noexcept;

} // namespace lesh::ui
