#include "leshper/blit.h"

#include "substrate/assert.h"
#include "substrate/hyperlink.h"
#include "leshtl/small_string.h"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace lesh::leshper {

namespace {

void append_uint(tl::small_string& out, unsigned value) {
	char digits[8];
	int written = 0;
	do {
		digits[written++] = static_cast<char>('0' + value % 10);
		value /= 10;
	} while (value != 0);
	while (written > 0)
		out.push_back(digits[--written]);
}

// THE LINKS OF ONE ROW (OSC 8, #410), in the surface's order: which link a
// written cell opens. A row of a linked popup holds one; the fixed array is
// far more than a row can show, and a link past it is drawn as text.
struct row_links {
	static constexpr std::size_t most = 32;
	std::uint16_t index[most];
	std::uint8_t count = 0;

	row_links() noexcept = default;
	row_links(const surface& from, std::uint16_t row) noexcept {
		for (std::size_t i = 0; i < from.link_count() && count < most; ++i)
			if (from.link(i).row == row)
				index[count++] = static_cast<std::uint16_t>(i);
	}

	// The link over `column`, or -1.
	[[nodiscard]] int at(const surface& from, std::uint16_t column) const noexcept {
		for (std::uint8_t i = 0; i < count; ++i) {
			const cell_link& one = from.link(index[i]);
			if (column >= one.begin && column < one.end)
				return index[i];
		}
		return -1;
	}
};

// Whether `row`'s links differ between the two pictures, and the columns
// either set covers, [low, high): the cells a diff must rewrite so each one
// carries the link it is meant to.
bool row_links_differ(const surface& previous, const surface& desired, std::uint16_t row,
                      int& low, int& high) noexcept {
	const row_links was{previous, row};
	const row_links now{desired, row};
	bool differ = was.count != now.count;
	for (std::uint8_t i = 0; !differ && i < now.count; ++i)
		differ = !surface::same_link(previous, previous.link(was.index[i]), desired,
		                             desired.link(now.index[i]));
	if (!differ)
		return false;
	low = 0x10000;
	high = 0;
	for (std::uint8_t i = 0; i < was.count; ++i) {
		low = std::min<int>(low, previous.link(was.index[i]).begin);
		high = std::max<int>(high, previous.link(was.index[i]).end);
	}
	for (std::uint8_t i = 0; i < now.count; ++i) {
		low = std::min<int>(low, desired.link(now.index[i]).begin);
		high = std::max<int>(high, desired.link(now.index[i]).end);
	}
	return high > low;
}

// The link state while one row's cells are written: `open` is the link the
// terminal holds, and `before` switches it for the cell about to be written.
struct link_pen {
	const surface& from;
	tl::small_string& out;
	int open = -1;

	void before(const row_links& links, std::uint16_t column) {
		const int want = links.at(from, column);
		if (want == open)
			return;
		if (open >= 0)
			hyperlink::append_close(out);
		if (want >= 0)
			hyperlink::append_open(out, from.link_uri(from.link(static_cast<std::size_t>(want))));
		open = want;
	}
	void close() {
		if (open >= 0)
			hyperlink::append_close(out);
		open = -1;
	}
};

// The terminal, as the blitter believes it to be while a single update is
// being built: where the cursor is, and what SGR state is in force.
//
// Both are derivable from the bytes already emitted, which is why this is a
// local of one call and not a member of the blitter. A member would be a
// second model of the terminal living beside the caller's `previous` surface,
// and two models of one terminal is how a renderer ends up with a `s_reset`.
//
// THE RIGHT EDGE, which is most of what this class is about (#112, #189).
// Writing a glyph into the last column does NOT move the cursor to the next
// row; it leaves the terminal in PENDING WRAP, holding the cursor on the last
// column and the decision until the next glyph arrives. Three rules follow,
// and each of them is a bug somebody else already had:
//
//   1. MOVING resolves the ambiguity with `\r`, always. After it the cursor is
//      at column zero of THIS row whatever the terminal was thinking, and the
//      row above stays a HARD line - a line of its own, which a resize will not
//      rewrap. `move_to` and `move_to_frame_top` are the two movers.
//
//   2. WRITING THROUGH the wrap is how a SOFT row is reached, and the only way:
//      the next glyph, emitted with no positioning at all, lands at column zero
//      of the next row AND tells the terminal the two rows are one logical line.
//      `wrap_through` is that - it emits nothing and only says where the next
//      `put` will land. Anything else here, `\r` included, cancels the wrap and
//      makes the soft row hard, which is the defect #189 is about.
//
//   3. ERASING WHILE A WRAP IS PENDING IS FORBIDDEN. The cursor is still ON the
//      last column, so `ESC[K` eats the glyph just written (fish's screen.rs,
//      zsh's "clearing eol would be evil") and `ESC[J` eats it and the rows
//      below (fish #6951). There is nothing between the cursor and the end of
//      that line to erase anyway, so the erase is skipped rather than reordered.
class emitter {
public:
	// `established` is the deepest row the terminal is KNOWN to be showing of
	// this frame (#231) - rows `0..established` exist on screen; anything below
	// them does not, yet. The distinction decides which byte moves down.
	emitter(tl::small_string& out, const cluster_pool& pool, terminal_capabilities caps,
	        cursor_placement start, std::uint16_t columns,
	        std::uint16_t established) noexcept
	    : _out(out), _pool(pool), _caps(caps), _row(start.row), _column(start.column),
	      _columns(columns), _established(established) {}

