#include "ui/rex/grid.h"

#include "substrate/grapheme.h"
#include "substrate/numeric.h"

#include <algorithm>

namespace lesh::ui::rex {

namespace {

void append_uint(tl::small_string& out, unsigned value) {
	char digits[10];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + value % 10);
		value /= 10;
	} while (value != 0);
	while (n > 0)
		out.push_back(digits[--n]);
}

unsigned parse_uint(std::string_view s, unsigned fallback) noexcept {
	// A CSI parameter, as the key decoder reads one. Past a screen's size it is
	// nonsense in a screen dump, and the fallback.
	const numeric_result read = parse_integer(s, numeric_site::csi_parameter);
	if (read.status != numeric_parse::ok || read.value > 100000)
		return fallback;
	return static_cast<unsigned>(read.value);
}

} // namespace

// ---------------------------------------------------------------------------
// Rows and the grid
// ---------------------------------------------------------------------------

std::uint16_t grid_row::length() const noexcept {
	std::size_t n = cells.size();
	while (n > 0 && cells[n - 1].kind == cell_kind::empty)
		--n;
	return static_cast<std::uint16_t>(n);
}

void grid_row::clear(std::uint16_t columns) {
	cells.clear();
	cells.resize(columns);
	text.clear();
	wrap = false;
}

screen_grid::screen_grid() {
	_pens.emplace_back();
	_links.emplace_back();
}

void screen_grid::reset(std::uint16_t columns, std::uint16_t screen_rows, std::uint16_t first,
                        std::uint16_t count) {
	_columns = columns;
	_screen_rows = screen_rows;
	_first = first;
	_rows.resize(count);
	for (grid_row& row : _rows)
		row.clear(columns);
	_pens.resize(1);
	_links.resize(1);
	cursor_row = 0;
	cursor_column = 0;
}

std::uint16_t screen_grid::intern_pen(std::string_view sgr) {
	if (sgr.empty())
		return 0;
	for (std::size_t i = 1; i < _pens.size(); ++i)
		if (_pens[i].view() == sgr)
			return static_cast<std::uint16_t>(i);
	if (_pens.size() >= 0xFFFF)
		return 0;
	_pens.emplace_back(sgr);
	return static_cast<std::uint16_t>(_pens.size() - 1);
}

std::uint16_t screen_grid::intern_link(std::string_view osc8) {
	if (osc8.empty())
		return 0;
	for (std::size_t i = 1; i < _links.size(); ++i)
		if (_links[i].view() == osc8)
			return static_cast<std::uint16_t>(i);
	if (_links.size() >= 0xFFFF)
		return 0;
	_links.emplace_back(osc8);
	return static_cast<std::uint16_t>(_links.size() - 1);
}

void screen_grid::put(grid_row& row, std::uint16_t column, std::string_view text,
                      std::uint8_t width, std::uint16_t pen, std::uint16_t link) {
	if (column >= row.cells.size())
		return;
	grid_cell& c = row.cells[column];
	c.kind = cell_kind::glyph;
	c.text_at = static_cast<std::uint16_t>(std::min<std::size_t>(row.text.size(), 0xFFFF));
	c.text_len = static_cast<std::uint8_t>(std::min<std::size_t>(text.size(), 0xFF));
	if (row.text.size() + c.text_len <= 0xFFFF)
		row.text.append(text.substr(0, c.text_len));
	else
		c.text_len = 0;
	c.width = width;
	c.pen = pen;
	c.link = link;
	if (width == 2 && column + 1u < row.cells.size()) {
		grid_cell& half = row.cells[column + 1u];
		half = grid_cell{};
		half.kind = cell_kind::glyph;
		half.width = 0;
		half.pen = pen;
		half.link = link;
	}
}

