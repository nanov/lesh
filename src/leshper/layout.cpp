#include "leshper/layout.h"

#include "leshper/chrome_setting.h"
#include "leshper/pager.h"
#include "leshper/sgr.h"
#include "substrate/assert.h"
#include "substrate/hyperlink.h"
#include "substrate/measure.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <utility>

namespace lesh::leshper {

namespace {

// A cluster that ends a logical line: U+000A on its own, or the CR LF pair that
// UAX #29's GB3 keeps together as ONE cluster - which is why this asks the
// segmenter rather than scanning for a byte. A lone CR is not a line break; it
// is a control, and the surface drops it like any other.
bool is_line_break(std::string_view cluster) {
	const grapheme::decoded first = grapheme::decode(cluster, 0);
	if (first.length == 0)
		return false;
	switch (grapheme::lookup(first.cp).cluster_break) {
		case grapheme::gcb::lf:
			return true;
		case grapheme::gcb::cr:
			return cluster.size() > first.length;  // CR LF, and nothing else
		default:
			return false;
	}
}

// The largest row the walk may reach. Past it content is truncated rather than
// allowed to wrap a uint16: a five-million-column paste is the only way here,
// and a short picture beats an overflowed one (N-4).
constexpr std::uint16_t last_row = 0xFFFEu;

// "This text has no cursor in it" - the prompts.
constexpr std::size_t no_cursor = static_cast<std::size_t>(-1);

// Called for each line of the buffer that ends on the row it began on: that row, its
// first free column and the line's number. Where a right prompt may go.
using row_end = tl::function_ref<void(std::uint16_t row, std::uint16_t used, std::uint32_t line)>;

// What one walk answers.
struct geometry {
	std::uint16_t content_rows = 1;
	std::uint16_t cursor_row = 0;
	std::uint16_t cursor_column = 0;
};

// The one traversal, run twice.
//
// Pass one counts rows and finds the cursor; only then can the view window be
// derived, because it depends on both. Pass two paints the rows the window
// covers. Two passes rather than a content-sized scratch grid: the walk is
// O(bytes) and allocates nothing, where a grid would be an allocation
// proportional to a pasted buffer on every keystroke (N-2).
//
// It emits RUNS, not clusters: the longest stretch of bytes that lands on one
// row with one pen, handed to `surface::write` in a single call. That is not an
// optimisation, it is how the two sides are kept from disagreeing - write's
// rules for a zero-width cluster joining the cell before it, and for a control
// that paints nothing, hold within a call and would be lost if this file fed it
// one cluster at a time and re-derived them here.
//
// It also reports WHAT KIND OF LINE each row begins (#189), through a second
// callback rather than in the emitted runs: a row's kind is decided by the
// transition INTO it - `reserve` wrapped, or `break_line` broke - and there may
// be no run on it at all. `next_row` is reached from exactly those two places,
// which is why the distinction the blitter needs exists here and nowhere else.
template <typename Emit, typename Note>
class walker {
public:
	// `record`, when given, collects the semantic prompt marks (#405) in
	// CONTENT coordinates: the painting pass asks, the probes do not.
	walker(const layout_input& in, Emit emit, Note note, semantic_marks* record = nullptr,
	       const row_end* ends = nullptr)
	    : _in(in), _emit(std::move(emit)), _note(std::move(note)), _record(record), _ends(ends) {}

	geometry run() {
		if (_record != nullptr)
			_record->add(0, 0, semantic_mark_kind::prompt_start);
		_in_prompt = true;
		place(_in.prompt, _in.prompt_pen, escapes::skip, no_cursor, secondary::no,
		      annotate::no);
		_in_prompt = false;

		// THE WIDTH INVARIANT, checked rather than only tested. #131 made a
		// prompt's SGR set a pen instead of being merely skipped, and the thing
		// that must survive that is #114's contract: what this paints for a
		// prompt is exactly what `display_width` measures for it, so a theme
		// author never does width arithmetic and `%{ %}` folklore never exists.
		//
		// Single-row prompts only, and that is not a weakening. A prompt that
		// broke a line or wrapped has its columns spread over rows and no single
		// number to compare against; `_column == _in.columns` is pending wrap,
		// where `advance` has clamped and the column stopped being a sum. Both
		// are excluded by the guard rather than by a flag, because both are
		// exactly "the walk left row 0's column arithmetic".
		LESH_ASSERT(_row != 0 || _column >= _in.columns
		            || _column == grapheme::display_width(_in.prompt, _in.width));
		begin_line();
		if (_record != nullptr)
			mark_input();

		// The one place this file reads a byte offset out of a `position`
		// (text.h: every such call is a site #88 must revisit). It is a
		// comparison against buffer offsets and never arithmetic on them.
		place(_in.buffer, _in.text_pen, escapes::paint, _in.cursor.byte_offset(),
		      secondary::yes, annotate::yes);
		flush();

		// A cursor past the last cluster - the empty buffer, and every buffer
		// whose cursor is at its end - lands here, on the general rule rather
		// than on a special case.
		if (!_cursor_placed)
			record_cursor();
		// The last line's row: below a prompt that filled its own, nothing is on it.
		if (_row == _line_row)
			end_row(_column + _in.columns_after);
		else if (_row + 1 == _line_row)
			end_row(_in.columns_after);

		geometry answer;
		answer.content_rows = static_cast<std::uint16_t>(_max_row + 1);
		answer.cursor_row = _cursor_row;
		answer.cursor_column = _cursor_column;
		return answer;
	}

private:
	enum class escapes { skip, paint };
	enum class secondary { no, yes };
	// Whether this text is the BUFFER, and therefore the text the decorations
	// are anchored to. The prompt, the continuation prompt and a virtual text's
	// own bytes are all `no`: a span's offsets are buffer offsets and mean
	// nothing anywhere else, and a virtual text that could carry virtual text
	// would be a recursion with no bottom.
	enum class annotate { no, yes };

	// `pen` BY VALUE, and that is the whole of #131 on this side: an SGR in
	// prompt bytes moves it, and it moves for the clusters that FOLLOW. One
	// copy per call, eleven bytes, and no pen state outlives the text it
	// belongs to - the prompt's colours cannot bleed into the buffer, because
	// the buffer's `place` starts from `text_pen` again.
	void place(std::string_view text, style pen, escapes on_escape,
	           std::size_t cursor_at, secondary continuations, annotate marks) {
		std::size_t i = 0;
		while (i < text.size()) {
			// Prompt bytes only. #114's measurer decides what an escape IS, and
			// asking it here is what makes the width this paints equal to the
			// width it measures. Buffer bytes are what the user typed: an ESC
			// there is a control cluster and the surface drops it.
			if (on_escape == escapes::skip
			    && static_cast<unsigned char>(text[i]) == 0x1B) {
				const std::size_t length = grapheme::measure_detail::escape_length(text, i);
				if (length != 0) {
					flush();  // the escape's bytes are not paintable text,
					          // and a pen change belongs to what comes AFTER
					pen = apply_sgr(text.substr(i, length), pen);
					i += length;
					continue;
				}
			}

			// What happens AT an offset, before the cluster that starts
			// there: the cursor, and then any virtual text drawn here. The
			// order is the rule - see layout.h, decision 7.
			if (marks == annotate::yes)
				at_offset(i, cursor_at);

			// Printable ASCII on its own is one byte, one column and no line
			// break, answered without the segmenter (#301, by the substrate's
			// predicate since #305); everything else asks the segmenter. Width
			// comes from cluster_width's general half: its shortcut is the
			// predicate just ruled out, and inlining it again here cost the
			// repaint 4-6%. next_boundary keeps its own, which still answers a
			// line break or a control without the state machine.
			std::size_t end = i + 1;
			bool ends_the_line = false;
			int width = 1;
			if (!grapheme::is_lone_printable_ascii(text, i)) {
				end = grapheme::next_boundary(text, i);
				const std::string_view cluster = text.substr(i, end - i);
				ends_the_line = is_line_break(cluster);
				width = ends_the_line ? 0 : grapheme::cluster_width_general(cluster, _in.width);
			}

			// Room first, THEN the cursor: a cluster that wraps takes the
			// cursor with it, and recording before the wrap would leave the
			// cursor a row above the character it is on.
			if (!ends_the_line)
				reserve(width);

			// The cursor sits on the cluster that CONTAINS its offset, so an
			// offset handed to us mid-cluster lands on a cell rather than
			// between two.
			if (cursor_at < end && !_cursor_placed)
				record_cursor();

			if (ends_the_line) {
				break_line();
				// A later line of the prompt, or a buffer line that the
				// continuation prompt heads (#405): P where it starts, and B
				// where the continuation prompt ends.
				if (_record != nullptr && (_in_prompt || continuations == secondary::yes))
					_record->add(_row, 0, semantic_mark_kind::prompt_continuation);
				if (continuations == secondary::yes) {
					place(_in.continuation, _in.prompt_pen, escapes::skip, no_cursor,
					      secondary::no, annotate::no);
					begin_line();
					if (_record != nullptr)
						mark_input();
				}
				i = end;
				continue;
			}

			// #141: a span over these bytes moves the pen, and a run belongs to
			// ONE pen - so a span's edge ends the run in flight exactly as an
			// SGR in prompt bytes does.
			const style ink = marks == annotate::yes ? span_pen(i, pen) : pen;
			if (_run_open && !(_run_pen == ink))
				flush();

			open_run(text, i, ink);
			_run_end = end;
			advance(width);
			i = end;
		}
		// The end of the buffer is an offset like any other, and it is the one
		// an autosuggestion is emitted at (#133): the cursor lands after what
		// was typed, and the suggestion is drawn from there.
		if (marks == annotate::yes)
			at_offset(text.size(), cursor_at);
		// A run belongs to one source view and one pen, and the next `place`
		// brings both.
		flush();
	}

	// The pen a buffer byte is painted in: the text pen, unless a span covers
	// the byte and the theme knows what its interned id means.
	//
	// ONE CURSOR, MOVING FORWARD ONLY, which is what `decoration.h`'s normal
	// form buys: the spans are sorted and disjoint, `place` visits buffer
	// offsets in increasing order, and no other `place` on the stack touches
	// this cursor because only the buffer is annotated. So the whole of
	// highlighting costs one comparison per cluster and allocates nothing.
	[[nodiscard]] style span_pen(std::size_t offset, style under) {
		if (_in.marks == nullptr || _in.theme == nullptr)
			return under;
		const tl::vector<decoration_span>& spans = _in.marks->spans();
		while (_span_at < spans.size() && spans[_span_at].end <= offset)
			++_span_at;
		if (_span_at >= spans.size() || spans[_span_at].start > offset)
			return under;
		return _in.theme->over(spans[_span_at].style_id, under);
	}

	// The two things that happen at a buffer offset before its cluster does.
	//
	// It returns immediately unless a virtual text is due here, and that early
	// return is load bearing: the cursor is ordinarily recorded further down,
	// AFTER `reserve` has wrapped for the cluster it sits on, because a cluster
	// that wraps takes the cursor with it. Recording it up here would move the
	// cursor a row too early - so it is only done up here when there is virtual
	// text at this offset to keep it away from, and then the column it is
	// recorded at is the one right after the real text, which is where a buffer
	// offset is.
	void at_offset(std::size_t offset, std::size_t cursor_at) {
		if (_in.marks == nullptr)
			return;
		const tl::vector<virtual_text>& texts = _in.marks->texts();
		// Sorted by offset, so `<=` and not `==`: a text whose offset landed
		// inside a cluster - or inside an escape the prompt walk skipped - is
		// drawn at the next boundary rather than lost. A text past the end of a
		// buffer that has since been shortened is simply never reached, which
		// is the right answer for a decoration the editor has moved past.
		if (_text_at >= texts.size() || texts[_text_at].at > offset)
			return;
		// NOT BEHIND A NAME THE NEXT TAB SWAPS: every name has another suggestion,
		// and each would come a frame after its name.
		if (_in.pager != nullptr && _in.pager->written)
			return;

		if (cursor_at != no_cursor && cursor_at <= offset && !_cursor_placed)
			record_cursor();

		while (_text_at < texts.size() && texts[_text_at].at <= offset) {
			const virtual_text& one = texts[_text_at];
			++_text_at;
			if (one.bytes.empty())
				continue;
			flush();
			const style ink = _in.theme == nullptr
			                      ? _in.text_pen
			                      : _in.theme->over(one.style_id, _in.text_pen);
			place(one.bytes, ink, escapes::paint, no_cursor, secondary::no,
			      annotate::no);
		}
	}