	void move_to(std::uint16_t row, std::uint16_t column) {
		if (_row == row && _column == column && !_wrap_pending)
			return;

		// `\r` first, always, when the column is not already known to be zero.
		// It is the one sequence that resolves the pending-wrap ambiguity a
		// glyph in the last column leaves behind: after it the cursor is at
		// column zero of THIS row, whatever the terminal was thinking.
		if (_column != 0 || _wrap_pending) {
			_out.push_back('\r');
			_column = 0;
			_wrap_pending = false;
		}
		if (row < _row) {
			_out.append("\x1b[");
			append_uint(_out, static_cast<unsigned>(_row - row));
			_out.push_back('A');
		} else if (row > _row) {
			// DOWN IN TWO STEPS, BECAUSE THE TWO BYTES DO DIFFERENT THINGS (#231).
			// ESC[nB moves between rows the screen already shows and CANNOT
			// CREATE ONE: issued on the screen's last row it clamps, the paint
			// lands a row higher than the bookkeeping says, and the growth
			// overwrites the input line - which is exactly the menu-too-high
			// defect. `\n` is the byte that CAN create a row: on the last row it
			// scrolls, and a scroll moves the frame AND the cursor together, so
			// every relative move after it is computed from geometry that is
			// still true. So: ESC[B down to the deepest established row, then one
			// `\n` per row that has to be brought into existence. When the rows
			// beyond `_established` happen to exist after all - a caller that
			// under-reported the frame it is replacing - `\n` is an ordinary
			// one-row move and nothing scrolls, which is why under-reporting is
			// safe and over-reporting is the bug this fixes.
			//
			// The column after `\n` is wherever it was; here it is zero - either
			// the `\r` above just went there, or `_column` was already zero and
			// stayed put, LF moving rows and never columns. (The editor's raw
			// mode leaves `c_oflag` alone, so ONLCR is live and the wire may
			// carry `\r\n` - which lands at column zero all the same.)
			const std::uint16_t by_moving = std::min(row, _established);
			if (by_moving > _row) {
				_out.append("\x1b[");
				append_uint(_out, static_cast<unsigned>(by_moving - _row));
				_out.push_back('B');
			}
			for (std::uint16_t made = std::max(by_moving, _row); made < row; ++made)
				_out.push_back('\n');
			if (row > _established)
				_established = row;
		}
		_row = row;
		if (column > 0) {
			_out.append("\x1b[");
			append_uint(_out, static_cast<unsigned>(column));
			_out.push_back('C');
		}
		_column = column;
	}

	void put(const cell& one) {
		set_pen(one.pen);
		std::string_view bytes = _pool.cluster_of(one.glyph);
		if (bytes.empty())
			bytes = " ";  // a continuation cell has no glyph and should not reach here
		_out.append(bytes);
		_column = static_cast<std::uint16_t>(_column + one.width);
		if (_column >= _columns) {
			// The terminal is now in pending wrap, or has already wrapped, and
			// which one is not knowable from here. The next move starts with \r.
			_column = _columns;
			_wrap_pending = true;
		}
	}

	// Whether the terminal is holding a pending wrap at the end of `row` - the
	// last glyph emitted landed in that row's last column, and the next one will
	// fall through to the row below it.
	[[nodiscard]] bool pending_wrap_at(std::uint16_t row) const noexcept {
		return _wrap_pending && _row == row;
	}

	// WRITE THROUGH THE WRAP (#189), and note that it emits nothing: the next
	// `put` IS the move. The terminal is holding a pending wrap, so the glyph
	// that comes next lands at column zero of `row` on its own - and, unlike
	// every `\r`-led move, leaves the row above marked as SOFT-WRAPPED, which is
	// what makes the terminal's picture of the frame agree with the layout's
	// when the window is resized.
	//
	// The caller owes one glyph after this. Erasing instead would erase the row
	// ABOVE (see the class comment, rule 3), and moving instead would cancel the
	// wrap - either way the write-through is off by a row.
	void wrap_through(std::uint16_t row) {
		LESH_ASSERT(_wrap_pending && static_cast<std::uint16_t>(_row + 1) == row);
		_row = row;
		_column = 0;
		_wrap_pending = false;
		// A wrap CREATES its row exactly as `\n` does (#231): on the screen's
		// last row the glyph that spends the wrap scrolls, frame and cursor
		// together, so the row is real from here on and ESC[B may reach it.
		if (row > _established)
			_established = row;
	}