void screen_grid::crop(std::uint16_t first, std::uint16_t count) {
	const int from = std::max<int>(first, _first);
	const int to = std::min<int>(first + count, _first + static_cast<int>(_rows.size()));
	if (to <= from) {
		_rows.clear();
		_first = first;
		return;
	}
	const std::size_t drop_front = static_cast<std::size_t>(from - _first);
	if (drop_front > 0)
		std::rotate(_rows.begin(), _rows.begin() + static_cast<std::ptrdiff_t>(drop_front), _rows.end());
	_rows.resize(static_cast<std::size_t>(to - from));
	_first = static_cast<std::uint16_t>(from);
}

void screen_grid::shift_up(int rows) {
	if (rows <= 0)
		return;
	const int first = static_cast<int>(_first) - rows;
	if (first >= 0) {
		_first = static_cast<std::uint16_t>(first);
		return;
	}
	const std::size_t gone = std::min<std::size_t>(static_cast<std::size_t>(-first), _rows.size());
	std::rotate(_rows.begin(), _rows.begin() + static_cast<std::ptrdiff_t>(gone), _rows.end());
	_rows.resize(_rows.size() - gone);
	_first = 0;
}

void screen_grid::row_text(int screen_row, tl::small_string& out) const {
	if (!holds(screen_row))
		return;
	const grid_row& row = at(screen_row);
	const std::size_t start = out.size();
	for (const grid_cell& c : row.cells) {
		if (c.kind == cell_kind::glyph && c.width == 0)
			continue;
		if (c.kind == cell_kind::glyph && c.text_len != 0)
			out.append(row.text_of(c));
		else
			out.push_back(' ');
	}
	while (out.size() > start && out.view().back() == ' ')
		out.pop_back();
}

// ---------------------------------------------------------------------------
// format vt
// ---------------------------------------------------------------------------

