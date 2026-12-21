#pragma once

// THE TERMINAL'S SHELL INTEGRATION (#405), as bytes. The loop decides when
// (ui/loop.cpp); this file decides what, and appends it to a buffer the loop
// was going to write anyway, so no mark costs a write of its own.
//
// THE CONTRACT is Ghostty's zsh integration, which Rex and Nex inherit by
// embedding libghostty, and which kitty and WezTerm read too:
//
//   OSC 133;A;cl=line   the prompt starts        (leshper/semantic_marks.h,
//   OSC 133;P;k=s       a later prompt line       written among the frame's
//   OSC 133;B           the input starts          cells by the blitter)
//   OSC 133;C           a command starts: after accept, before it runs
//   OSC 133;D[;status]  it finished; bare when nothing ran
//   OSC 7;file://HOST/PATH   the working directory
//   OSC 2;TEXT          the title
//   CSI n q             the cursor's shape (DECSCUSR)
//
// Every OSC ends in BEL, as Ghostty's integration writes them. Text that
// came from outside the shell's control - a directory name, a command line,
// the host name - has its control bytes taken out, so nothing in it can end
// the sequence early or start another one.

#include "leshtl/small_string.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::terminal_integration {

// OSC 133;C.
void append_command_start(tl::small_string& out);

// OSC 133;D;status, or a bare OSC 133;D when no command ran since the last
// prompt (an empty line, a Ctrl-C at the prompt, the first prompt).
void append_command_end(tl::small_string& out, bool ran, int status);

// OSC 7 in the `file://` form: `file://` HOST PATH, the path percent-encoded
// (RFC 8089) and the host's and path's control bytes dropped.
//
// WHY `file://` AND NOT `kitty-shell-cwd://`. Ghostty accepts both and decodes
// `file://`'s percent escapes; WezTerm parses the URL and turns a `file:`
// one into a path, and has no case for kitty's scheme; kitty, iTerm2,
// Terminal.app and VTE read `file://`. `kitty-shell-cwd://` exists so a
// shell script need not percent-encode; lesh can, so it takes the form
// every one of them reads. An empty path writes nothing.
void append_cwd(tl::small_string& out, std::string_view host, std::string_view path);

// OSC 2;text, the text's control bytes dropped (a newline or a tab becomes a
// space), at most `kTitleBytes` bytes and never a UTF-8 sequence cut in half.
inline constexpr std::size_t kTitleBytes = 256;
void append_title(tl::small_string& out, std::string_view text);

// The prompt's title: the directory as Ghostty's zsh writes it,
// `%(4~|…/%3~|%~)` - `$HOME` as `~`, and past three components below the
// root or `~`, an ellipsis and the last three.
void append_directory_title(tl::small_string& out, std::string_view pwd, std::string_view home);

// DECSCUSR. `block` is vi command mode's shape and a bar every other; `steady`
// picks the non-blinking ones (2 and 6) over the blinking (1 and 5). The
// number is what the loop remembers to tell a change from a repeat.
[[nodiscard]] std::uint8_t cursor_shape(bool block, bool steady) noexcept;
// CSI n q; 0 is the terminal's own default shape.
void append_cursor_shape(tl::small_string& out, std::uint8_t shape);

} // namespace lesh::ui::terminal_integration