	// Erase from the cursor to the end of the line. The pen goes back to
	// default first: with background-colour erase, ESC[K paints the erased span
	// in whatever background is in force, and the span is meant to be blank.
	void clear_to_end_of_line() {
		// Class comment, rule 3: the span is empty and the erase would eat the
		// last column instead.
		if (_wrap_pending)
			return;
		reset_pen();
		_out.append("\x1b[K");
	}

	// Erase from the cursor to the end of the SCREEN, and for ESC[K's reason:
	// background-colour erase would paint the span in whatever background is in
	// force, and the span is meant to be blank.
	void clear_to_end_of_screen() {
		// Rule 3 again, and here the erase cannot simply be skipped - it is the
		// whole point of the call - so the wrap is resolved first. `paint_from`,
		// the only caller today, has just done that in `move_to_frame_top`; the
		// rule is in the code rather than in that call's comment because an
		// erase reached with a wrap pending is fish #6951 and costs a row.
		if (_wrap_pending) {
			_out.push_back('\r');
			_column = 0;
			_wrap_pending = false;
		}
		reset_pen();
		_out.append("\x1b[J");
	}

	// Up to the top-left of the frame the terminal is showing, from wherever the
	// last frame left the cursor (#185). Not `move_to`: that one moves within
	// the surface being emitted, whose row zero is where this lands, so it has
	// nothing to say about a frame that is not on screen yet.
	//
	// `\r` UNCONDITIONALLY, before the count. It is the only sequence that
	// resolves the pending-wrap ambiguity a glyph in the last column leaves
	// behind, and after a resize the terminal's own reflow means even the
	// column this class thinks it is in is not knowable from here.
	void move_to_frame_top(std::uint16_t rows_above) {
		_out.push_back('\r');
		_column = 0;
		_wrap_pending = false;
		if (rows_above > 0) {
			_out.append("\x1b[");
			append_uint(_out, rows_above);
			_out.push_back('A');
		}
		_row = 0;
	}

	void reset_pen() {
		if (_pen == style{})
			return;
		_out.append("\x1b[0m");
		_pen = style{};
	}

private:
	// What the terminal can actually show, given its capabilities. Doing this
	// once, here, is what lets the pen comparison stay a plain equality: on a
	// monochrome terminal two cells that differ only in colour resolve to the
	// same pen and emit nothing between them.
	[[nodiscard]] style resolved(const style& raw) const noexcept {
		style out = raw;
		if (_caps.colors == color_depth::monochrome) {
			out.fg = color::of_default();
			out.bg = color::of_default();
		}
		if (!_caps.undercurl && has(out.attrs, attribute::undercurl))
			out.attrs = (out.attrs & ~attribute::undercurl) | attribute::underline;
		return out;
	}

	// One SGR sequence, `ESC[` through `m`, built on the stack (#395). The
	// longest one `change_into` can write - the off-switches, the attributes and
	// two truecolour colours - is under seventy bytes, and building in place
	// keeps a style switch off the heap and costs the output one append.
	class sgr_sequence {
	public:
		sgr_sequence() noexcept {
			_bytes[0] = '\x1b';
			_bytes[1] = '[';
		}

		void add(unsigned value) noexcept {
			separate();
			LESH_ASSERT(value < 1000);
			if (value >= 100)
				_bytes[_size++] = static_cast<char>('0' + value / 100);
			if (value >= 10)
				_bytes[_size++] = static_cast<char>('0' + value / 10 % 10);
			_bytes[_size++] = static_cast<char>('0' + value % 10);
		}
		void add(std::string_view text) noexcept {
			separate();
			std::memcpy(_bytes + _size, text.data(), text.size());
			_size = static_cast<std::uint8_t>(_size + text.size());
		}

		[[nodiscard]] bool empty() const noexcept { return _size == PREFIX; }
		// The bytes the finished sequence will be, `m` included.
		[[nodiscard]] std::size_t length() const noexcept { return _size + 1u; }
		void append_to(tl::small_string& out) noexcept {
			_bytes[_size] = 'm';
			out.append(_bytes, _size + 1u);
		}

	private:
		static constexpr std::uint8_t PREFIX = 2;
		void separate() noexcept {
			LESH_ASSERT(_size + 18u < sizeof _bytes);  // room for `;38;2;255;255;255`
			if (_size > PREFIX)
				_bytes[_size++] = ';';
		}

		char _bytes[96];
		std::uint8_t _size = PREFIX;
	};