	// Make room for a cluster `width` columns wide, wrapping if it does not fit
	// on this row. This is soft wrap, and it is one rule: the pending-wrap
	// column and the wide cluster that would straddle the edge are the same
	// case, and the answer to both is that the cluster starts the next row
	// whole rather than being split or clipped.
	void reserve(int width) {
		if (_column == 0)
			return;  // a new row is no wider; nothing to gain
		if (static_cast<int>(_column) + width <= static_cast<int>(_in.columns))
			return;
		flush();
		next_row();
		_column = 0;
		// SOFT: this row exists only because the one above ran out of columns.
		// The blitter reaches it by writing through the right edge (#189).
		_note(_row, false);
	}

	void advance(int width) {
		const int next = static_cast<int>(_column) + width;
		// Clamped, so a cluster wider than the whole terminal leaves the column
		// at the edge rather than past it. `_column == columns` is pending
		// wrap: the row is full, and the next cluster - or the cursor -
		// resolves it.
		_column = static_cast<std::uint16_t>(std::min(next, static_cast<int>(_in.columns)));
		note_row(_row);
	}

	// A line of the buffer starts here, behind its prompt; below one that filled its
	// last row.
	void begin_line() {
		_line_row = _column >= _in.columns && _row < last_row ? static_cast<std::uint16_t>(_row + 1)
		                                                      : _row;
		++_line;
	}

	// The row a line began on is over, with `used` columns taken.
	void end_row(int used) {
		if (_ends != nullptr) {
			(*_ends)(_line_row, static_cast<std::uint16_t>(std::min<int>(used, _in.columns)), _line);
		} else if (_in.right_rows != 0 && _line < 32 && (_in.right_rows >> _line & 1) != 0) [[unlikely]] {
			// The rows a narrower terminal made of it.
			const int more = (_in.right_ends[_line != 0 ? 1 : 0] - 1) / _in.columns;
			_row = static_cast<std::uint16_t>(std::max<int>(_row, std::min<int>(_line_row + more, last_row)));
		}
	}

	void break_line() {
		flush();
		if (_row == _line_row || _in.right_rows != 0)
			end_row(_column);
		next_row();
		_column = 0;
		// HARD, and said explicitly rather than left to the default: a line
		// break at exactly the right edge has already had `record_cursor` call
		// this row soft, and the newline is the later and truer word on it.
		_note(_row, true);
		// Noted even though nothing may land on it: a buffer ending in a
		// newline HAS a last, empty line, and F-2 renders the buffer whole.
		note_row(_row);
	}

	// The pen is COPIED into the run, not pointed at. It has to be: `place`'s
	// pen is a local that the next SGR moves, and a pointer would emit the run
	// that came before an SGR in the colour that came after it.
	void open_run(std::string_view source, std::size_t at, const style& pen) {
		if (_run_open)
			return;
		_run_source = source;
		_run_begin = at;
		_run_end = at;
		_run_row = _row;
		_run_column = _column;
		_run_pen = pen;
		_run_open = true;
	}

	void flush() {
		if (_run_open && _run_end > _run_begin)
			_emit(_run_row, _run_column,
			      _run_source.substr(_run_begin, _run_end - _run_begin), _run_pen);
		_run_open = false;
	}

	void record_cursor() {
		std::uint16_t row = _row;
		std::uint16_t column = _column;
		if (column >= _in.columns) {
			// The phantom column is not a cell the blitter can reach: the
			// cursor is placed with an absolute move, and every one of those
			// starts with `\r`, which cancels the terminal's pending wrap. See
			// layout.h, decision 3.
			if (row < last_row) {
				++row;
				// And the row it moves to is a soft continuation: the row above
				// is full, which is exactly why the cursor could not stay on it.
				_note(row, false);
			}
			column = 0;
		}
		_cursor_row = row;
		_cursor_column = column;
		_cursor_placed = true;
		note_row(row);
	}

	void next_row() {
		if (_row < last_row)
			++_row;
	}

	// B at the cell the next cluster will take: below a full row, the next
	// row's first column, which is where the terminal's pending wrap puts it.
	void mark_input() {
		if (_column >= _in.columns && _row < last_row)
			_record->add(static_cast<std::uint16_t>(_row + 1), 0, semantic_mark_kind::input_start);
		else
			_record->add(_row, _column, semantic_mark_kind::input_start);
	}

	void note_row(std::uint16_t row) {
		if (row > _max_row)
			_max_row = row;
	}

	const layout_input& _in;
	Emit _emit;
	Note _note;
	semantic_marks* _record = nullptr;
	const row_end* _ends = nullptr;
	bool _in_prompt = false;
	std::uint16_t _line_row = 0xFFFFu;   // `begin_line`'s; no row before the first
	std::uint32_t _line = static_cast<std::uint32_t>(-1);

	std::uint16_t _row = 0;
	std::uint16_t _column = 0;
	std::uint16_t _max_row = 0;

	bool _cursor_placed = false;
	std::uint16_t _cursor_row = 0;
	std::uint16_t _cursor_column = 0;

	// The two monotone cursors into the normalized decorations, reset by
	// construction on each of the two passes.
	std::size_t _span_at = 0;
	std::size_t _text_at = 0;

	bool _run_open = false;
	std::string_view _run_source;
	std::size_t _run_begin = 0;
	std::size_t _run_end = 0;
	std::uint16_t _run_row = 0;
	std::uint16_t _run_column = 0;
	style _run_pen;
};

// THE OVERLAY'S BOX (#232, #270). Rows of text wear a border - rounded
// corners, a horizontal rule top and bottom, one space of padding inside - so
// what a producer hands over as N rows claims N + 2 rows of screen:
//
//     ╭──────────────╮
//     │ first row    │
//     │ second, wide │
//     ╰──────────────╯
//
// and every count in the placement rule below is counted in BOX rows, never
// text rows. `overlay_shape` is measured once and read by both the placement
// and the painter, so the two cannot disagree about the box's size.

// The box is four columns wider than its text: two border columns and two
// padding columns.
constexpr std::uint16_t overlay_box_extra_columns = 4;

// What a box's text measures, after the caps: how many rows it has (at most
// `overlay_max_rows`) and how wide its text area is (the widest row, but never
// more than the terminal leaves once the border and padding are paid for).
// Zero rows is no box.
struct overlay_shape {
	std::uint16_t rows = 0;
	std::uint16_t text_width = 0;

	[[nodiscard]] std::uint16_t box_rows() const noexcept {
		return static_cast<std::uint16_t>(rows + 2);
	}
	[[nodiscard]] std::uint16_t box_columns() const noexcept {
		return static_cast<std::uint16_t>(text_width + overlay_box_extra_columns);
	}
};

// Walks the rows of an overlay's text: `\n`-separated, one trailing `\n` adding
// no row, and no more than `overlay_max_rows`. String views over the borrowed
// text, so the walk allocates nothing - it runs twice per repaint with a box up,
// once to measure and once to paint.
class overlay_rows {
public:
	explicit overlay_rows(std::string_view text) noexcept : _text(text) {}