bool parse_vt(std::string_view s, std::uint16_t columns, std::uint16_t screen_rows,
              screen_grid& out) {
	if (columns == 0 || screen_rows == 0)
		return false;
	// A RING of the screen's height: the output is every row of the scrollback
	// and the screen is the last `screen_rows` of them, so nothing older needs
	// keeping. Writes only ever reach the newest line.
	out.reset(columns, screen_rows, 0, screen_rows);
	std::size_t lines = 1;  // lines started so far; the current one is lines - 1
	const auto current = [&]() -> grid_row& {
		return out._rows[(lines - 1) % screen_rows];
	};
	const auto new_line = [&]() {
		++lines;
		current().clear(columns);
	};

	tl::small_string pen;
	tl::small_string link;
	std::uint16_t pen_id = 0;
	std::uint16_t link_id = 0;
	bool pen_dirty = false;
	bool link_dirty = false;
	int c = 0;
	bool pending = false;
	// The last glyph placed, for a cluster that continues across a run break.
	int last_column = -1;

	const auto refresh = [&]() {
		if (pen_dirty) {
			pen_id = out.intern_pen(pen.view());
			pen_dirty = false;
		}
		if (link_dirty) {
			link_id = out.intern_link(link.view());
			link_dirty = false;
		}
	};

	std::size_t i = 0;
	const std::size_t n = s.size();
	while (i < n) {
		const unsigned char ch = static_cast<unsigned char>(s[i]);
		if (ch == 0x1B) {
			last_column = -1;
			const char nx = i + 1 < n ? s[i + 1] : '\0';
			if (nx == '[') {
				std::size_t j = i + 2;
				while (j < n && !(s[j] >= 0x40 && s[j] <= 0x7E))
					++j;
				if (j >= n)
					break;
				const std::string_view params = s.substr(i + 2, j - i - 2);
				const std::string_view seq = s.substr(i, j - i + 1);
				const char fin = s[j];
				if (fin == 'm') {
					if (params.empty() || params == "0")
						pen.clear();
					else
						pen.append(seq);
					pen_dirty = true;
				} else if (fin == 'X') {
					refresh();
					grid_row& row = current();
					const int end = std::min<int>(columns, c + static_cast<int>(parse_uint(params, 1)));
					for (int k = c; k < end; ++k) {
						grid_cell& cell = row.cells[static_cast<std::size_t>(k)];
						cell = grid_cell{};
						cell.kind = cell_kind::blank;
						cell.pen = pen_id;
						cell.link = link_id;
					}
				} else if (fin == 'C') {
					c = std::min<int>(columns - 1, c + static_cast<int>(parse_uint(params, 1)));
					pending = false;
				} else if (fin == 'H') {
					const std::size_t semi = params.find(';');
					const unsigned r = parse_uint(params.substr(0, semi), 1);
					const unsigned col =
						semi == std::string_view::npos ? 1 : parse_uint(params.substr(semi + 1), 1);
					out.cursor_row = static_cast<std::uint16_t>(r > 0 ? r - 1 : 0);
					out.cursor_column = static_cast<std::uint16_t>(col > 0 ? col - 1 : 0);
				}
				i = j + 1;
				continue;
			}
			if (nx == ']') {
				std::size_t j = i + 2;
				while (j < n && s[j] != '\x07' && !(s[j] == '\x1b' && j + 1 < n && s[j + 1] == '\\'))
					++j;
				const std::string_view body = s.substr(i + 2, j - i - 2);
				if (body.starts_with("8;")) {
					link.clear();
					if (!body.ends_with(";"))
						link.append(body);
					link_dirty = true;
				}
				i = j < n && s[j] == '\x07' ? j + 1 : j + 2;
				continue;
			}
			// ESC ( B and the other two-byte forms.
			i += (nx == '(' || nx == ')' || nx == '*' || nx == '+') ? 3 : 2;
			continue;
		}
		if (ch == '\r') {
			c = 0;
			pending = false;
			last_column = -1;
			++i;
			continue;
		}
		if (ch == '\n') {
			new_line();
			pending = false;
			last_column = -1;
			++i;
			continue;
		}
		if (ch == '\t') {
			c = std::min<int>(columns - 1, (c / 8 + 1) * 8);
			pending = false;
			last_column = -1;
			++i;
			continue;
		}
		if (ch < 0x20 || ch == 0x7F) {
			++i;
			continue;
		}
		// A RUN OF TEXT, up to the next control, cut into clusters the way the
		// terminal cuts them.
		std::size_t end = i;
		while (end < n && static_cast<unsigned char>(s[end]) >= 0x20 && s[end] != 0x7F)
			++end;
		const std::string_view run = s.substr(i, end - i);
		refresh();
		for (std::size_t at = 0; at < run.size();) {
			const std::size_t next = grapheme::next_boundary(run, at);
			const std::string_view cluster = run.substr(at, next - at);
			at = next;
			const int w = grapheme::cluster_width(cluster);
			if (w == 0) {
				// A mark with nothing before it in this run joins the last glyph.
				if (last_column >= 0) {
					grid_row& row = current();
					grid_cell& prev = row.cells[static_cast<std::size_t>(last_column)];
					if (prev.text_at + prev.text_len == row.text.size()
					    && prev.text_len + cluster.size() <= 0xFF) {
						row.text.append(cluster);
						prev.text_len = static_cast<std::uint8_t>(prev.text_len + cluster.size());
					}
				}
				continue;
			}
			if (pending || c + w > columns) {
				current().wrap = true;
				new_line();
				c = 0;
				pending = false;
			}
			screen_grid::put(current(), static_cast<std::uint16_t>(c), cluster,
			                 static_cast<std::uint8_t>(w), pen_id, link_id);
			last_column = c;
			c += w;
			if (c >= columns) {
				c = columns - 1;
				pending = true;
			}
		}
		i = end;
	}

	// The screen in order: the ring's oldest live slot first. Fewer lines than
	// rows leaves the slots after them empty, which is the screen's bottom.
	if (lines > screen_rows)
		std::rotate(out._rows.begin(),
		            out._rows.begin() + static_cast<std::ptrdiff_t>(lines % screen_rows),
		            out._rows.end());
	return true;
}

// ---------------------------------------------------------------------------
// The restore
// ---------------------------------------------------------------------------