	void add_color(sgr_sequence& params, bool foreground, color which) const {
		const unsigned base = foreground ? 30u : 40u;
		switch (which.kind) {
			case color_kind::terminal_default:
				params.add(base + 9);  // 39 / 49
				break;
			case color_kind::indexed:
				// Already a palette slot. Never rewritten: the user may have
				// redefined it, and resolving it to RGB would replace their
				// choice with ours.
				params.add(base + 8);
				params.add(5u);
				params.add(which.index);
				break;
			case color_kind::truecolor:
				params.add(base + 8);
				if (_caps.colors == color_depth::truecolor) {
					params.add(2u);
					params.add(which.r);
					params.add(which.g);
					params.add(which.b);
				} else {
					params.add(5u);
					params.add(quantize_to_256(which.r, which.g, which.b));
				}
				break;
		}
	}

	// The underline as the terminal holds it: ONE state, not two bits. `4`
	// replaces a curl and `4:3` replaces a plain line, so moving between them
	// needs no `24` first; `resolved` has already folded the curl into a plain
	// line where the terminal has none.
	[[nodiscard]] static unsigned underline_level(attribute attrs) noexcept {
		if (has(attrs, attribute::undercurl))
			return 2;
		return has(attrs, attribute::underline) ? 1 : 0;
	}

	// The parameters that take the terminal from `from` to `to`, turning off
	// with the specific switches (#395): 22 bold and dim, 23 italic, 24 the
	// underline, 27 reverse, 29 strikethrough, 39/49 the colours. Answers
	// whether `to` is default; from it, `ESC[0;...m` restating `to` whole.
	//
	// 22 IS NORMAL INTENSITY, which clears bold and dim TOGETHER - ECMA-48 has
	// no switch for one of them. So when either goes off, both go, and whichever
	// `to` keeps is restated after it: "dim off, bold on" is `22;1`.
	void change_into(sgr_sequence& params, const style& from, const style& to) const {
		attribute kept = from.attrs;
		if ((from.attrs & INTENSITY & ~to.attrs) != attribute::none) {
			params.add(22u);
			kept = kept & ~INTENSITY;
		}
		const attribute added = to.attrs & ~kept;
		if (has(added, attribute::bold))
			params.add(1u);
		if (has(added, attribute::dim))
			params.add(2u);

		const auto toggle = [&](attribute which, unsigned on, unsigned off) {
			const bool was = has(from.attrs, which);
			if (was != has(to.attrs, which))
				params.add(was ? off : on);
		};
		toggle(attribute::italic, 3u, 23u);

		const unsigned line_from = underline_level(from.attrs);
		const unsigned line_to = underline_level(to.attrs);
		if (line_from != line_to) {
			if (line_to == 0)
				params.add(24u);
			else if (line_to == 1)
				params.add(4u);
			else
				params.add(std::string_view{"4:3"});
		}
		toggle(attribute::reverse, 7u, 27u);
		toggle(attribute::strikethrough, 9u, 29u);

		if (to.fg != from.fg)
			add_color(params, true, to.fg);
		if (to.bg != from.bg)
			add_color(params, false, to.bg);
	}

	static constexpr attribute INTENSITY = attribute::bold | attribute::dim;
	// The attributes with an off-switch of their own.
	static constexpr attribute TOGGLED =
		attribute::italic | attribute::reverse | attribute::strikethrough;

	[[nodiscard]] static std::size_t count(attribute set) noexcept {
		return static_cast<std::size_t>(__builtin_popcount(static_cast<unsigned>(set)));
	}

	// What a parameter of `value` costs, its separator counted: a sequence is
	// `ESC[`, then each parameter and one byte after it (a `;`, or the `m`).
	[[nodiscard]] static std::size_t parameter_cost(unsigned value) noexcept {
		return value >= 100 ? 4 : value >= 10 ? 3 : 2;
	}

	// What `add_color` writes for `which`, by the same count.
	[[nodiscard]] std::size_t color_cost(color which) const noexcept {
		switch (which.kind) {
			case color_kind::terminal_default:
				return 3;  // 39 / 49
			case color_kind::indexed:
				return 5 + parameter_cost(which.index);  // 38;5;n
			case color_kind::truecolor:
				if (_caps.colors == color_depth::truecolor)
					return 5 + parameter_cost(which.r) + parameter_cost(which.g)
					     + parameter_cost(which.b);
				return 5 + parameter_cost(quantize_to_256(which.r, which.g, which.b));
		}
		return 0;
	}

