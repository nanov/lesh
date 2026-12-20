#pragma once

// THE BANNER: the owner's art, one 24-bit colour per line, printed by
// `lesh --banner`, `lesh.banner()` and, when `lesh.opt.banner` is true, once
// before an interactive session's first prompt. All three call `write_banner`
// and print the best the output supports; there is no forced mode. The tests
// reach all three outputs through `render_banner` with an explicit depth.
//
// HERE, beside the blitter, because all three doors reach this library and
// the 256-colour downmap lives here: `lesh_lua` and `lesh_ui` both link
// `lesh_leshper`, and `lesh_lua` does not link `lesh_ui`. Nothing here
// allocates; the bytes go into a stack buffer.

#include "leshper/blit.h"

#include <cstddef>

namespace lesh::leshper {

// Plain when `is_tty` is false or the capabilities say monochrome (NO_COLOR
// set, TERM unset or dumb); else their depth - truecolor where COLORTERM says
// so, the nearest 256 colours below it.
[[nodiscard]] constexpr color_depth banner_depth(bool is_tty, terminal_capabilities caps) noexcept {
	return is_tty ? caps.colors : color_depth::monochrome;
}

// Enough for the colour banner at any depth.
inline constexpr std::size_t kBannerCapacity = 2048;

// Writes the banner at `depth` into `out` and answers its length, every line
// ending in `\n`. Truecolor is `ESC[38;2;R;G;Bm` + text + `ESC[0m`, 256
// colours the nearest `ESC[38;5;Nm`, monochrome the text alone. Answers 0
// when `capacity` is too small.
[[nodiscard]] std::size_t render_banner(color_depth depth, char* out,
                                        std::size_t capacity) noexcept;

// THE ONE DOOR: renders at `banner_depth(isatty(fd), caps)` and writes the
// bytes to `fd`. False on a write error.
bool write_banner(int fd, terminal_capabilities caps) noexcept;

} // namespace lesh::leshper