void cursor_to(int row, int column, tl::small_string& out) {
	out.append("\x1b[");
	append_uint(out, static_cast<unsigned>(row + 1));
	out.push_back(';');
	append_uint(out, static_cast<unsigned>(column + 1));
	out.push_back('H');
}

void begin_overpaint(tl::small_string& out) { out.append("\x1b[?2026h\x1b" "7"); }

void end_overpaint(tl::small_string& out) { out.append("\x1b[0m\x1b" "8\x1b[?2026l"); }

void encode_restore(const screen_grid& grid, int r0, int r1, int shift, std::uint16_t c0,
                    std::uint16_t c1, tl::small_string& out) {
	(void)c0;
	constexpr std::uint16_t unknown = 0xFFFF;
	std::uint16_t pen = unknown;
	std::uint16_t link = 0;
	const auto set_pen = [&](std::uint16_t want) {
		if (want == pen)
			return;
		out.append("\x1b[0m");
		out.append(grid.pen(want));
		pen = want;
	};
	const auto set_link = [&](std::uint16_t want) {
		if (want == link)
			return;
		if (want == 0) {
			out.append("\x1b]8;;\x1b\\");
		} else {
			out.append("\x1b]");
			out.append(grid.link(want));
			out.append("\x1b\\");
		}
		link = want;
	};
	const auto put = [&](const grid_row& row, const grid_cell& cell) {
		set_pen(cell.pen);
		set_link(cell.link);
		out.append(row.text_of(cell));
	};

	for (int r = r0; r <= r1; ++r) {
		if (!grid.holds(r))
			continue;
		const grid_row& row = grid.at(r);
		// A row the one above soft-wraps into is reached by writing through the
		// wrap: positioning would make it a hard line.
		const bool joined = r > r0 && grid.holds(r - 1) && grid.at(r - 1).wrap;
		if (!joined)
			cursor_to(r - shift, 0, out);
		const std::uint16_t length = row.length();
		std::uint16_t c = 0;
		while (c < length) {
			const grid_cell& cell = row.cells[c++];
			if (cell.kind == cell_kind::blank) {
				// A run of cells erased with a pen: ECH keeps them blank in that
				// background, CUF steps over them.
				unsigned run = 1;
				while (c < length && row.cells[c].kind == cell_kind::blank
				       && row.cells[c].pen == cell.pen && row.cells[c].link == cell.link) {
					++c;
					++run;
				}
				set_pen(cell.pen);
				out.append("\x1b[");
				append_uint(out, run);
				out.append("X\x1b[");
				append_uint(out, run);
				out.push_back('C');
			} else if (cell.kind == cell_kind::empty) {
				// Never written, and it must stay that way: a space would be a
				// glyph to the terminal (a copy picks it up). ECH in the default
				// pen leaves the cells as they were before anything wrote them.
				unsigned run = 1;
				while (c < length && row.cells[c].kind == cell_kind::empty) {
					++c;
					++run;
				}
				set_pen(0);
				set_link(0);
				out.append("\x1b[");
				append_uint(out, run);
				out.append("X\x1b[");
				append_uint(out, run);
				out.push_back('C');
			} else if (cell.width == 0) {
				continue;
			} else if (cell.text_len == 0) {
				set_pen(cell.pen);
				set_link(cell.link);
				out.push_back(' ');
			} else {
				put(row, cell);
			}
		}
		if (length < c1) {
			set_link(0);
			out.append("\x1b[0m\x1b[");
			append_uint(out, static_cast<unsigned>(c1 - length));
			out.push_back('X');
			pen = 0;
		}
		// The last row of the range, soft-wrapped: its flag is set by the glyph
		// that spends the wrap, so the next row's first cell is written again.
		if (row.wrap && r == r1 && grid.holds(r + 1)) {
			const grid_row& next = grid.at(r + 1);
			if (!next.cells.empty() && next.cells[0].kind == cell_kind::glyph
			    && next.cells[0].text_len != 0)
				put(next, next.cells[0]);
		}
	}
	set_link(0);
	out.append("\x1b[0m");
}

} // namespace lesh::ui::rex