	// Whether `ESC[0;...m` restating `to` is no longer than the switches
	// `change_into(from, to)` writes - COUNTED, not built, so a switch builds
	// one sequence. Only the parts the two spell differently are counted: a
	// colour that changed to a non-default value is the same parameters in
	// both. When nothing turns off, the switches are a subset of the restate's
	// parameters and the answer is no without counting.
	[[nodiscard]] bool reset_is_no_longer(const style& from, const style& to) const noexcept {
		bool turned_off = false;
		std::size_t change = 0;
		std::size_t restate = 2;  // the `0`

		attribute kept = from.attrs;
		if ((from.attrs & INTENSITY & ~to.attrs) != attribute::none) {
			change += 3;  // 22
			kept = kept & ~INTENSITY;
			turned_off = true;
		}
		change += 2 * count(to.attrs & ~kept & INTENSITY);
		const attribute went_off = from.attrs & ~to.attrs & TOGGLED;
		change += 3 * count(went_off) + 2 * count(to.attrs & ~from.attrs & TOGGLED);
		turned_off = turned_off || went_off != attribute::none;
		restate += 2 * count(to.attrs & (INTENSITY | TOGGLED));

		const unsigned line_from = underline_level(from.attrs);
		const unsigned line_to = underline_level(to.attrs);
		if (line_from != line_to) {
			change += line_to == 0 ? 3 : line_to == 1 ? 2 : 4;
			turned_off = turned_off || line_to == 0;
		}
		restate += line_to == 2 ? 4 : line_to == 1 ? 2 : 0;

		const auto colour = [&](color was, color now) {
			if (was != now) {
				if (now == color::of_default()) {
					change += 3;  // 39 / 49
					turned_off = true;
				}
			} else if (now != color::of_default()) {
				restate += color_cost(now);
			}
		};
		colour(from.fg, to.fg);
		colour(from.bg, to.bg);
		return turned_off && restate <= change;
	}

	// THE SHORTEST CORRECT SWITCH (#395). Two candidates: the specific
	// off-switches plus whatever turns on, or `0` and the whole of `want`
	// restated - in one sequence, `ESC[0;1;...m`. A tie goes to the reset,
	// which states the whole pen.
	void set_pen(const style& raw) {
		const style want = resolved(raw);
		if (want == _pen)
			return;

		const bool reset = reset_is_no_longer(_pen, want);
#ifdef LESH_ENABLE_ASSERTS
		{
			sgr_sequence change;
			change_into(change, _pen, want);
			sgr_sequence restate;
			restate.add(0u);
			change_into(restate, style{}, want);
			LESH_ASSERT(reset == (restate.length() <= change.length()) || change.empty());
		}
#endif
		sgr_sequence params;
		if (reset)
			params.add(0u);
		change_into(params, reset ? style{} : _pen, want);
		// Empty only when the two pens are the same picture - a curl that is
		// also flagged a plain underline, say - and then there is nothing to say.
		if (!params.empty())
			params.append_to(_out);
		_pen = want;
	}

	tl::small_string& _out;
	const cluster_pool& _pool;
	terminal_capabilities _caps;
	std::uint16_t _row = 0;
	std::uint16_t _column = 0;
	std::uint16_t _columns = 0;
	// The deepest row of this frame the screen is known to show (#231). Grows -
	// never shrinks - as `\n` and the write-through bring rows into existence.
	std::uint16_t _established = 0;
	bool _wrap_pending = false;
	style _pen;
};

} // namespace

// ---------------------------------------------------------------------------
// Capabilities
// ---------------------------------------------------------------------------

terminal_capabilities terminal_capabilities::from_env(const char* term, const char* colorterm,
                                                      const char* no_color) noexcept {
	const auto view = [](const char* s) {
		return s != nullptr ? std::string_view{s} : std::string_view{};
	};
	return from_values(view(term), view(colorterm), view(no_color));
}

terminal_capabilities terminal_capabilities::from_values(std::string_view term,
                                                         std::string_view colorterm,
                                                         std::string_view no_color) noexcept {
	// Unset and set-empty answer alike for all three, so the null data a view
	// uses for unset needs no test of its own.
	//
	// AN UNSET OR EMPTY TERM IS ASSUMED xterm-256color (#393). lesh never
	// exports a TERM it invented, so the floor ("assume first") is applied
	// here, to lesh's own picture of the terminal, and the environment stays as
	// the user left it. Only `dumb` says "not a terminal".
	terminal_capabilities caps;
	if (!no_color.empty())
		caps.colors = color_depth::monochrome;
	else if (term == "dumb")
		caps.colors = color_depth::monochrome;
	else if (colorterm == "truecolor" || colorterm == "24bit")
		caps.colors = color_depth::truecolor;
	// Undercurl is left off. No environment variable announces it and #97
	// forbids asking the terminal, so the answer arrives - if ever - as an
	// explicit setting rather than as a guess made here.
	return caps;
}

// ---------------------------------------------------------------------------
// Quantization
// ---------------------------------------------------------------------------

