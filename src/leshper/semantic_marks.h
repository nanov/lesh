#pragma once

// THE SEMANTIC PROMPT MARKS (#405): where in a frame the terminal is told
// "a prompt starts here", "a continuation line of it starts here" and "the
// input starts here" - OSC 133 A, P and B, the contract Ghostty, kitty,
// WezTerm, Rex and Nex read to jump between prompts, select a command's
// output, move the cursor on a click and redraw the prompt on a resize.
//
// THE LAYOUT DECIDES WHERE, THE BLITTER WRITES THEM. The walk is the only
// thing that knows where the prompt ends once its width, its line breaks and
// the wrap have had their say, so it records each mark's cell; the blitter
// writes a mark's bytes immediately before the cell it names, on a REPAINT
// only, so the terminal tags every cell after it as prompt or input. A diff
// writes no mark: the terminal is already in the input state the last
// repaint left it in, and a frame whose prompt changed is painted whole
// (ui/loop.cpp).
//
// A FIXED ARRAY, so a frame grows nothing for its marks: one per prompt line
// and two per buffer line. A buffer with more lines than fit keeps the first
// ones marked and the rest unmarked, which costs a terminal the jump target
// of a line nobody jumps to.

#include <array>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

enum class semantic_mark_kind : std::uint8_t {
	prompt_start,         // OSC 133;P;k=i then OSC 133;A;redraw=last;cl=line;aid=PID
	prompt_continuation,  // OSC 133;P;k=s - a later line of the prompt, or a PS2 line
	input_start,          // OSC 133;B - the first cell after a prompt
};

// The bytes of each mark, BEL-terminated, in the form Ghostty's bash
// integration writes them. A prompt start is two sequences: `P;k=i` names the
// line the input is typed on, then A carries `redraw=last` (the terminal may
// clear the prompt's last line on a resize, since the shell repaints it),
// `cl=line` (a click on the input line moves the cursor) and `aid=` the
// shell's pid, which `semantic_marks::aid` holds as text. A prompt start's
// bytes are the head, the aid and the tail; with no aid the A carries none.
inline constexpr std::string_view prompt_start_head = "\x1b]133;P;k=i\a\x1b]133;A;redraw=last;cl=line";
inline constexpr std::string_view aid_key = ";aid=";

[[nodiscard]] constexpr std::string_view semantic_mark_bytes(semantic_mark_kind kind) noexcept {
	switch (kind) {
		case semantic_mark_kind::prompt_start:
			return prompt_start_head;  // then `;aid=PID` and BEL: see the blitter
		case semantic_mark_kind::prompt_continuation:
			return "\x1b]133;P;k=s\a";
		case semantic_mark_kind::input_start:
			return "\x1b]133;B\a";
	}
	return {};
}

struct semantic_mark {
	std::uint16_t row = 0;
	std::uint16_t column = 0;
	semantic_mark_kind kind = semantic_mark_kind::prompt_start;
	friend constexpr bool operator==(const semantic_mark&, const semantic_mark&) noexcept = default;
};

// In row-major order, which is the order the walk produces them and the order
// the blitter consumes them.
struct semantic_marks {
	static constexpr std::size_t most = 32;
	std::array<semantic_mark, most> at{};
	std::uint8_t count = 0;
	// The A mark's `aid`: the shell's pid in decimal, from
	// `layout_input::mark_aid`. Borrowed; empty writes no `aid=`.
	std::string_view aid{};

	void add(std::uint16_t row, std::uint16_t column, semantic_mark_kind kind) noexcept {
		if (count < most)
			at[count++] = semantic_mark{row, column, kind};
	}
	void clear() noexcept { count = 0; }
	[[nodiscard]] bool empty() const noexcept { return count == 0; }

	// The layout's double buffer trades these every repaint: only the entries
	// either side uses, so a frame with no marks pays two byte swaps.
	friend void swap(semantic_marks& a, semantic_marks& b) noexcept {
		const std::uint8_t used = a.count > b.count ? a.count : b.count;
		for (std::uint8_t i = 0; i < used; ++i) {
			const semantic_mark held = a.at[i];
			a.at[i] = b.at[i];
			b.at[i] = held;
		}
		const std::uint8_t held = a.count;
		a.count = b.count;
		b.count = held;
		const std::string_view aid = a.aid;
		a.aid = b.aid;
		b.aid = aid;
	}

	friend bool operator==(const semantic_marks& a, const semantic_marks& b) noexcept {
		if (a.count != b.count)
			return false;
		for (std::uint8_t i = 0; i < a.count; ++i)
			if (!(a.at[i] == b.at[i]))
				return false;
		return true;
	}
};

} // namespace lesh::leshper