	// The next row into `row`, or false when there are no more to draw.
	bool next(std::string_view& row) noexcept {
		if (_at >= _text.size() || _taken >= overlay_max_rows)
			return false;
		std::size_t end = _text.find('\n', _at);
		if (end == std::string_view::npos)
			end = _text.size();
		row = _text.substr(_at, end - _at);
		_at = end + 1;
		++_taken;
		return true;
	}

private:
	std::string_view _text;
	std::size_t _at = 0;
	std::uint16_t _taken = 0;
};

overlay_shape measure_overlay(std::string_view text, std::uint16_t columns,
                              const grapheme::width_policy& width) {
	overlay_shape out;
	// A terminal with no room for one column of text inside the frame has no
	// room for a box at all.
	if (columns <= overlay_box_extra_columns)
		return out;
	const int room = static_cast<int>(columns) - overlay_box_extra_columns;
	int widest = 0;
	overlay_rows rows{text};
	for (std::string_view row; rows.next(row);) {
		widest = std::max(widest, grapheme::display_width(row, width));
		++out.rows;
	}
	out.text_width = static_cast<std::uint16_t>(std::min(widest, room));
	return out;
}

// The bytes of `row` that fit in `columns`, ending on a cluster boundary: the
// prefix a cut row keeps before its ellipsis.
std::size_t fitting_prefix(std::string_view row, int columns,
                           const grapheme::width_policy& width) {
	int used = 0;
	std::size_t at = 0;
	while (at < row.size()) {
		const std::size_t next = grapheme::next_boundary(row, at);
		const int one = grapheme::display_width(row.substr(at, next - at), width);
		if (used + one > columns)
			break;
		used += one;
		at = next;
	}
	return at;
}

// `zle -M`'s text (#488) in the pager's place: a row wider than the terminal
// goes on in the next, and the pager's own limit of half the screen holds.
void render_message(surface& page, cluster_pool& pool, const layout_input& in) {
	if (in.message.empty())
		return;
	const auto each = [&](auto&& row_at) {
		std::uint16_t rows = 0;
		const auto most = static_cast<std::uint16_t>(pager_row_budget(in.rows));
		overlay_rows lines{in.message};
		for (std::string_view line; rows < most && lines.next(line);) {
			do {
				std::size_t fits = fitting_prefix(line, in.columns, in.width);
				if (fits == 0)
					fits = line.size();
				row_at(rows, line.substr(0, fits));
				line.remove_prefix(fits);
			} while (!line.empty() && ++rows < most);
			if (rows < most)
				++rows;
		}
		return rows;
	};
	const std::uint16_t rows = each([](std::uint16_t, std::string_view) {});
	page.resize(in.columns, rows);
	(void)each([&](std::uint16_t row, std::string_view text) {
		(void)page.write(pool, row, 0, text, in.text_pen, in.width);
	});
}

// THE PLACEMENT RULE, and it is layout.h's origin constraint applied: the
// surface's origin is wherever the terminal's cursor happened to be, and every
// row above it is previous output - scrollback - that is not ours to paint.
// So:
//
//   BELOW IS ALWAYS OURS. The surface may grow downward exactly as the
//   pager's rows do; each of the box's rows below the anchor either already
//   exists (a multi-line buffer) and is painted over, or is a new row the
//   terminal still has height for. Growth is bounded by the TERMINAL, not by
//   what the frame shows today: the whole box must fit on the screen, and a
//   box that would need a row past the screen's bottom does not go below.
//   The grown rows are created by the blitter with `\n` (#231's fixed path),
//   which on the screen's last row scrolls frame and cursor together - so a
//   box opening at the bottom of the screen pushes the conversation up
//   instead of painting over the input line. That scroll moves the frame
//   DOWN the screen's own rows; it never puts the box above the prompt.
//
//   ABOVE IS OURS ONLY WHEN THE WHOLE BOX'S ROWS OF OURS ARE ALREADY THERE -
//   the anchor's screen row is at least the box's height, so every row lands
//   on rows the surface already owns. An overlay must NEVER paint above screen
//   row zero; that is someone else's output - which is exactly why
//   above-placement cannot grow: there is nothing of ours to grow into.
//
//   PREFER BELOW, always: it can create the rows it needs, and it is where
//   every shell's completion UI has taught the eye to look. Above is the
//   fallback for an anchor too close to the screen's bottom, and only when we
//   own enough rows up there. When neither fits the answer is NOTHING: an
//   overlay is an enhancement, never an obligation (#232), and a picture with
//   no room for one is still a correct picture.
struct overlay_placement {
	bool shown = false;
	std::uint16_t grow = 0;   // rows below `visible_rows` that are NEW (0..box)
	std::uint16_t row = 0;    // the box's TOP row, screen coordinates
	std::uint16_t column = 0; // the box's LEFT edge
};

// `anchor` is the walker's answer for the anchor offset, `top` and
// `visible_rows` the edit view's window. `terminal_rows` bounds the growth:
// a surface may not outgrow the screen.
overlay_placement place_overlay(const layout_input& in, const overlay_shape& box,
                                const geometry& anchor, std::uint16_t top,
                                std::uint16_t visible_rows, std::uint16_t terminal_rows) {
	overlay_placement out;
	// An anchor the window scrolled away has no cell to anchor to.
	if (anchor.cursor_row < top)
		return out;
	const std::uint16_t a_row = static_cast<std::uint16_t>(anchor.cursor_row - top);
	if (a_row >= visible_rows)
		return out;

	const std::uint16_t height = box.box_rows();
	// One past the box's bottom row when it opens below the anchor.
	const int below_end = a_row + 1 + height;
	if (below_end <= static_cast<int>(terminal_rows)) {
		out.row = static_cast<std::uint16_t>(a_row + 1);
		out.grow = below_end > visible_rows
		               ? static_cast<std::uint16_t>(below_end - visible_rows)
		               : 0;
	} else if (a_row >= height) {
		out.row = static_cast<std::uint16_t>(a_row - height);
	} else {
		return out;                  // neither fits: nothing, by design
	}

	// The column: the anchor's, shifted left so the box never runs past the
	// right edge. `measure_overlay` already capped the box at the terminal's
	// width, so the shift never needs to go below column zero.
	const int width = box.box_columns();
	int start = static_cast<int>(anchor.cursor_column);
	if (start + width > static_cast<int>(in.columns))
		start = static_cast<int>(in.columns) - width;
	if (start < 0)
		start = 0;
	out.column = static_cast<std::uint16_t>(start);
	out.shown = true;
	return out;
}

// The columns of a right prompt, zero for one that is not drawn: it is one line, and
// zsh draws none with a tab either.
int right_width(const layout_input& in, std::string_view text) {
	return text.empty() || text.find_first_of("\n\t") != std::string_view::npos
	           ? 0
	           : grapheme::display_width(text, in.width);
}

// The right prompt's bytes from `column` on `row`: its escapes move the pen,
// starting from the prompt's, exactly as the left prompt's do in the walk.
void paint_right_prompt(surface& screen, cluster_pool& pool, const layout_input& in,
                        std::string_view text, std::uint16_t row, std::uint16_t column) {
	style pen = in.prompt_pen;
	std::size_t from = 0;
	const auto flush = [&](std::size_t to) {
		if (to <= from)
			return;
		const std::string_view run = text.substr(from, to - from);
		screen.write(pool, row, column, run, pen, in.width);
		column = static_cast<std::uint16_t>(column + grapheme::display_width(run, in.width));
	};
	std::size_t i = 0;
	while (i < text.size()) {
		if (static_cast<unsigned char>(text[i]) == 0x1B) {
			const std::size_t length = grapheme::measure_detail::escape_length(text, i);
			if (length != 0) {
				flush(i);
				pen = apply_sgr(text.substr(i, length), pen);
				i += length;
				from = i;
				continue;
			}
		}
		++i;
	}
	flush(text.size());
}

// Which content row the top of the screen shows (layout.h, decision 4):
// centred on the cursor, clamped to the content's two ends, and derived rather
// than remembered.
std::uint16_t first_visible_row(const geometry& content, std::uint16_t rows) {
	if (content.content_rows <= rows)
		return 0;
	const int centred = static_cast<int>(content.cursor_row) - static_cast<int>(rows) / 2;
	const int furthest = static_cast<int>(content.content_rows) - static_cast<int>(rows);
	return static_cast<std::uint16_t>(std::clamp(centred, 0, furthest));
}

// The overlay's box (#270), painted OVER whatever the walk composed there - or
// onto the grown blank rows, which `resize` left hard, so the blitter
// positions to them rather than wrapping into them. Painted AFTER the walk
// and the pager copy so nothing repaints over it, and BEFORE the cursor
// placement below so it provably cannot move the cursor: nothing past this
// block reads the overlay. It never paints above the surface's origin -
// `widget.row` is a screen coordinate and the placement rule never goes
// above screen row zero.
//
// THE BORDER IS DIM, AND DERIVED RATHER THAN CHOSEN BY THE PRODUCER: the
// frame is furniture - it exists to separate the text from the line under
// it, not to be read - so it wears the text's own colours with the `dim`
// attribute added, #97's floor set where every terminal degrades it to
// something quieter than the text. Deriving it from the one pen the
// producer already hands over means any producer's palette gets a matching
// subdued frame for free, and `overlay_input` needs no second pen field
// and no second decision. Reverse video was rejected for the border AND
// for the text: the pager's selection bar wears reverse, and a box that
// wore it too would read as something selected, which an unsolicited
// annotation is not - the border now does the delimiting that reverse did
// when the overlay was one bare row.
//
// EACH GLYPH IS ITS OWN `write`, and that is not a loop that allocates:
// the box characters intern into `pool` once ever (the pool grows to the
// set of distinct clusters that have ever been on screen and dedupes), so
// a repaint with the box on it is lookups, exactly like a repaint of the
// prompt. Writes past the right edge are skipped by the guard below -
// clipping a clamped-to-zero box that is still too wide - which is
// `write`'s own clip contract applied a column early.
void paint_overlay(surface& screen, cluster_pool& pool, const layout_input& in,
                   const overlay_shape& box, const overlay_placement& widget) {
	const std::uint16_t height = box.box_rows();
	LESH_ASSERT(static_cast<std::uint16_t>(widget.row + height) <= screen.rows());
	// The text's pen is the producer's id resolved over the pen the input
	// carries, the way a span's id is resolved over the text pen.
	const style text_pen = in.theme == nullptr
	                           ? in.overlay.pen
	                           : in.theme->over(in.overlay.style_id, in.overlay.pen);
	style frame_pen = text_pen;
	frame_pen.attrs |= attribute::dim;
	const std::uint16_t left = widget.column;
	const std::uint16_t right =
		static_cast<std::uint16_t>(left + 1 + box.text_width + 2);
	const auto put = [&](std::uint16_t row, std::uint16_t column,
	                     std::string_view glyph, const style& pen) {
		if (column >= screen.columns())
			return column;
		return screen.write(pool, row, column, glyph, pen, in.width);
	};
	// Repeats `glyph` from `column` up to (not including) `until`. Until the
	// glyph stops advancing, too: under a width policy that makes `─` two
	// columns the last one may not fit before the edge, and `write` then
	// answers the column it was given.
	const auto fill = [&](std::uint16_t row, std::uint16_t column, std::uint16_t until,
	                      std::string_view glyph, const style& pen) {
		while (column < until && column < screen.columns()) {
			const std::uint16_t next = put(row, column, glyph, pen);
			if (next == column)
				break;
			column = next;
		}
		return column;
	};
	const auto rule = [&](std::uint16_t row, std::string_view head,
	                      std::string_view tail) {
		const std::uint16_t column = put(row, left, head, frame_pen);
		fill(row, column, right, "─", frame_pen);
		put(row, right, tail, frame_pen);
	};

	// A ROW TOO WIDE IS CUT AND SAYS SO: the clusters that fit before an
	// ellipsis, then the ellipsis, so the right border stays on screen and
	// the reader can see the row did not end there. A text area narrower
	// than the ellipsis itself keeps what fits and nothing else.
	constexpr std::string_view ellipsis = "…";
	const int ellipsis_width = grapheme::display_width(ellipsis, in.width);

	rule(widget.row, "╭", "╮");
	overlay_rows rows{in.overlay.text};
	std::uint16_t row = static_cast<std::uint16_t>(widget.row + 1);
	for (std::string_view text; rows.next(text); ++row) {
		std::uint16_t column = put(row, left, "│", frame_pen);
		column = put(row, column, " ", text_pen);
		if (grapheme::display_width(text, in.width) > box.text_width) {
			const bool marked = box.text_width >= ellipsis_width;
			const int keep = marked ? box.text_width - ellipsis_width : box.text_width;
			text = text.substr(0, fitting_prefix(text, keep, in.width));
			if (column < screen.columns())
				column = screen.write(pool, row, column, text, text_pen, in.width);
			if (marked)
				column = put(row, column, ellipsis, text_pen);
		} else if (column < screen.columns()) {
			column = screen.write(pool, row, column, text, text_pen, in.width);
		}
		// The padding: a short row is filled out to the box's width in the
		// text's own pen, so a themed background is one solid block.
		fill(row, column, right, " ", text_pen);
		put(row, right, "│", frame_pen);
	}
	rule(static_cast<std::uint16_t>(widget.row + height - 1), "╰", "╯");

	// A wide cluster half-covered at either edge would leave a row
	// malformed: a base whose continuation column now holds box text, or a
	// continuation whose base the box overwrote. Blank the orphan on every
	// row the box touches, keeping its pen, so each one is still a
	// well-formed grid for the differ and the blitter.
	const std::uint16_t past = static_cast<std::uint16_t>(right + 1);
	for (std::uint16_t touched = widget.row;
	     touched < static_cast<std::uint16_t>(widget.row + height); ++touched) {
		if (left > 0) {
			cell& before = screen.at(touched, static_cast<std::uint16_t>(left - 1));
			if (before.width > 1) {
				before.glyph = grapheme_ref::blank();
				before.width = 1;
			}
		}
		if (past < screen.columns()) {
			cell& after = screen.at(touched, past);
			if (after.glyph.is_continuation()) {
				after.glyph = grapheme_ref::blank();
				after.width = 1;
			}
		}
	}
}

// The picker's rows into its panel window and its selection into a slot
// (`picker_scratch`): assigned into what the scratch holds, so a warm paint
// reaches no heap.
void fill_picker(picker_scratch& scratch, const picker_state& picker) {
	scratch.slot.selected = picker.selected;
	scratch.slot.first = picker.first;
	scratch.slot.filter = picker.filter;
	// The same answer as last paint: the selection moved inside the window, or
	// the query's cursor did, and the rows are the copy already made.
	if (picker.answer != 0 && scratch.answer == picker.answer)
		return;
	scratch.answer = picker.answer;
	scratch.full_answer = 0;   // the full look's copy is gone
	panel_window& window = scratch.window;
	window.begin();
	window.label.assign(picker.label);
	window.first = picker.first;
	window.total = picker.total;
	window.filter = picker.filter;
	const std::size_t rows = std::min(picker.row_count, picker.rows.size());
	for (std::size_t r = 0; r < rows; ++r) {
		const picker_row& one = picker.rows[r];
		window.add_row();
		(void)window.add_cell(one.text);
		const std::size_t last =
			std::min<std::size_t>(static_cast<std::size_t>(one.first_span) + one.span_count,
			                      picker.spans.size());
		for (std::size_t s = one.first_span; s < last; ++s)
			window.add_span(picker.spans[s].start, picker.spans[s].end);
	}
}

// THE FULL LOOK'S ROWS (ADR-0023 step 5): one cell per option column, the
// duration on the theme's scale and a failed exit status on its top step; or,
// in the Inspect view, the selected row's facts as lines.
void fill_picker_full(picker_scratch& scratch, const picker_state& picker) {
	panel_slot_state& slot = scratch.slot;
	slot.selected = picker.selected;
	slot.first = picker.first;
	slot.filter = picker.filter;
	slot.view = picker.view;
	slot.query.assign(picker.query);
	slot.query_cursor = picker.cursor;
	if (picker.answer != 0 && scratch.full_answer == picker.answer && scratch.full_view == picker.view
	    && (picker.view == 0 || scratch.full_selected == picker.selected))
		return;
	scratch.answer = 0;   // the plain look's copy is gone
	scratch.full_answer = picker.answer;
	scratch.full_view = picker.view;
	scratch.full_selected = picker.selected;
	panel_window& window = scratch.window;
	tl::small_string& text = scratch.format;
	window.begin();
	window.label.assign(picker.label);
	window.mode.assign(picker.mode);
	window.first = picker.first;
	window.total = picker.total;
	window.filter = picker.filter;
	const std::size_t rows = std::min(picker.row_count, picker.rows.size());
	if (picker.view == 0) {
		// ONE CELL PER ITEM OF THE ROW TEMPLATE (#414): a literal's text, or a
		// field's value with its prefix and postfix when it has one.
		const row_template& row = scratch.row;
		panel_column scale;
		scale.scale = duration_scale;
		scale.scaled = true;
		for (std::size_t r = 0; r < rows; ++r) {
			const picker_row& one = picker.rows[r];
			window.add_row();
			// The groups this row shows (#431): a field has a value when its
			// cell would not be blank.
			const std::uint8_t shown = row.shown_groups([&](std::uint8_t field) {
				switch (static_cast<panel_field>(field)) {
					case panel_field::command: return !one.text.empty();
					case panel_field::duration: return one.duration_ms >= 0;
					case panel_field::age: return one.time > 0 && picker.now > 0;
					case panel_field::status: return one.has_status;
					case panel_field::path: return !one.path.empty();
				}
				return false;
			});
			for (std::size_t c = 0; c < row.count; ++c) {
				const row_item& item = row.items[c];
				if (row_template::hidden(item, shown)) {
					(void)window.add_cell({});
					continue;
				}
				if (item.literal()) {
					(void)window.add_cell(row.text(item));
					continue;
				}
				text.clear();
				std::uint8_t role = no_role;
				// A field whose template names a role wears it, value or not.
				const bool own = item.role == row_role_own || item.role == row_role_kind;
				switch (static_cast<panel_field>(item.field)) {
					case panel_field::command: {
						const std::string_view value = one.text;
						const bool affixed = item.affixed() && !value.empty();
						(void)window.add_cell(affixed ? row.prefix(item) : value);
						const auto base = static_cast<std::uint32_t>(affixed ? item.prefix_length : 0);
						if (affixed) {
							window.append_to_cell(value);
							window.append_to_cell(row.postfix(item));
						}
						if (!item.match)
							continue;
						const std::size_t last = std::min<std::size_t>(
							static_cast<std::size_t>(one.first_span) + one.span_count, picker.spans.size());
						for (std::size_t s = one.first_span; s < last; ++s)
							window.add_span(base + picker.spans[s].start, base + picker.spans[s].end);
						continue;
					}
					case panel_field::duration:
						if (one.duration_ms >= 0) {
							format_duration(one.duration_ms, text);
							if (own)
								role = static_cast<std::uint8_t>(scale_role(scale, one.duration_ms));
						}
						break;
					case panel_field::age:
						if (one.time > 0 && picker.now > 0)
							format_age(std::max<std::int64_t>(0, picker.now - one.time), text);
						break;
					case panel_field::status:
						if (one.has_status) {
							char digits[16];
							const int n = std::snprintf(digits, sizeof digits, "%d", one.status);
							text.assign(digits, n > 0 ? static_cast<std::size_t>(n) : 0);
							if (one.status != 0)
								role = static_cast<std::uint8_t>(panel_role::scale_5);
						}
						break;
					case panel_field::path:
						text.assign(one.path);
						break;
				}
				if (item.affixed() && !text.empty()) {
					(void)window.add_cell(row.prefix(item), 0, role);
					window.append_to_cell(text);
					window.append_to_cell(row.postfix(item));
				} else {
					(void)window.add_cell(text, 0, role);
				}
			}
		}
		return;
	}
	// Inspect: the selected row, one fact a line.
	const std::size_t at = picker.selected_row();
	if (at >= rows)
		return;
	const picker_row& one = picker.rows[at];
	const auto line = [&](std::string_view name) {
		text.assign(name);
		for (std::size_t pad = name.size(); pad < 11; ++pad)
			text.push_back(' ');
	};
	line("command");
	for (const char c : std::string_view{one.text}) {
		if (c == '\n')
			text.append("↵");
		else
			text.push_back(c == '\t' ? ' ' : c);
	}
	window.add_row();
	(void)window.add_cell(text);
	line("time");
	if (one.time_text.empty()) {
		text.append("unknown");
	} else {
		text.append(one.time_text);
		if (one.time > 0 && picker.now > 0) {
			format_age(std::max<std::int64_t>(0, picker.now - one.time), scratch.piece);
			text.append(" (");
			text.append(scratch.piece);
			text.append(")");
		}
	}
	window.add_row();
	(void)window.add_cell(text);
	line("duration");
	if (one.duration_ms >= 0) {
		format_duration(one.duration_ms, scratch.piece);
		text.append(scratch.piece);
	} else {
		text.append("unknown");
	}
	window.add_row();
	(void)window.add_cell(text);
	line("exit");
	{
		char digits[16];
		const int n = std::snprintf(digits, sizeof digits, "%d", one.status);
		text.append(std::string_view{digits, n > 0 ? static_cast<std::size_t>(n) : 0});
	}
	window.add_row();
	(void)window.add_cell(text, 0,
	                      one.status != 0 ? static_cast<std::uint8_t>(panel_role::scale_5) : no_role);
	line("directory");
	text.append(one.path.empty() ? std::string_view{"unknown"} : std::string_view{one.path});
	window.add_row();
	(void)window.add_cell(text);
	line("session");
	text.append(one.own ? "this one" : "another");
	window.add_row();
	(void)window.add_cell(text);
}

// The pens `def`'s component wears, resolved by the loop when the theme
// changed: a pointer, chosen once per paint.
const panel_pens* component_pens(const layout_input& in, const panel_definition* def) noexcept {
	const auto c = def == nullptr ? std::size_t{0} : static_cast<std::size_t>(def->config.component);
	return in.component_pen[c] != nullptr ? in.component_pen[c] : in.panel_pen;
}

// The chrome `component` wears: the loop's, made when an input changed, or
// with no loop (a test's input) the global chrome under the component's
// default.
const panel_chrome& chrome_of_component(const layout_input& in, ui_component component) {
	const auto c = static_cast<std::size_t>(component);
	if (const panel_chrome* mine = in.component_chrome[c]; mine != nullptr)
		return *mine;
	const panel_chrome& global = in.chrome == nullptr ? default_panel_chrome : *in.chrome;
	if (default_component_chrome(component).set == 0)
		return global;
	thread_local std::array<panel_chrome, ui_component_count> made{};
	made[c] = resolve_chrome(global, default_component_chrome(component));
	return made[c];
}

const panel_chrome& chrome_of_definition(const layout_input& in, const panel_definition* def) {
	return chrome_of_component(in, def == nullptr ? ui_component::panel : def->config.component);
}

// A panel's paint context from its layout input.
panel_paint paint_of(const layout_input& in, const layout_input::panel_input& one) {
	panel_paint paint;
	paint.definition = one.definition;
	paint.slot = one.slot;
	paint.window = one.window;
	paint.pens = component_pens(in, one.definition);
	paint.chrome = &chrome_of_definition(in, one.definition);
	paint.theme = in.theme;
	paint.kinds = in.kinds;
	paint.ascii = in.ascii;
	paint.focused = one.focused;
	paint.width = in.width;
	return paint;
}

bool is_band(const panel_definition& def) noexcept {
	return def.config.placement != panel_placement::floating;
}

// ---------------------------------------------------------------------------
// THE COMPLETION POPUP (#381, ADR-0023 step 3): the pager's candidates drawn
// by the panel core as a float at the start of the completed word.
// ---------------------------------------------------------------------------

bool shows_popup(const layout_input& in) noexcept {
	return in.pager != nullptr && in.pager->showing() && in.pager->menu == complete_menu::popup;
}

// The kind (ADR-0023 B4): where the name came from first, a command being a
// command whichever table holds it, then what the file is.
panel_item_kind popup_kind(const pager_candidate& one) noexcept {
	switch (static_cast<pager_origin>(one.origin)) {
		case pager_origin::command:
		case pager_origin::builtin:
		case pager_origin::function:
		case pager_origin::alias: return panel_item_kind::command;
		case pager_origin::variable: return panel_item_kind::variable;
		case pager_origin::option: return panel_item_kind::option;
		case pager_origin::branch: return panel_item_kind::branch;
		case pager_origin::danger:
		case pager_origin::none: break;
	}
	switch (one.kind) {
		case pager_kind::directory: return panel_item_kind::directory;
		case pager_kind::executable: return panel_item_kind::executable;
		case pager_kind::symlink: return panel_item_kind::symlink;
		case pager_kind::file: return panel_item_kind::file;
		case pager_kind::plain:
		case pager_kind::word: break;
	}
	return panel_item_kind::none;
}

// The `origin` field: which table a command name came from, when `c` alone
// does not say.
std::string_view popup_origin(const pager_candidate& one) noexcept {
	switch (static_cast<pager_origin>(one.origin)) {
		case pager_origin::builtin: return "builtin";
		case pager_origin::function: return "function";
		case pager_origin::alias: return "alias";
		default: return {};
	}
}

// The `source` field: what produced the candidate.
std::string_view popup_source(const pager_candidate& one) noexcept {
	switch (static_cast<pager_origin>(one.origin)) {
		case pager_origin::command:
		case pager_origin::builtin:
		case pager_origin::function:
		case pager_origin::alias: return "command";
		case pager_origin::variable: return "variable";
		case pager_origin::option: return "option";
		case pager_origin::branch: return "branch";
		case pager_origin::danger:
		case pager_origin::none: break;
	}
	switch (one.kind) {
		case pager_kind::directory: return "directory";
		case pager_kind::executable:
		case pager_kind::symlink:
		case pager_kind::file: return "file";
		case pager_kind::plain:
		case pager_kind::word: break;
	}
	return {};
}

// The `description` field: the candidate's own (#308), and until a source
// gives one, its origin - the only detail the completer has today.
std::string_view popup_description(const pager_state& pager, const pager_candidate& one) noexcept {
	const std::string_view own = description_of(pager, one);
	return own.empty() ? popup_origin(one) : own;
}

const popup_settings& popup_look_of(const layout_input& in) noexcept {
	static constexpr popup_settings defaults{};
	return in.popup_look == nullptr ? defaults : *in.popup_look;
}

// What `measure_popup_shape` decided: the columns that show and their widths,
// the popup's outer size, and how far left of the word's first cell its left
// edge sits so the label lines up under the word.
//
// THE COLUMNS ARE THE ROW TEMPLATE'S ITEMS (#414): `program` is the look's
// template, or its `columns` made into one, and `item[i]` is which of its items
// shown column `i` is.
struct popup_shape {
	std::uint16_t rows = 0;      // the list rows wanted, before placement
	std::uint16_t columns = 0;   // outer
	int lead = 0;
	std::uint8_t count = 0;
	const row_template* program = nullptr;
	std::array<std::uint8_t, row_template::most_items> item{};
	std::array<std::uint16_t, row_template::most_items> width{};
	std::array<std::uint8_t, row_template::most_items> gap{};
	std::array<bool, row_template::most_items> narrowed{};
	// A row with the `origin` field shows it there, so its description does
	// not fall back to it (#431: `long` showed a command's origin twice).
	bool description_falls_back = true;
	// The kind glyphs as drawn, and their widths, looked up once a paint.
	std::array<std::string_view, item_kind_count> glyph{};
	std::array<std::uint16_t, item_kind_count> glyph_width{};