std::uint8_t quantize_to_256(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
	constexpr int LEVELS[6] = {0, 95, 135, 175, 215, 255};

	const auto nearest_level = [](int value) {
		int best = 0;
		int best_distance = value - LEVELS[0];
		best_distance = best_distance < 0 ? -best_distance : best_distance;
		for (int i = 1; i < 6; ++i) {
			int distance = value - LEVELS[i];
			distance = distance < 0 ? -distance : distance;
			if (distance < best_distance) {
				best = i;
				best_distance = distance;
			}
		}
		return best;
	};
	const auto squared = [](int a, int b_, int c) { return a * a + b_ * b_ + c * c; };

	const int red = r, green = g, blue = b;
	const int ri = nearest_level(red), gi = nearest_level(green), bi = nearest_level(blue);
	const int cube_distance = squared(red - LEVELS[ri], green - LEVELS[gi], blue - LEVELS[bi]);

	// The grey ramp, 232..255, at 8 + 10i. Worth checking separately: a near-grey
	// lands between two cube levels 40 apart, where the ramp is 10 apart.
	const int average = (red + green + blue) / 3;
	int step = average < 8 ? 0 : (average - 8 + 5) / 10;
	step = std::clamp(step, 0, 23);
	const int grey = 8 + 10 * step;
	const int grey_distance = squared(red - grey, green - grey, blue - grey);

	if (grey_distance < cube_distance)
		return static_cast<std::uint8_t>(232 + step);
	return static_cast<std::uint8_t>(16 + 36 * ri + 6 * gi + bi);
}

// ---------------------------------------------------------------------------
// The diff
// ---------------------------------------------------------------------------

void blitter::emit(const surface* previous, const cursor_placement* from,
                   std::uint16_t frame_rows, const surface& desired, tl::small_string& out,
                   const semantic_marks* marks) const {
	// A size change is a repaint. fish computes a whole new layout on resize
	// rather than diffing across one, and for the same reason: the two grids
	// stop being comparable cell by cell, and answering what a row means at a
	// different width is F-38's reflow, not the differ's.
	//
	// A REPAINT REPLACES A FRAME; IT DOES NOT APPEND ONE (#185). The cursor is
	// not at the origin of anything - it is wherever the last frame left it, at
	// the end of the buffer - so painting from there put a second copy of the
	// prompt below the first, once per resize. `from` is the caller's answer to
	// "how far above me does the frame I am replacing start", which only the
	// caller can know, because after a resize the terminal has reflowed that
	// frame and the surface we painted no longer describes it. Null - which is
	// `paint`, the first paint of a read - means the cursor really is at the
	// origin and there is nothing below it that is ours to erase.
	//
	// AND THE FRAME IT PAINTS IS SHAPED THE WAY THE TERMINAL SHAPES ONE (#189):
	// a row the layout produced by soft-wrapping is written THROUGH the right
	// edge, so the terminal joins it to the row above as one logical line and
	// reflows the pair exactly as `frame_top_above_cursor` assumes it will. A
	// row that begins after a hard newline is still positioned to. Before this,
	// every row was a hard line to the terminal: a shrink clipped each one
	// separately and left fragments, and a grow never rejoined them.
	const bool repaint = previous == nullptr || previous->columns() != desired.columns()
	                  || previous->rows() != desired.rows();

	const cursor_placement start =
		repaint ? cursor_placement{} : previous->cursor();
	// WHICH ROWS THE SCREEN ALREADY SHOWS (#231), the bound between the two
	// down-moves. Replacing a frame: its rows and no more - the cursor's own row
	// as the floor, because a caller could not have put the cursor on a row that
	// is not there. Every other entry keeps the contract it always had - `update`
	// shows exactly `previous`, whose height is `desired`'s, and `paint` starts
	// at the origin of a frame nothing has contradicted - so their bytes do not
	// move. The one growth this cannot see is `paint` of a multi-row FIRST frame
	// on the screen's last row; that frame is a prompt the shell has just pushed
	// a newline out for, not a widget growing over live input, and widening
	// `paint`'s contract is not this ticket's to decide.
	const std::uint16_t established =
		from != nullptr
			? std::max(from->row,
			           static_cast<std::uint16_t>(frame_rows > 0 ? frame_rows - 1 : 0))
			: static_cast<std::uint16_t>(desired.rows() > 0 ? desired.rows() - 1 : 0);
	emitter terminal{out, *_pool, _caps, start, desired.columns(), established};
	if (from != nullptr) {
		terminal.move_to_frame_top(from->row);
		terminal.clear_to_end_of_screen();
	}

	// THE SEMANTIC MARKS (#405), on a repaint only: each one's bytes go out
	// with the cursor on the cell it names, immediately before that cell is
	// written, so the terminal tags what follows. In row-major order, like
	// the cells.
	std::uint8_t next_mark = 0;
	const std::uint8_t mark_count = repaint && marks != nullptr ? marks->count : 0;
	const auto marks_before = [&](std::uint16_t row, std::uint16_t column) {
		while (next_mark < mark_count && marks->at[next_mark].row == row
		       && marks->at[next_mark].column <= column) {
			const semantic_mark_kind kind = marks->at[next_mark].kind;
			out.append(semantic_mark_bytes(kind));
			if (kind == semantic_mark_kind::prompt_start) {
				if (!marks->aid.empty()) {
					out.append(aid_key);
					out.append(marks->aid);
				}
				out.push_back('\a');
			}
			++next_mark;
		}
	};

	// THE LINKS (#410): one test per frame when neither picture has any.
	const bool linked = desired.has_links() || (!repaint && previous->has_links());
	link_pen link{desired, out};

	const std::uint16_t columns = desired.columns();
	for (std::uint16_t row = 0; row < desired.rows() && columns > 0; ++row) {
		// DOES THE ROW BELOW CONTINUE THIS ONE THROUGH THE WRAP (#189)? Then
		// this row is written out to its LAST COLUMN - trailing blanks and all,
		// and with no `ESC[K` - because that last glyph is the only thing that
		// makes the terminal wrap, and a wrap is the only thing that makes the
		// two rows one logical line to it.
		//
		// A soft row is nearly always full by construction; the exception is the
		// row that wrapped because a two-column cluster would have straddled the
		// edge, which leaves one blank column behind. That blank is written as a
		// space - it is what the layout says is in that cell, and the alternative
		// is emitting half a wide glyph, which #97's floor cannot express.
		//
		// REPAINTS ONLY. The diff path positions absolutely (see below).
		//
		// NEVER PAST THE FRAME'S LAST ROW, which is what keeps the bottom-right
		// corner safe: there is no row below it to write through to, so the last
		// row keeps the ordinary "last cell, then `\r`" ending and the terminal
		// is never handed the glyph that would scroll the screen. That the
		// frame's last row may also be the SCREEN's last row costs nothing for
		// the same reason.
		const bool wrapped_into_by_next =
			repaint && row + 1 < desired.rows()
			&& !desired.row_starts_hard_line(static_cast<std::uint16_t>(row + 1));

		int first = -1;
		int last = -1;
		if (repaint) {
			first = 0;
			last = columns - 1;
		} else {
			// A row that did not change - every row of a warm repaint - is one
			// compare of its bytes (#301). `cell` has unique object
			// representations, so equal bytes are equal cells.
			//
			// A ROW WHOSE LINKS CHANGED (#410) is rewritten over every column
			// either picture links, cells equal or not: a terminal keeps a
			// link per cell, and only writing the cell again replaces it.
			int link_low = 0;
			int link_high = 0;
			const bool links_changed =
				linked && row_links_differ(*previous, desired, row, link_low, link_high);
			if (!links_changed
			    && std::memcmp(&previous->at(row, 0), &desired.at(row, 0), sizeof(cell) * columns)
			           == 0)
				continue;
			for (std::uint16_t column = 0; column < columns; ++column) {
				if (previous->at(row, column) == desired.at(row, column))
					continue;
				if (first < 0)
					first = column;
				last = column;
			}
			if (links_changed) {
				first = first < 0 ? link_low : std::min(first, link_low);
				last = std::max(last, link_high - 1);
			}
			if (first < 0)
				continue;  // this row is already right
			// Never start on the second half of a two-column cluster - in
			// either surface. Beginning there would leave the terminal holding
			// the left half of a glyph whose right half has been overwritten.
			while (first > 0
			       && (desired.at(row, static_cast<std::uint16_t>(first)).glyph.is_continuation()
			           || previous->at(row, static_cast<std::uint16_t>(first))
			                  .glyph.is_continuation()))
				--first;
		}

		// The blank tail of the desired row. Where it starts before the last
		// difference does, ESC[K says in three bytes what a run of spaces would
		// say in as many bytes as the row is wide - fish's trick, and the reason
		// deleting to end of line does not cost a screen width of output.
		std::uint16_t blank_tail = columns;
		while (blank_tail > 0 && desired.at(row, static_cast<std::uint16_t>(blank_tail - 1))
		                             == blank_cell)
			--blank_tail;

		bool clear_tail = static_cast<int>(blank_tail) <= last;
		int run_end = clear_tail ? std::max(first, static_cast<int>(blank_tail)) : last + 1;
		if (wrapped_into_by_next) {
			clear_tail = false;
			run_end = columns;
		}

		// HOW THIS ROW IS REACHED (#189): by writing through the wrap the row
		// above left pending, when this row is a soft continuation of it and the
		// write starts at column zero - or, in every other case, by positioning.
		//
		// THE DIFF PATH GETS HERE TOO, and deliberately. `pending_wrap_at` is a
		// fact about the bytes already emitted, not about the surface: it is true
		// only when this update happened to rewrite the row above right up to its
		// last column, and then writing through is what keeps a rewrite from
		// turning a soft row hard. When it did NOT rewrite that last column the
		// terminal's own wrap flag was never disturbed, and `move_to` is free to
		// position - which is why the diff path needs no forcing of its own.
		const bool through_the_wrap =
			row > 0 && first == 0
			&& !desired.row_starts_hard_line(row)
			&& terminal.pending_wrap_at(static_cast<std::uint16_t>(row - 1));
		if (through_the_wrap) {
			terminal.wrap_through(row);
			// The write-through owes the terminal a glyph: it is the glyph that
			// performs the move. A row with nothing to write - the empty row a
			// buffer ending at the right edge puts the cursor on - pays with the
			// blank in its first column, and only then may the tail be erased.
			if (run_end == first)
				run_end = first + 1;
		} else {
			terminal.move_to(row, static_cast<std::uint16_t>(first));
		}
		const row_links links = desired.has_links() ? row_links{desired, row} : row_links{};
		for (int column = first; column < run_end; ++column) {
			const cell& one = desired.at(row, static_cast<std::uint16_t>(column));
			if (one.glyph.is_continuation())
				continue;  // the cluster to its left already covered this column
			terminal.move_to(row, static_cast<std::uint16_t>(column));
			if (mark_count != 0)
				marks_before(row, static_cast<std::uint16_t>(column));
			if (links.count != 0)
				link.before(links, static_cast<std::uint16_t>(column));
			terminal.put(one);
		}
		// No link is left open past the row's cells: not over the erase, not
		// over a move.
		link.close();
		if (clear_tail)
			terminal.clear_to_end_of_line();
		// A mark past the row's last written cell - the B after a prompt
		// with nothing typed yet - goes where it says, over the blank tail.
		while (next_mark < mark_count && marks->at[next_mark].row == row) {
			terminal.move_to(row, marks->at[next_mark].column);
			marks_before(row, marks->at[next_mark].column);
		}
	}

	// The contract's other half: pen default, cursor where the surface says.
	terminal.reset_pen();
	terminal.move_to(desired.cursor().row, desired.cursor().column);

	const bool was_visible = repaint ? true : previous->cursor().visible;
	if (desired.cursor().visible != was_visible)
		out.append(desired.cursor().visible ? "\x1b[?25h" : "\x1b[?25l");
}