	[[nodiscard]] const row_item& of(std::size_t shown) const noexcept {
		return program->items[item[shown]];
	}
	// A shown column's field, or `none` for a literal.
	[[nodiscard]] bool is(std::size_t shown, popup_field field) const noexcept {
		const row_item& one = of(shown);
		return !one.literal() && static_cast<popup_field>(one.field) == field;
	}
};

std::string_view popup_text(const popup_shape& shape, popup_field field, const pager_state& pager,
                            const pager_candidate& one) noexcept {
	switch (field) {
		case popup_field::kind: return shape.glyph[static_cast<std::size_t>(popup_kind(one))];
		case popup_field::label: return one.text;
		case popup_field::description:
			return shape.description_falls_back ? popup_description(pager, one) : description_of(pager, one);
		case popup_field::source: return popup_source(one);
		case popup_field::origin: return popup_origin(one);
	}
	return {};
}

// The popup's window config and its chrome override: the popup chrome's own
// padding (one cell left and right by default, inside a rounded border) and
// no scrollbar yet. Set before measuring, so `panel_chrome_size` answers for
// the popup as it will be drawn.
void prepare_popup(popup_scratch& scratch, const layout_input& in) {
	panel_definition& def = scratch.definition;
	def.config.component = ui_component::popup;
	def.config.placement = panel_placement::floating;
	def.config.relative = panel_relative::word_start;
	def.config.zindex = 100;
	def.config.focusable = false;
	scratch.padding = chrome_of_component(in, ui_component::popup).padding;
	def.config.chrome.set = panel_chrome_override::padding | panel_chrome_override::scrollbar;
	def.config.chrome.values.padding = scratch.padding;
	def.config.chrome.values.scrollbar = false;
}

// THE POPUP'S WIDTH (#381, owner 2026-12-21). Every configured column as wide
// as its widest candidate - over the whole list, so the popup does not change
// width as it scrolls - then, past `max_width`, the descriptions give first
// (`description`, `source`, `origin`, each dropped once it would be under
// three cells) and the label last. A column no candidate fills is left out.
//
// A ROW TEMPLATE'S ITEMS ARE THE COLUMNS (#414). A field's width counts its
// prefix and postfix on the rows it has a value; a literal is as wide as its
// text and never left out or narrowed. A column left out takes the gap after
// it along, unless it ended its group (a `columns` group), whose gap to the
// next group stays.
popup_shape measure_popup_shape(const pager_state& pager, const layout_input& in,
                                const popup_settings& look, const row_template& program,
                                const panel_size& outer, int left) {
	popup_shape shape;
	shape.program = &program;
	shape.description_falls_back = !program.shows(static_cast<std::uint8_t>(popup_field::origin));
	const std::uint16_t budget = popup_row_budget(in.rows, look.max_height);
	if (pager.candidates.empty() || budget == 0)
		return shape;
	shape.rows = static_cast<std::uint16_t>(std::min<std::size_t>(pager.candidates.size(), budget));

	const std::size_t configured = program.count;
	if (program.shows(static_cast<std::uint8_t>(popup_field::kind))) {
		const kind_glyphs& kinds = in.kinds == nullptr ? default_kind_glyphs() : *in.kinds;
		for (std::size_t k = 0; k < item_kind_count; ++k)
			shape.glyph[k] = kinds.glyph(static_cast<item_kind>(k)).pick(in.ascii);
	}

	// A kind's glyph is measured the first time a candidate of that kind is.
	constexpr std::uint16_t unmeasured = 0xFFFF;
	shape.glyph_width.fill(unmeasured);
	const auto glyph_width = [&](item_kind kind) {
		std::uint16_t& wide = shape.glyph_width[static_cast<std::size_t>(kind)];
		if (wide == unmeasured)
			wide = static_cast<std::uint16_t>(
				grapheme::string_width(shape.glyph[static_cast<std::size_t>(kind)], in.width));
		return static_cast<int>(wide);
	};
	// A literal's width, and a field's prefix and postfix, measured once.
	std::array<std::uint16_t, row_template::most_items> natural{};
	std::array<std::uint16_t, row_template::most_items> affix{};
	bool any_field = false;
	for (std::size_t c = 0; c < configured; ++c) {
		const row_item& item = program.items[c];
		if (item.literal()) {
			natural[c] = static_cast<std::uint16_t>(grapheme::string_width(program.text(item), in.width));
			continue;
		}
		any_field = true;
		if (item.affixed())
			affix[c] = static_cast<std::uint16_t>(grapheme::string_width(program.prefix(item), in.width)
			                                      + grapheme::string_width(program.postfix(item), in.width));
	}
	// The groups some row shows (#431): a group no row shows takes its
	// literals out with it.
	std::uint8_t ever = 0;
	const auto measure = [&](const pager_candidate& one) {
		if (program.groups != 0)
			ever = static_cast<std::uint8_t>(ever | program.shown_groups([&](std::uint8_t field) {
				return !popup_text(shape, static_cast<popup_field>(field), pager, one).empty();
			}));
		for (std::size_t c = 0; any_field && c < configured; ++c) {
			const row_item& item = program.items[c];
			if (item.literal())
				continue;
			const auto field = static_cast<popup_field>(item.field);
			int wide = field == popup_field::kind
			               ? glyph_width(popup_kind(one))
			               : grapheme::string_width(popup_text(shape, field, pager, one), in.width);
			if (wide > 0)
				wide += affix[c];
			natural[c] = static_cast<std::uint16_t>(std::max<int>(natural[c], std::min(wide, 0xFFFF)));
		}
	};
	for (const pager_candidate& one : pager.candidates)
		measure(one);
	// AND THE ROWS A TYPED LETTER TOOK OUT (#457), so the popup keeps its width
	// while the word is typed. A hole is a row the loop above measured.
	for (const pager_candidate& one : pager.held)
		if (!one.text.empty())
			measure(one);
	// The gap a group ends on: what separates it from the next group.
	std::array<std::uint8_t, row_template::most_items> end_gap{};
	for (std::size_t c = 0; c < configured; ++c)
		end_gap[program.items[c].group % row_template::most_items] = program.items[c].gap;
	// The columns that show, with the gap after each: its own to the next column
	// of its group, its group's last gap to another group.
	std::array<std::uint8_t, row_template::most_items> group{};
	std::array<std::uint8_t, row_template::most_items> boundary{};
	for (std::size_t c = 0; c < configured; ++c) {
		const row_item& item = program.items[c];
		const bool label = !item.literal() && static_cast<popup_field>(item.field) == popup_field::label;
		if (natural[c] == 0 && !label && !item.literal())
			continue;
		if (item.literal() && row_template::hidden(item, ever))
			continue;
		shape.item[shape.count] = static_cast<std::uint8_t>(c);
		shape.width[shape.count] = std::max<std::uint16_t>(natural[c], label ? 1 : 0);
		group[shape.count] = item.group;
		boundary[shape.count] = end_gap[item.group % row_template::most_items];
		shape.gap[shape.count] = item.gap;
		++shape.count;
	}
	const auto gap_after = [&](std::size_t i, std::size_t next) {
		return group[i] == group[next] ? shape.gap[i] : boundary[i];
	};
	const auto total = [&]() {
		int sum = 0;
		int last = -1;
		for (std::size_t i = 0; i < shape.count; ++i) {
			if (shape.width[i] == 0)
				continue;
			if (last >= 0)
				sum += gap_after(static_cast<std::size_t>(last), i);
			sum += shape.width[i];
			last = static_cast<int>(i);
		}
		return sum;
	};

	// THE WIDTH RULES (#431): a fixed width replaces the natural one, `max`
	// caps it and `min` raises it, min winning; a percentage is of the screen.
	bool typed = false;
	for (std::size_t i = 0; i < shape.count; ++i) {
		const row_item& item = shape.of(i);
		if (!item.typed())
			continue;
		typed = true;
		const std::uint16_t natural_width = shape.width[i];
		std::uint16_t w = natural_width;
		if (item.width.set()) {
			w = item.width.of(in.columns);
		} else {
			if (item.max.set())
				w = std::min(w, item.max.of(in.columns));
			if (item.min.set())
				w = std::max(w, item.min.of(in.columns));
		}
		shape.width[i] = std::max<std::uint16_t>(w, 1);
		shape.narrowed[i] = shape.width[i] < natural_width;
	}

	const int chrome = outer.columns;
	const int cap = std::min<int>(look.width_cap(in.columns), std::max(1, in.columns - 1));
	const int room = std::max(1, cap - chrome);
	// THE TRUNCATION ORDER (#431): past the room, the columns give in their
	// `shrink` order, a column without one at its field's - description 1,
	// source 2, origin 3, label 4 - and ties left to right. A column dropped
	// under three cells goes; the label and a column with a `min` narrow to
	// it (the label to one cell) and stay. A fixed width, the kind and a
	// literal never give.
	const auto rank = [&](std::size_t i) -> std::uint8_t {
		const row_item& item = shape.of(i);
		if (item.literal() || item.width.set())
			return 0;
		if (item.shrink != 0)
			return item.shrink;
		switch (static_cast<popup_field>(item.field)) {
			case popup_field::description: return 1;
			case popup_field::source: return 2;
			case popup_field::origin: return 3;
			case popup_field::label: return 4;
			case popup_field::kind: return 0;
		}
		return 0;
	};
	for (std::uint8_t giving = 1; giving <= 9 && total() > room; ++giving) {
		for (std::size_t i = 0; i < shape.count; ++i) {
			const int excess = total() - room;
			if (excess <= 0 || shape.width[i] == 0 || rank(i) != giving)
				continue;
			const row_item& item = shape.of(i);
			const bool label = shape.is(i, popup_field::label);
			if (label || item.min.set()) {
				const int floor = std::max<int>(label ? 1 : 0, item.min.set() ? item.min.of(in.columns) : 0);
				shape.width[i] = static_cast<std::uint16_t>(
					std::max(floor, std::min<int>(shape.width[i], shape.width[i] - excess)));
				shape.narrowed[i] = true;
			} else if (shape.width[i] - excess >= 3) {
				shape.width[i] = static_cast<std::uint16_t>(shape.width[i] - excess);
				shape.narrowed[i] = true;
			} else {
				shape.width[i] = 0;
			}
		}
	}
	// `fill` (#431): the room left goes to the fill columns, each up to its max.
	if (typed) {
		std::size_t fills = 0;
		for (std::size_t i = 0; i < shape.count; ++i)
			fills += shape.width[i] != 0 && shape.of(i).fill ? 1 : 0;
		for (std::size_t pass = 0; fills != 0 && pass < 2 && total() < room; ++pass) {
			const int left = room - total();
			int share = left / static_cast<int>(fills);
			int extra = left % static_cast<int>(fills);
			for (std::size_t i = 0; i < shape.count; ++i) {
				const row_item& item = shape.of(i);
				if (shape.width[i] == 0 || !item.fill)
					continue;
				int grown = shape.width[i] + share + (extra > 0 ? 1 : 0);
				if (extra > 0)
					--extra;
				if (item.max.set())
					grown = std::min<int>(grown, std::max<int>(shape.width[i], item.max.of(in.columns)));
				shape.width[i] = static_cast<std::uint16_t>(grown);
			}
		}
	}
	// `cut` ends a narrowed value without the `…`.
	for (std::size_t i = 0; typed && i < shape.count; ++i)
		if (shape.of(i).cut == row_cut::cut)
			shape.narrowed[i] = false;
	// The dropped columns go, so the gaps reach the ones that show.
	std::uint8_t kept = 0;
	for (std::size_t i = 0; i < shape.count; ++i) {
		if (shape.width[i] == 0)
			continue;
		shape.item[kept] = shape.item[i];
		shape.width[kept] = shape.width[i];
		shape.narrowed[kept] = shape.narrowed[i];
		shape.gap[kept] = shape.gap[i];
		group[kept] = group[i];
		boundary[kept] = boundary[i];
		++kept;
	}
	shape.count = kept;
	for (std::size_t i = 0; i + 1 < shape.count; ++i)
		shape.gap[i] = gap_after(i, i + 1);
	if (shape.count != 0)
		shape.gap[shape.count - 1] = 0;

	shape.columns = static_cast<std::uint16_t>(std::min<int>(cap, chrome + total()));
	// The label's first cell under the word's.
	shape.lead = left;
	for (std::size_t i = 0; i < shape.count && !shape.is(i, popup_field::label); ++i)
		shape.lead += shape.width[i] + shape.gap[i];
	return shape;
}

// The first candidate a window of `rows` shows: the pager's scroll, moved just
// enough to keep the selection in it.
std::size_t popup_first(const pager_state& pager, std::size_t rows) noexcept {
	const std::size_t count = pager.candidates.size();
	if (rows == 0 || count <= rows)
		return 0;
	std::size_t first = std::min<std::size_t>(pager.scroll_row, count - rows);
	const std::size_t selected = pager.unselected ? 0 : pager.selected;
	if (selected < first)
		first = selected;
	else if (selected >= first + rows)
		first = selected - rows + 1;
	return first;
}

// Fills `scratch` for a popup `rows` list rows tall: one list node with the
// shape's columns, a scrollbar in place of the right padding when the list is
// longer than the window, and only the visible rows in the window.
// Whether `one` is a name in the pager's link directory (#410): a path kind
// from no other table, spelled as it is on disk - a name the completer had to
// quote is shown quoted and left unlinked.
bool linkable(const pager_candidate& one) noexcept {
	switch (one.kind) {
		case pager_kind::directory:
		case pager_kind::executable:
		case pager_kind::symlink:
		case pager_kind::file:
			break;
		default:
			return false;
	}
	if (one.origin != static_cast<std::uint8_t>(pager_origin::none))
		return false;
	const std::string_view text{one.text};
	return !text.empty() && text.find_first_of("\\'\"") == std::string_view::npos;
}

void fill_popup(popup_scratch& scratch, const popup_shape& shape, const pager_state& pager,
                const popup_settings& look, std::uint16_t rows, std::string_view link_host,
                bool links) {
	links = links && !pager.link_directory.empty();
	const std::size_t first = popup_first(pager, rows);
	// THE SCROLLBAR TAKES A CELL OF THE RIGHT PADDING, inside the border, so
	// the popup is as wide with it as without; with no right padding there is
	// no cell to take, and no scrollbar.
	const bool bar = look.scrollbar && pager.candidates.size() > rows && scratch.padding[1] > 0;
	panel_definition& def = scratch.definition;
	def.config.chrome.values.padding = scratch.padding;
	if (bar)
		--def.config.chrome.values.padding[1];
	def.config.chrome.values.scrollbar = bar;
	if (def.views.empty())
		def.views.emplace_back();
	panel_tree& tree = def.views[0].tree;
	tree.clear();
	panel_node list;
	list.kind = panel_component::list;
	// A ONE-CELL KIND COLUMN FIRST, one cell from the label (the default
	// look), is the list's own kind prefix: one write a row rather than a
	// cell with its own clip.
	//
	// Only the plain `{kind}`: an affix, a role or a style of its own makes it
	// a column like any other.
	const bool plain_kind = shape.count > 1 && shape.is(0, popup_field::kind) && !shape.of(0).affixed()
	                        && !shape.of(0).styled && shape.of(0).role == row_role_own
	                        && shape.of(0).within == row_no_group;
	const std::size_t from = plain_kind && shape.width[0] == 1 && shape.gap[0] == 1 ? 1 : 0;
	list.kinds = from == 1;
	const std::uint16_t root = tree.add(list);
	const row_template& program = *shape.program;
	for (std::size_t i = from; i < shape.count; ++i) {
		const row_item& item = shape.of(i);
		panel_column column;
		column.width.fixed.cells = shape.width[i];
		column.gap = shape.gap[i];
		column.ellipsis = shape.narrowed[i];
		column.styled = item.styled;
		column.pen = item.pen;
		// The quiet fields line up on the right, whatever they wear.
		const auto field = static_cast<popup_field>(item.field);
		const bool right = !item.literal()
		                   && (field == popup_field::description || field == popup_field::source
		                       || field == popup_field::origin);
		column.align = right ? panel_align::right : panel_align::left;
		column.role = item.role == row_role_own || item.role == row_role_kind
		                  ? panel_role::panel
		                  : static_cast<panel_role>(item.role);
		(void)tree.add_column(root, column);
	}

	panel_window& window = scratch.window;
	window.begin();
	window.first = first;
	window.total = pager.candidates.size();
	const std::size_t end = std::min<std::size_t>(first + rows, pager.candidates.size());
	for (std::size_t i = first; i < end; ++i) {
		const pager_candidate& one = pager.candidates[i];
		const panel_item_kind kind = popup_kind(one);
		window.add_row(0, static_cast<std::uint8_t>(kind));
		// The groups this row shows (#431); none asked for without groups.
		const std::uint8_t shown = program.shown_groups([&](std::uint8_t field) {
			return !popup_text(shape, static_cast<popup_field>(field), pager, one).empty();
		});
		for (std::size_t c = from; c < shape.count; ++c) {
			const row_item& item = shape.of(c);
			if (row_template::hidden(item, shown)) {
				(void)window.add_cell({});
				continue;
			}
			// The kind's own colour: the kind glyph's, or any item that asks for it.
			const bool kind_pen = item.role == row_role_kind
			                      || (item.role == row_role_own && !item.literal()
			                          && static_cast<popup_field>(item.field) == popup_field::kind);
			const bool warns = one.origin == static_cast<std::uint8_t>(pager_origin::danger) && !item.literal()
			                   && static_cast<popup_field>(item.field) == popup_field::label;
			const std::uint8_t role = kind_pen ? static_cast<std::uint8_t>(kind_role(kind))
			                          : warns  ? static_cast<std::uint8_t>(panel_role::danger)
			                                   : no_role;
			if (item.literal()) {
				(void)window.add_cell(program.text(item), 0, role);
				continue;
			}
			const auto field = static_cast<popup_field>(item.field);
			const std::string_view value = popup_text(shape, field, pager, one);
			const bool affixed = item.affixed() && !value.empty();
			(void)window.add_cell(affixed ? program.prefix(item) : value, 0, role);
			if (affixed) {
				window.append_to_cell(value);
				window.append_to_cell(program.postfix(item));
			}
			// THE LABEL LINKS TO ITS FILE (OSC 8, #410).
			if (links && field == popup_field::label && linkable(one))
				window.link_cell([&](tl::small_string& out) {
					hyperlink::append_file_uri(out, link_host, std::string_view{pager.link_directory},
					                           std::string_view{one.text});
				});
			if (!item.match || field != popup_field::label)
				continue;
			const std::uint32_t base = affixed ? item.prefix_length : 0;
			for (std::uint32_t s = 0; s < one.span_count; ++s) {
				const std::size_t at = one.first_span + s;
				if (at < pager.spans.size())
					window.add_span(base + pager.spans[at].start, base + pager.spans[at].end);
			}
		}
	}

	panel_slot_state& slot = scratch.slot;
	slot.selected = pager.unselected ? static_cast<std::size_t>(-1) : pager.selected;
	slot.first = first;
	slot.replace_from = pager.replace_from;
	slot.replace_to = pager.replace_to;
}

// The rows `text` wraps to at `columns` cells, the text component's word
// rule (`wrap_line`); at most `most`.
std::uint16_t wrapped_rows(std::string_view text, int columns, std::uint16_t most,
                           const grapheme::width_policy& policy) {
	if (text.empty() || columns <= 0)
		return 0;
	std::uint16_t rows = 0;
	std::size_t at = 0;
	while (at < text.size() && rows < most) {
		at = wrap_line(text, at, columns, policy, true).next;
		++rows;
	}
	return rows;
}

// THE DOCUMENTATION WINDOW (#381): the selected candidate's whole description,
// wrapped, in a box beside the popup - right of it when it fits there, else
// left, else on the wider side - its top level with the popup's (its bottom,
// above the line). `room_below` is how many rows the frame may reach under the
// popup's top. Empty when nothing is selected or it has no description.
rect place_doc(popup_scratch& scratch, const pager_state& pager, const layout_input& in,
               const popup_settings& look, const rect& popup, bool above, int room_below) {
	if (!look.doc || pager.unselected || pager.selected >= pager.candidates.size())
		return {};
	const std::string_view text = popup_description(pager, pager.candidates[pager.selected]);
	if (text.empty())
		return {};
	// The box's chrome is the popup's: its border and its padding.
	const panel_chrome& chrome = chrome_of_component(in, ui_component::popup);
	const int framed = chrome.border != border_style::none ? 2 : 0;
	const int side = framed + chrome.padding[1] + chrome.padding[3];
	const int ends = framed + chrome.padding[0] + chrome.padding[2];
	const int right_room = static_cast<int>(in.columns) - popup.right();
	const int left_room = popup.column;
	const int want = std::min<int>(grapheme::string_width(text, in.width) + side, look.doc_max_width);
	const bool right = right_room >= want || right_room >= left_room;
	const int columns = std::min(want, right ? right_room : left_room);
	if (columns < side + 2)
		return {};
	const int most_rows = above ? popup.bottom() : room_below;
	const std::uint16_t rows = wrapped_rows(
		text, columns - side,
		static_cast<std::uint16_t>(std::clamp<int>(std::min<int>(look.doc_max_height, most_rows - ends), 0, 0xFFFF)),
		in.width);
	if (rows == 0)
		return {};
	rect at;
	at.rows = static_cast<std::uint16_t>(rows + ends);
	at.columns = static_cast<std::uint16_t>(columns);
	at.column = static_cast<std::uint16_t>(right ? popup.right() : popup.column - columns);
	at.row = static_cast<std::uint16_t>(above ? popup.bottom() - rows : popup.row);

	panel_definition& def = scratch.doc_definition;
	def.config.component = ui_component::popup;
	def.config.placement = panel_placement::floating;
	def.config.focusable = false;
	def.config.zindex = 100;
	def.config.chrome.set = 0;
	if (def.views.empty())
		def.views.emplace_back();
	panel_tree& tree = def.views[0].tree;
	tree.clear();
	panel_node node;
	node.kind = panel_component::text;
	node.wrap = true;
	node.wrap_words = true;
	node.text_role = panel_role::doc;
	(void)tree.add(node);
	panel_window& window = scratch.doc_window;
	window.begin();
	window.total = 1;
	window.add_row();
	(void)window.add_cell(text);
	return at;
}

} // namespace

layout lay_out(cluster_pool& pool, const layout_input& in) {
	layout made;
	lay_out(pool, in, made);
	return made;
}

void lay_out(cluster_pool& pool, const layout_input& in, layout& made) {
	// BACK TO A FRESH LAYOUT'S VALUE FIRST, keeping only capacity (#293). Every
	// field is reset here, before anything reads it, so nothing the caller's
	// object held can reach the picture: every surface shrinks to nothing (its
	// vectors keep their storage) and its cursor goes back to a new surface's.
	// Only the panel slots the last picture used are touched - the slots past
	// `panel_count` are empty by construction - so a picture with no panels
	// pays one loop that does not run.
	made.content_rows = 0;
	made.first_visible_row = 0;
	made.cursor_row = 0;
	made.cursor_column = 0;
	made.pager_rows = 0;
	made.above_rows = 0;
	made.reserve_rows = 0;
	made.popup_rect = rect{};
	made.popup_over = false;
	made.popup_stood = popup_stands::nowhere;
	made.popup_slot = 0;
	made.rest_hidden = false;
	made.right_rows = 0;
	made.doc_rect = rect{};
	made.prompt_marks.clear();
	made.prompt_marks.aid = in.mark_aid;
	made.screen.resize(0, 0);
	made.screen.cursor() = cursor_placement{};
	for (std::uint8_t i = 0; i < made.panel_count; ++i) {
		made.panels[i].resize(0, 0);
		made.panels[i].cursor() = cursor_placement{};
		made.panel_rects[i] = rect{};
	}
	made.panel_count = 0;
	made.page_shown = false;

	// A size nobody has reported is not a size. An empty layout diffs to
	// nothing and paints nothing, which is the honest answer before the loop's
	// first winsize query.
	if (in.columns == 0 || in.rows == 0)
		return;

	// THE BANDS FIRST, and that ordering is the decision (#138, layout.h note 6;
	// ADR-0023 section 3). Their rows come off the terminal's height BEFORE the
	// edit view is windowed, so a long list narrows the window the buffer
	// scrolls in rather than pushing the edit line off the screen. Each renders
	// into a surface of its own (A-6); this file only composites.
	//
	// THE PAGER AND THE PICKER ARE THE FIRST BAND (step 2): below, at most
	// `pager_row_budget` rows (half the screen, never the last row - the
	// completion panel's `max_height = 0.5`), nearest the edit line.
	std::uint16_t below = 0;
	std::uint16_t above = 0;
	// The picker's band above the line (`placement = "above"`), and its query
	// row holding the terminal cursor (`input = "panel"`).
	bool picker_above = false;
	bool picker_cursor = false;
	{
		surface& page = made.panels[0];
		if (in.picker != nullptr && in.picker->active
		    && (!in.picker->options.plain() || in.picker->view != 0)) {
			// THE HISTORY PANEL'S FULL LOOK (ADR-0023 step 5): its definition
			// from the options, rebuilt only when they change; a band of the
			// chrome plus the list rows the options give, the same height in
			// every view so Inspect does not move the line.
			const panel_options& options = in.picker->options;
			const panel_definition* base =
				in.picker_definition != nullptr ? in.picker_definition : &default_picker_panel();
			picker_scratch& scratch = made.picker;
			if (!scratch.built || scratch.built_from != base || !(scratch.built_for == options)
			    || !(std::string_view{scratch.definition.hints} == std::string_view{base->hints})) {
				make_history_panel(scratch.definition, *base, options);
				scratch.row = options.effective_row();
				scratch.built = true;
				scratch.built_from = base;
				scratch.built_for = options;
				scratch.full_answer = 0;
			}
			fill_picker_full(scratch, *in.picker);
			panel_paint paint;
			paint.definition = &scratch.definition;
			paint.slot = &scratch.slot;
			paint.window = &scratch.window;
			paint.pens = component_pens(in, &scratch.definition);
			paint.chrome = &chrome_of_definition(in, &scratch.definition);
			paint.theme = in.theme;
			paint.kinds = in.kinds;
			paint.ascii = in.ascii;
			paint.focused = true;
			paint.width = in.width;
			const int wanted = options.chrome_rows() + picker_list_rows(in.rows, options);
			const auto height =
				static_cast<std::uint16_t>(std::clamp(wanted, 0, std::max(0, static_cast<int>(in.rows) - 1)));
			if (height != 0) {
				render_panel(page, pool, paint, height, in.columns);
				picker_above = options.above;
				picker_cursor = !options.input_on_line;
			}
		} else if (in.picker != nullptr && in.picker->active) {
			// THE PICKER IS ITS PANEL (step 4): `history` or `directories`, a
			// band as tall as its header and the rows its window holds, held to
			// the band's half of the screen by the definition's height.
			fill_picker(made.picker, *in.picker);
			panel_paint paint;
			paint.definition =
				in.picker_definition != nullptr ? in.picker_definition : &default_picker_panel();
			paint.slot = &made.picker.slot;
			paint.window = &made.picker.window;
			paint.pens = component_pens(in, paint.definition);
			paint.chrome = &chrome_of_definition(in, paint.definition);
			paint.theme = in.theme;
			paint.kinds = in.kinds;
			paint.ascii = in.ascii;
			paint.focused = true;
			paint.width = in.width;
			const panel_chrome& theme = *paint.chrome;
			const int content = panel_chrome_size(*paint.definition, theme).rows
			                    + static_cast<int>(made.picker.window.row_count());
			const std::uint16_t height =
				band_rows(paint.definition->config, in.rows, static_cast<std::uint16_t>(in.rows - 1),
				          static_cast<std::uint16_t>(std::min(content, 0xFFFF)));
			if (height != 0)
				render_panel(page, pool, paint, height, in.columns);
		} else if (in.pager != nullptr && in.pager->showing()
		           && in.pager->menu != complete_menu::popup) {
			const pager_grid grid =
				measure_pager(*in.pager, in.columns, pager_row_budget(in.rows), in.width);
			if (!grid.empty())
				render_pager(page, pool, *in.pager, grid, in.pager_pen, in.file_colors,
				             in.width);
		} else {
			render_message(page, pool, in);
		}
		if (page.rows() != 0) {
			made.panel_count = 1;
			made.page_shown = true;
			if (picker_above)
				above = page.rows();
			else
				below = page.rows();
		} else {
			page.resize(0, 0);
			page.cursor() = cursor_placement{};
		}
	}

	// THE PANELS' BANDS, in open order with the focused one nearest the line.
	// Each takes `band_rows` of what is left, never the edit line's last row.
	// Floats are placed after the walk: they need an anchor's cell.
	std::array<std::uint8_t, panel_set::most> band_of{};   // made slot -> input index
	std::array<std::uint8_t, panel_set::most> floats{};
	std::uint8_t float_count = 0;
	std::uint8_t band_first = made.panel_count;
	if (in.panel_count != 0) {
		for (int pass = 0; pass < 2; ++pass) {
			for (std::uint8_t i = 0; i < in.panel_count; ++i) {
				const layout_input::panel_input& one = in.panels[i];
				if (one.definition == nullptr || !is_band(*one.definition)
				    || one.focused != (pass == 0))
					continue;
				if (made.panel_count >= made.panels.size())
					break;
				const int left = static_cast<int>(in.rows) - 1 - below - above;
				if (left <= 0)
					break;
				const panel_paint paint = paint_of(in, one);
				const panel_size natural = measure_panel(paint, in.columns);
				const std::uint16_t height = band_rows(one.definition->config, in.rows,
				                                       static_cast<std::uint16_t>(left), natural.rows);
				if (height == 0)
					continue;
				const std::uint8_t slot = made.panel_count++;
				band_of[slot] = i;
				render_panel(made.panels[slot], pool, paint, height, in.columns);
				if (one.definition->config.placement == panel_placement::above)
					above = static_cast<std::uint16_t>(above + height);
				else
					below = static_cast<std::uint16_t>(below + height);
			}
		}
		for (std::uint8_t i = 0; i < in.panel_count; ++i)
			if (in.panels[i].definition != nullptr && !is_band(*in.panels[i].definition))
				floats[float_count++] = i;
	}
	const std::uint8_t band_end = made.panel_count;
	// THE RESERVE (#381, B10): blank rows above the edit line, part of
	// `above`, made by an earlier popup in this line and kept until it ends.
	// Never so many that the edit line loses its last row.
	const auto reserve_room = [&]() {
		return std::max(0, static_cast<int>(in.rows) - 1 - below - above);
	};
	made.reserve_rows = static_cast<std::uint16_t>(std::min<int>(in.reserve_rows, reserve_room()));
	above = static_cast<std::uint16_t>(above + made.reserve_rows);
	// The bands never take the last row, so this is at least one.
	std::uint16_t edit_rows = static_cast<std::uint16_t>(in.rows - below - above);
	LESH_ASSERT(edit_rows >= 1);

	const geometry content =
		walker{in, [](std::uint16_t, std::uint16_t, std::string_view, const style&) {},
		       [](std::uint16_t, bool) {}}.run();

	made.content_rows = content.content_rows;
	made.cursor_row = content.cursor_row;
	made.cursor_column = content.cursor_column;
	made.first_visible_row = first_visible_row(content, edit_rows);

	std::uint16_t shown = std::min(content.content_rows, edit_rows);
	std::uint16_t top = made.first_visible_row;

	// THE COMPLETION POPUP, placed before anything is painted: a reserve it
	// makes moves the edit line down, and the frame's height must be known
	// before `resize`. The word's cell comes from a probe walk, as the
	// overlay's anchor does.
	const popup_settings& look = popup_look_of(in);
	popup_shape popup;
	popup_placement popup_at;
	panel_size popup_outer;
	std::uint16_t popup_frame_top = in.frame_top;
	if (shows_popup(in) && made.panel_count < made.panels.size()) {
		prepare_popup(made.popup, in);
		const panel_chrome& theme = chrome_of_component(in, ui_component::popup);
		popup_outer = panel_chrome_size(made.popup.definition, theme);
		// The marker's cells are the rows' lead, inside the left padding.
		const std::string_view marker = theme.marker.pick(in.ascii);
		const int marker_cells = marker.empty() ? 0 : grapheme::display_width(marker, in.width) + 1;
		popup_outer.columns = static_cast<std::uint16_t>(popup_outer.columns + marker_cells);
		// The look's row template, or its columns made into one (#414).
		const row_template* program = &look.row;
		if (look.row.empty()) {
			if (made.popup.derived.empty() || made.popup.derived_count != look.column_count
			    || made.popup.derived_from != look.columns) {
				made.popup.derived = row_from_columns(look);
				made.popup.derived_from = look.columns;
				made.popup.derived_count = look.column_count;
			}
			program = &made.popup.derived;
		}
		popup = measure_popup_shape(*in.pager, in, look, *program, popup_outer,
		                            (theme.border != border_style::none ? 1 : 0) + theme.padding[3]
		                                + marker_cells);
		layout_input probe = in;
		probe.cursor = in.pager->replace_from;
		const geometry word =
			walker{probe, [](std::uint16_t, std::uint16_t, std::string_view, const style&) {},
			       [](std::uint16_t, bool) {}}.run();
		// A reserve scrolls the screen by its rows, so the frame's top moves up
		// by them: the second placement asks about the frame as it will be.
		std::uint16_t& frame_top = popup_frame_top;
		const auto place = [&]() {
			if (popup.rows == 0 || word.cursor_row < top || word.cursor_row - top >= shown)
				return popup_placement{};
			return place_popup(static_cast<std::uint16_t>(popup.rows + popup_outer.rows), popup.columns,
			                   static_cast<std::uint16_t>(word.cursor_row - top + above),
			                   static_cast<int>(word.cursor_column) - popup.lead,
			                   static_cast<std::uint16_t>(above + shown + below), frame_top,
			                   in.rows, in.columns, look.placement,
			                   in.save_under_rows, popup_outer.rows, in.popup_stood);
		};
		popup_at = place();
		const int more = std::min<int>(popup_at.reserve, reserve_room());
		if (more > 0) {
			// The frame grows by the rows the popup lacks above the word, and
			// the edit view is laid out again under them.
			if (frame_top != no_frame_top)
				frame_top = static_cast<std::uint16_t>(std::max(0, frame_top - more));
			made.reserve_rows = static_cast<std::uint16_t>(made.reserve_rows + more);
			above = static_cast<std::uint16_t>(above + more);
			edit_rows = static_cast<std::uint16_t>(in.rows - below - above);
			made.first_visible_row = first_visible_row(content, edit_rows);
			shown = std::min(content.content_rows, edit_rows);
			top = made.first_visible_row;
			popup_at = place();
			popup_at.reserve = 0;
		} else if (popup_at.reserve > 0) {
			popup_at = popup_placement{};
		}
		// A popup shorter than its chrome has no list to show.
		if (popup_at.shown && popup_at.at.rows <= popup_outer.rows)
			popup_at = popup_placement{};
	}

	// THE OVERLAY (#232), decided HERE because a below-placement may GROW the
	// surface by up to the whole box (rows + 2) and `resize` clears - the height
	// must be known before anything is painted.
	//
	// WHY THE ANCHOR'S CELL COMES FROM A THIRD WALK rather than from
	// arithmetic on the offset: the walker is the only thing that knows where
	// a buffer offset lands on screen - the prompt's width, soft wrap, wide
	// clusters and the phantom column all move it - so the probe asks the SAME
	// function with the anchor in the cursor's seat, geometry pass only (the
	// no-op emitters). O(bytes), zero allocation, and it cannot disagree with
	// the picture because it IS the function that draws the picture.
	//
	// WHY THE PAGER WINS when both are showing: the pager is something the
	// user ASKED for - a Tab, a Ctrl-R - and is being navigated key by key;
	// the overlay is unsolicited annotation. Drawing both would either paint
	// over the menu mid-navigation or push it down a row, a reflow the overlay
	// is forbidden to cause. An overlay is an enhancement, never an
	// obligation, so it is the one suppressed. A below band of any panel
	// suppresses it for the same reason.
	overlay_placement widget;
	overlay_shape box;
	if (!in.overlay.text.empty() && below == 0 && !popup_at.shown)
		box = measure_overlay(in.overlay.text, in.columns, in.width);
	if (box.rows > 0) {
		layout_input probe = in;
		probe.cursor = position::from_byte_offset(in.overlay.anchor);
		geometry anchor =
			walker{probe, [](std::uint16_t, std::uint16_t, std::string_view, const style&) {},
			       [](std::uint16_t, bool) {}}.run();
		// An anchor the window scrolled away stays away; one on screen moves
		// down under the above bands with the rest of the edit view.
		if (anchor.cursor_row >= top) {
			anchor.cursor_row = static_cast<std::uint16_t>(anchor.cursor_row + above);
			widget = place_overlay(in, box, anchor, top, static_cast<std::uint16_t>(above + shown),
			                       in.rows);
		}
	}

	// THE FLOATS (ADR-0023 section 3): placed against the frame the bands and
	// the edit view make, at an anchor the walk answers, and allowed to grow
	// the frame downward exactly as the overlay is.
	const std::uint16_t frame_rows = static_cast<std::uint16_t>(above + shown + below);
	std::uint16_t float_grow = 0;
	std::array<std::uint8_t, panel_set::most> float_slot{};
	std::array<bool, panel_set::most> float_placed{};
	for (std::uint8_t f = 0; f < float_count; ++f) {
		if (made.panel_count >= made.panels.size())
			break;
		const layout_input::panel_input& one = in.panels[floats[f]];
		const panel_config& config = one.definition->config;
		std::uint16_t anchor_row = static_cast<std::uint16_t>(made.cursor_row - top + above);
		std::uint16_t anchor_column = made.cursor_column;
		if (config.relative == panel_relative::word_start && one.slot != nullptr) {
			layout_input probe = in;
			probe.cursor = one.slot->replace_from;
			const geometry at =
				walker{probe, [](std::uint16_t, std::uint16_t, std::string_view, const style&) {},
				       [](std::uint16_t, bool) {}}.run();
			if (at.cursor_row < top || at.cursor_row - top >= shown)
				continue;
			anchor_row = static_cast<std::uint16_t>(at.cursor_row - top + above);
			anchor_column = at.cursor_column;
		} else if (config.relative == panel_relative::line) {
			anchor_column = 0;
		} else if (config.relative == panel_relative::prompt) {
			anchor_row = above;
			anchor_column = 0;
		}
		const panel_paint paint = paint_of(in, one);
		const panel_size natural = measure_panel(paint, in.columns);
		const float_placement placed = place_float(config, natural.rows, natural.columns,
		                                           anchor_row, anchor_column, frame_rows, in.rows,
		                                           in.columns);
		if (!placed.shown)
			continue;
		const std::uint8_t slot = made.panel_count++;
		float_slot[f] = slot;
		float_placed[f] = true;
		made.panel_rects[slot] = placed.at;
		render_panel(made.panels[slot], pool, paint, placed.at.rows, placed.at.columns);
		float_grow = std::max(float_grow, placed.grow);
	}

	// The popup's picture, into a slot of its own like any float's; and its
	// documentation window beside it, in the next.
	std::uint8_t popup_slot = 0;
	std::uint8_t doc_slot = 0;
	if (popup_at.shown && made.panel_count < made.panels.size()) {
		popup_slot = made.panel_count++;
		made.panel_rects[popup_slot] = popup_at.at;
		made.popup_rect = popup_at.at;
		made.popup_over = popup_at.over;
		made.popup_stood = popup_at.stands();
		made.popup_slot = popup_slot;
		fill_popup(made.popup, popup, *in.pager, look,
		           static_cast<std::uint16_t>(popup_at.at.rows - popup_outer.rows), in.link_host,
		           in.links);
		panel_paint paint;
		paint.definition = &made.popup.definition;
		paint.slot = &made.popup.slot;
		paint.window = &made.popup.window;
		paint.pens = component_pens(in, paint.definition);
		paint.chrome = &chrome_of_component(in, ui_component::popup);
		paint.theme = in.theme;
		paint.kinds = in.kinds;
		paint.ascii = in.ascii;
		paint.width = in.width;
		render_panel(made.panels[popup_slot], pool, paint, popup_at.at.rows, popup_at.at.columns);
		float_grow = std::max(float_grow, popup_at.grow);

		// Below the line the box may reach as far down as the popup could:
		// the screen's bottom when the frame's row is known, the popup's own
		// bottom when it is not.
		const int room_below =
			popup_frame_top != no_frame_top
				? static_cast<int>(in.rows) - popup_frame_top - popup_at.at.row
				: static_cast<int>(popup_at.at.rows);
		const rect doc = look.doc && !popup_at.over && made.panel_count < made.panels.size()
		                     ? place_doc(made.popup, *in.pager, in, look, popup_at.at, popup_at.above,
		                                 room_below)
		                     : rect{};
		if (!doc.empty()) {
			doc_slot = made.panel_count++;
			made.panel_rects[doc_slot] = doc;
			made.doc_rect = doc;
			panel_paint docs;
			docs.definition = &made.popup.doc_definition;
			docs.slot = &made.popup.doc_slot;
			docs.window = &made.popup.doc_window;
			docs.pens = component_pens(in, docs.definition);
			docs.chrome = &chrome_of_component(in, ui_component::popup);
			docs.theme = in.theme;
			docs.ascii = in.ascii;
			docs.width = in.width;
			render_panel(made.panels[doc_slot], pool, docs, doc.rows, doc.columns);
			const int bottom = doc.bottom();
			if (bottom > frame_rows)
				float_grow = std::max<std::uint16_t>(float_grow, static_cast<std::uint16_t>(bottom - frame_rows));
		}
	}

	made.screen.resize(in.columns,
	                   static_cast<std::uint16_t>(frame_rows + std::max(widget.grow, float_grow)));
	made.pager_rows = below;
	made.above_rows = above;

	surface& screen = made.screen;
	// THE RIGHT PROMPT (#370, #516), zsh's placement: `right_indent` columns short of
	// the right edge, on the row a line begins on, and only with a blank column between
	// it and what that row holds - the text, a suggestion, a popup or a box. It is never
	// drawn over and pushes nothing. The walk calls this at a line's end, behind the
	// line's own cells; a cell written here moves neither the walk nor the cursor.
	const std::array<int, 2> right_widths{right_width(in, in.right_prompt),
	                                      right_width(in, in.right_continuation)};
	const auto paint_right = [&](std::uint16_t row, std::uint16_t used, std::uint32_t line) {
		const std::size_t which = line != 0 ? 1 : 0;
		const int start = static_cast<int>(in.columns) - in.right_indent - right_widths[which];
		if (right_widths[which] == 0 || start <= used || row < top || row - top >= shown)
			return;
		const auto on_screen = static_cast<std::uint16_t>(row - top + above);
		const auto reaches = [&](const rect& at) {
			return on_screen >= at.row && on_screen < at.bottom() && at.right() >= start;
		};
		if (widget.shown && reaches(rect{widget.row, widget.column, box.box_rows(), box.box_columns()}))
			return;
		for (std::uint8_t slot = band_end; slot < made.panel_count; ++slot)
			if (!(made.popup_over && slot == made.popup_slot) && reaches(made.panel_rects[slot]))
				return;
		paint_right_prompt(screen, pool, in, which != 0 ? in.right_continuation : in.right_prompt,
		                   on_screen, static_cast<std::uint16_t>(start));
		int end = in.columns;
		while (end > start && screen.at(on_screen, static_cast<std::uint16_t>(end - 1)) == blank_cell)
			--end;
		if (line < 32 && end > start) {
			made.right_rows |= std::uint32_t{1} << line;
			made.right_ends[which] = static_cast<std::uint16_t>(end);
		}
	};
	const row_end ends{paint_right};
	walker{in, [&](std::uint16_t row, std::uint16_t column, std::string_view text,
	               const style& pen) {
		       if (row < top)
			       return;
		       const std::uint16_t on_screen = static_cast<std::uint16_t>(row - top);
		       if (on_screen >= shown)
			       return;
		       screen.write(pool, static_cast<std::uint16_t>(on_screen + above), column, text, pen,
		                    in.width);
	       },
	       [&](std::uint16_t row, bool hard) {
		       // #189, and row zero is deliberately not settable: the frame's
		       // top row is where the blitter positions the cursor to, whatever
		       // the content above the window was doing. Only the rows BELOW it
		       // can be reached by writing through a wrap.
		       if (row <= top)
			       return;
		       const std::uint16_t on_screen = static_cast<std::uint16_t>(row - top);
		       if (on_screen >= shown)
			       return;
		       screen.set_row_starts_hard_line(static_cast<std::uint16_t>(on_screen + above), hard);
	       },
	       in.semantic_marks ? &made.prompt_marks : nullptr,
	       right_widths[0] + right_widths[1] != 0 ? &ends : nullptr}.run();
	// The marks, recorded in content rows, moved onto the screen with the
	// cells: the window's rows, under the above bands. A mark the view
	// scrolled away is dropped. In place, so a frame keeps no second array.
	if (made.prompt_marks.count != 0) {
		std::uint8_t kept = 0;
		for (std::uint8_t i = 0; i < made.prompt_marks.count; ++i) {
			semantic_mark one = made.prompt_marks.at[i];
			if (one.row < top || one.row - top >= shown)
				continue;
			one.row = static_cast<std::uint16_t>(one.row - top + above);
			made.prompt_marks.at[kept++] = one;
		}
		made.prompt_marks.count = kept;
	}

	// THE BANDS' CELLS, composited cell for cell rather than through `write`,
	// because each band already decided what every one of them is - re-deriving
	// them here would be a second layout engine, and the two would disagree the
	// first time a candidate was two columns wide. Each under the clip of its
	// own band, which by construction excludes the edit rows. Below bands stack
	// down from the edit view, above bands up from it.
	clip_stack clips{rect{0, 0, screen.rows(), screen.columns()}};
	std::uint16_t below_at = static_cast<std::uint16_t>(above + shown);
	std::uint16_t above_at = above;
	for (std::uint8_t slot = 0; slot < band_end; ++slot) {
		const surface& band = made.panels[slot];
		const bool up = slot >= band_first
		                    ? in.panels[band_of[slot]].definition->config.placement
		                          == panel_placement::above
		                    : picker_above;
		rect at{0, 0, band.rows(), in.columns};
		if (up) {
			above_at = static_cast<std::uint16_t>(above_at - band.rows());
			at.row = above_at;
		} else {
			at.row = below_at;
			below_at = static_cast<std::uint16_t>(below_at + band.rows());
		}
		made.panel_rects[slot] = at;
		if (clips.push(at)) {
			composite(screen, band, at, clips.top(), false);
			clips.pop();
		}
	}

	// THE FLOATS, after the bands, in ascending `zindex` with ties in open
	// order (Neovim's rule), clipped to the frame only: a float is the one
	// kind that may cover edit cells. The overlay (#270) sits at its zindex,
	// 50, among them.
	std::array<std::uint8_t, panel_set::most> order{};
	std::uint8_t ordered = 0;
	for (std::uint8_t f = 0; f < float_count; ++f) {
		if (!float_placed[f])
			continue;
		std::uint8_t at = ordered++;
		const std::int16_t z = in.panels[floats[f]].definition->config.zindex;
		while (at > 0 && in.panels[floats[order[at - 1]]].definition->config.zindex > z) {
			order[at] = order[at - 1];
			--at;
		}
		order[at] = f;
	}
	const auto paint_float = [&](std::uint8_t f) {
		const std::uint8_t slot = float_slot[f];
		composite(screen, made.panels[slot], made.panel_rects[slot], clips.top(), true);
	};
	std::uint8_t next = 0;
	for (; next < ordered && in.panels[floats[order[next]]].definition->config.zindex < 50; ++next)
		paint_float(order[next]);

	// The overlay's box, painted OVER whatever the walk composed there - or
	// onto the grown blank rows, which `resize` left hard, so the blitter
	// positions to them rather than wrapping into them. Painted AFTER the walk
	// and the pager copy so nothing repaints over it, and BEFORE the cursor
	// placement below so it provably cannot move the cursor: nothing past this
	// block reads the overlay. It never paints above the surface's origin -
	// `widget.row` is a screen coordinate and the placement rule never goes
	// above screen row zero.
	if (widget.shown)
		paint_overlay(screen, pool, in, box, widget);

	for (; next < ordered; ++next)
		paint_float(order[next]);

	// WHAT THE LIST HIDES (#492), asked before the popup is painted over it: a
	// suggestion the user cannot read whole is not taken by a key.
	if (in.pager != nullptr && in.pager->showing()) [[unlikely]] {
		const int row = made.cursor_row - top + above;
		const auto lies_over_text = [&](const rect& at) {
			for (int y = std::max<int>(row, at.row); y < std::min<int>(above + shown, at.bottom()); ++y)
				for (int x = std::max<int>(y == row ? made.cursor_column : 0, at.column);
				     x < std::min<int>(in.columns, at.right()); ++x)
					if (!(screen.at(static_cast<std::uint16_t>(y), static_cast<std::uint16_t>(x)) == blank_cell))
						return true;
			return false;
		};
		made.rest_hidden = in.pager->written || content.content_rows - top > shown
		                   || (!made.popup_over && lies_over_text(made.popup_rect))
		                   || lies_over_text(made.doc_rect);
	}

	// The popup over everything, zindex 100: nothing else is open with it.
	// Over the output (#406), it is the host's to paint, outside the frame.
	if (made.popup_rect.rows != 0 && !made.popup_over)
		composite(screen, made.panels[popup_slot], made.popup_rect, clips.top(), true);
	if (made.doc_rect.rows != 0)
		composite(screen, made.panels[doc_slot], made.doc_rect, clips.top(), true);

	// The window is derived FROM the cursor, so it contains it by construction.
	LESH_ASSERT(made.cursor_row >= top
	            && static_cast<std::uint16_t>(made.cursor_row - top) < shown);
	screen.cursor().row = static_cast<std::uint16_t>(made.cursor_row - top + above);
	screen.cursor().column = made.cursor_column;
	screen.cursor().visible = true;
	// THE QUERY ROW HOLDS THE CURSOR when the history panel's query is in it
	// (ADR-0023 step 5): the panel's own cursor, moved to where the band is.
	if (picker_cursor && made.page_shown) {
		const cursor_placement& in_panel = made.panels[0].cursor();
		screen.cursor().row = static_cast<std::uint16_t>(made.panel_rects[0].row + in_panel.row);
		screen.cursor().column = in_panel.column;
	}
}

layout reflow(cluster_pool& pool, layout_input in, const resize_event& to) {
	in.columns = to.columns;
	in.rows = to.rows;
	return lay_out(pool, in);
}

} // namespace lesh::leshper