void blitter::update_into(const surface& previous, const surface& desired,
                          tl::small_string& out) const {
	emit(&previous, nullptr, desired.rows(), desired, out);
}

tl::small_string blitter::update(const surface& previous, const surface& desired) const {
	tl::small_string out;
	emit(&previous, nullptr, desired.rows(), desired, out);
	return out;
}

void blitter::paint_at(const surface& from, std::uint16_t top, std::uint16_t left,
                       tl::small_string& out) const {
	// Absolute positions, so the emitter's own row and column bookkeeping is
	// never consulted: it is made as wide as it can be, which keeps it from
	// ever believing in a pending wrap.
	emitter terminal(out, *_pool, _caps, cursor_placement{}, 0xFFFFu, 0);
	for (std::uint16_t row = 0; row < from.rows(); ++row) {
		out.append("\x1b[");
		append_uint(out, static_cast<unsigned>(top + row + 1));
		out.push_back(';');
		append_uint(out, static_cast<unsigned>(left + 1));
		out.push_back('H');
		const row_links links = from.has_links() ? row_links{from, row} : row_links{};
		link_pen link{from, out};
		for (std::uint16_t column = 0; column < from.columns(); ++column) {
			const cell& one = from.at(row, column);
			if (one.glyph.is_continuation())
				continue;
			if (links.count != 0)
				link.before(links, column);
			terminal.put(one);
		}
		link.close();
	}
	terminal.reset_pen();
}

void blitter::paint_into(const surface& desired, tl::small_string& out,
                         const semantic_marks* marks) const {
	emit(nullptr, nullptr, desired.rows(), desired, out, marks);
}

tl::small_string blitter::paint(const surface& desired) const {
	tl::small_string out;
	emit(nullptr, nullptr, desired.rows(), desired, out);
	return out;
}

void blitter::paint_from(const cursor_placement& start, std::uint16_t frame_rows,
                         const surface& desired, tl::small_string& out,
                         const semantic_marks* marks) const {
	emit(nullptr, &start, frame_rows, desired, out, marks);
}

void blitter::paint_from(const cursor_placement& start, const surface& desired,
                         tl::small_string& out) const {
	emit(nullptr, &start, desired.rows(), desired, out);
}

} // namespace lesh::leshper
