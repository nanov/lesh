#include "ui/rex/ghostsnp.h"

#include "ui/rex/wire.h"

#include <cstring>

namespace lesh::ui::rex {

namespace {

constexpr std::string_view kMagic = "GHOSTSNP";
constexpr std::uint16_t kVersion = 1;
constexpr std::size_t kEnvelope = 10;
constexpr std::size_t kRecordHead = 10;
// No record a screen needs comes near this; a length past it is garbage.
constexpr std::size_t kMaxRecord = 64u << 20;

enum : std::uint16_t {
	tag_terminal = 1,
	tag_screen = 2,
	tag_page = 3,
	tag_ready = 5,
};

// A bounds-checked little-endian cursor over one payload.
struct reader {
	std::string_view s;
	std::size_t at = 0;
	bool ok = true;

	bool need(std::size_t n) noexcept {
		if (!ok || s.size() - at < n || at > s.size())
			ok = false;
		return ok;
	}
	std::uint64_t uint(std::size_t n) noexcept {
		if (!need(n))
			return 0;
		std::uint64_t v = 0;
		for (std::size_t k = 0; k < n; ++k)
			v |= static_cast<std::uint64_t>(static_cast<unsigned char>(s[at + k])) << (8 * k);
		at += n;
		return v;
	}
	std::uint16_t u16() noexcept { return static_cast<std::uint16_t>(uint(2)); }
	std::uint32_t u32() noexcept { return static_cast<std::uint32_t>(uint(4)); }
	std::string_view bytes(std::size_t n) noexcept {
		if (!need(n))
			return {};
		const std::string_view v = s.substr(at, n);
		at += n;
		return v;
	}
	void skip(std::size_t n) noexcept {
		if (need(n))
			at += n;
	}
};

std::uint16_t le16(std::string_view s, std::size_t at) noexcept {
	return static_cast<std::uint16_t>(static_cast<unsigned char>(s[at])
	                                  | (static_cast<unsigned char>(s[at + 1]) << 8));
}

void append_uint(tl::small_string& out, unsigned v) {
	char d[10];
	int n = 0;
	do {
		d[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v != 0);
	while (n > 0)
		out.push_back(d[--n]);
}

void put_utf8(std::uint32_t cp, tl::small_string& out) {
	if (cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
		cp = 0xFFFD;
	char b[4];
	std::size_t n;
	if (cp < 0x80) {
		b[0] = static_cast<char>(cp);
		n = 1;
	} else if (cp < 0x800) {
		b[0] = static_cast<char>(0xC0 | (cp >> 6));
		b[1] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 2;
	} else if (cp < 0x10000) {
		b[0] = static_cast<char>(0xE0 | (cp >> 12));
		b[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		b[2] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 3;
	} else {
		b[0] = static_cast<char>(0xF0 | (cp >> 18));
		b[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
		b[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		b[3] = static_cast<char>(0x80 | (cp & 0x3F));
		n = 4;
	}
	out.append(b, n);
}

// One colour of a style: `base` 38 (fg), 48 (bg) or 58 (underline).
void colour_sgr(std::string_view c, unsigned base, tl::small_string& out) {
	const auto tag = static_cast<unsigned char>(c[0]);
	if (tag == 1) {
		out.append("\x1b[");
		append_uint(out, base);
		out.append(";5;");
		append_uint(out, static_cast<unsigned char>(c[1]));
		out.push_back('m');
	} else if (tag == 2) {
		out.append("\x1b[");
		append_uint(out, base);
		out.append(";2;");
		append_uint(out, static_cast<unsigned char>(c[1]));
		out.push_back(';');
		append_uint(out, static_cast<unsigned char>(c[2]));
		out.push_back(';');
		append_uint(out, static_cast<unsigned char>(c[3]));
		out.push_back('m');
	}
}

// A style's 16 bytes as the SGR that recreates it from a reset.
void style_sgr(std::string_view st, tl::small_string& out) {
	const std::uint16_t flags = le16(st, 12);
	static constexpr struct {
		std::uint16_t bit;
		const char* sgr;
	} simple[] = {
		{1u << 0, "\x1b[1m"}, {1u << 2, "\x1b[2m"}, {1u << 1, "\x1b[3m"},  {1u << 3, "\x1b[5m"},
		{1u << 4, "\x1b[7m"}, {1u << 5, "\x1b[8m"}, {1u << 6, "\x1b[9m"}, {1u << 7, "\x1b[53m"},
	};
	for (const auto& one : simple)
		if ((flags & one.bit) != 0)
			out.append(one.sgr);
	switch ((flags >> 8) & 7u) {
		case 1: out.append("\x1b[4m"); break;
		case 2: out.append("\x1b[4:2m"); break;
		case 3: out.append("\x1b[4:3m"); break;
		case 4: out.append("\x1b[4:4m"); break;
		case 5: out.append("\x1b[4:5m"); break;
		default: break;
	}
	colour_sgr(st.substr(0, 4), 38, out);
	colour_sgr(st.substr(4, 4), 48, out);
	colour_sgr(st.substr(8, 4), 58, out);
}

} // namespace

void snapshot_reader::reset() {
	_buffer.clear();
	_offset = 0;
	_envelope = false;
	_ready = false;
	_failed = false;
	_columns = _rows = _active = _cursor_x = _cursor_y = 0;
	_in_active = false;
	_saw_screen = false;
	_pages.clear();
}

bool snapshot_reader::feed(std::string_view bytes) {
	if (_failed)
		return false;
	if (_ready)
		return true;  // HISTORY after READY: never needed
	_buffer.append(bytes);
	const std::string_view b = _buffer.view();
	if (!_envelope) {
		if (b.size() < kEnvelope)
			return true;
		if (b.substr(0, 8) != kMagic || le16(b, 8) != kVersion) {
			_failed = true;
			return false;
		}
		_envelope = true;
		_offset = kEnvelope;
	}
	while (!_ready && b.size() - _offset >= kRecordHead) {
		reader head{b.substr(_offset, kRecordHead)};
		const std::uint16_t tag = head.u16();
		const std::uint32_t length = head.u32();
		const std::uint32_t crc = head.u32();
		if (length > kMaxRecord) {
			_failed = true;
			return false;
		}
		if (b.size() - _offset - kRecordHead < length)
			return true;
		const std::string_view payload = b.substr(_offset + kRecordHead, length);
		const std::uint32_t computed =
			crc32c(crc32c(0, b.substr(_offset, 6)), payload);
		if (computed != crc || !record(tag, payload)) {
			_failed = true;
			return false;
		}
		_offset += kRecordHead + length;
	}
	return true;
}

bool snapshot_reader::record(std::uint16_t tag, std::string_view payload) {
	switch (tag) {
		case tag_terminal: {
			if (payload.size() < 25)
				return false;
			_columns = le16(payload, 0);
			_rows = le16(payload, 2);
			_active = le16(payload, 21);
			return _columns != 0 && _rows != 0;
		}
		case tag_screen: {
			if (payload.size() < 16)
				return false;
			const std::uint16_t key = le16(payload, 0);
			_in_active = key == _active;
			if (_in_active) {
				_saw_screen = true;
				_cursor_x = le16(payload, 12);
				_cursor_y = le16(payload, 14);
			}
			return true;
		}
		case tag_page:
			if (_in_active)
				_pages.push_back(span{static_cast<std::size_t>(payload.data() - _buffer.data()),
				                      payload.size()});
			return true;
		case tag_ready:
			_ready = true;
			return _saw_screen;
		default:
			return true;  // CONTINUATION, kitty graphics: not the screen's text
	}
}

bool snapshot_reader::decode(std::uint16_t first, std::uint16_t count, screen_grid& out) const {
	if (!_ready || _failed || _active != 0)
		return false;
	out.reset(_columns, _rows, first, count);
	out.cursor_row = _cursor_y;
	out.cursor_column = _cursor_x;

	const std::string_view b = _buffer.view();
	std::size_t total = 0;
	for (const span& page : _pages) {
		if (page.length < 20)
			return false;
		total += le16(b, page.at + 2);
	}
	// Screen row k is page row `total - rows + k`, counted across the pages.
	const long long screen_base = static_cast<long long>(total) - _rows;

	tl::vector<std::uint16_t> pen_of;
	tl::vector<std::uint16_t> link_of;
	tl::small_string scratch;
	struct wanted {
		std::size_t cells_at;  // into the payload
		std::uint16_t count;
		std::uint8_t width;
		bool wrap;
		int screen_row;
		std::uint16_t page_row;
	};
	tl::vector<wanted> rows;
	struct suffix {
		std::uint16_t row, column, n;
		std::size_t at;
	};
	tl::vector<suffix> suffixes;

	long long page_first = 0;  // the first page row of this page, across pages
	for (const span& page : _pages) {
		reader r{b.substr(page.at, page.length)};
		const std::uint16_t columns = r.u16();
		const std::uint16_t page_rows = r.u16();
		const std::uint16_t styles = r.u16();
		const std::uint16_t links = r.u16();
		r.skip(12);
		const long long page_end = page_first + page_rows;
		// A page wholly above the rows wanted is not parsed at all.
		if (page_end - screen_base <= first) {
			page_first = page_end;
			continue;
		}
		if (columns != _columns)
			return false;

		pen_of.clear();
		for (std::uint16_t k = 0; k < styles && r.ok; ++k) {
			const std::uint16_t id = r.u16();
			const std::string_view st = r.bytes(16);
			if (!r.ok)
				break;
			if (pen_of.size() <= id)
				pen_of.resize(static_cast<std::size_t>(id) + 1);
			scratch.clear();
			style_sgr(st, scratch);
			pen_of[id] = out.intern_pen(scratch.view());
		}
		link_of.clear();
		for (std::uint16_t k = 0; k < links && r.ok; ++k) {
			const std::uint16_t id = r.u16();
			const std::uint8_t kind = static_cast<std::uint8_t>(r.uint(1));
			std::string_view ident;
			if (kind == 1)
				r.skip(4);
			else
				ident = r.bytes(r.u32());
			const std::string_view uri = r.bytes(r.u32());
			if (!r.ok)
				break;
			if (link_of.size() <= id)
				link_of.resize(static_cast<std::size_t>(id) + 1);
			scratch.assign("8;");
			if (!ident.empty()) {
				scratch.append("id=");
				scratch.append(ident);
			}
			scratch.push_back(';');
			scratch.append(uri);
			link_of[id] = out.intern_link(scratch.view());
		}
		if (!r.ok)
			return false;

		rows.clear();
		for (std::uint16_t k = 0; k < page_rows; ++k) {
			const std::uint8_t flags = static_cast<std::uint8_t>(r.uint(1));
			const std::uint16_t cells = r.u16();
			const std::uint8_t width = static_cast<std::uint8_t>(1u << ((flags >> 4) & 3u));
			const std::size_t at = r.at;
			r.skip(static_cast<std::size_t>(cells) * width);
			if (!r.ok || cells > columns)
				return false;
			const long long screen_row = page_first + k - screen_base;
			if (screen_row >= first && screen_row < first + count)
				rows.push_back(wanted{at, cells, width, (flags & 1u) != 0,
				                      static_cast<int>(screen_row), k});
		}
		suffixes.clear();
		const std::uint32_t graphemes = r.u32();
		for (std::uint32_t k = 0; k < graphemes && r.ok; ++k) {
			const std::uint16_t row = r.u16();
			const std::uint16_t column = r.u16();
			const std::uint16_t n = r.u16();
			const std::size_t at = r.at;
			r.skip(static_cast<std::size_t>(n) * 4);
			suffixes.push_back(suffix{row, column, n, at});
		}
		if (!r.ok)
			return false;

		const std::string_view p = r.s;
		for (const wanted& w : rows) {
			grid_row& row = out.at(w.screen_row);
			row.wrap = w.wrap;
			for (std::uint16_t c = 0; c < w.count; ++c) {
				std::uint64_t word = 0;
				for (std::size_t k = 0; k < w.width; ++k)
					word |= static_cast<std::uint64_t>(
						static_cast<unsigned char>(p[w.cells_at + c * w.width + k])) << (8 * k);
				if (w.width <= 2)
					word <<= 2;
				const unsigned content_tag = word & 3u;
				const std::uint32_t content = static_cast<std::uint32_t>((word >> 2) & 0xFFFFFFu);
				const std::uint16_t sid = static_cast<std::uint16_t>((word >> 26) & 0xFFFFu);
				const unsigned wide = (word >> 42) & 3u;
				const std::uint16_t lid = static_cast<std::uint16_t>((word >> 48) & 0xFFFFu);
				const std::uint16_t pen = sid < pen_of.size() ? pen_of[sid] : 0;
				const std::uint16_t link = lid < link_of.size() ? link_of[lid] : 0;
				grid_cell& cell = row.cells[c];
				if (content_tag == 2 || content_tag == 3) {
					scratch.clear();
					if (content_tag == 2) {
						scratch.append("\x1b[48;5;");
						append_uint(scratch, content & 0xFFu);
					} else {
						scratch.append("\x1b[48;2;");
						append_uint(scratch, content & 0xFFu);
						scratch.push_back(';');
						append_uint(scratch, (content >> 8) & 0xFFu);
						scratch.push_back(';');
						append_uint(scratch, (content >> 16) & 0xFFu);
					}
					scratch.push_back('m');
					cell = grid_cell{};
					cell.kind = cell_kind::blank;
					cell.pen = out.intern_pen(scratch.view());
					cell.link = link;
					continue;
				}
				if (wide == 3)
					continue;  // the spacer a wide glyph left at the row's end: empty
				if (wide == 2) {
					cell = grid_cell{};
					cell.kind = cell_kind::glyph;
					cell.width = 0;
					cell.pen = pen;
					cell.link = link;
					continue;
				}
				if (content == 0) {
					if (pen != 0) {
						cell = grid_cell{};
						cell.kind = cell_kind::blank;
						cell.pen = pen;
						cell.link = link;
					}
					continue;
				}
				scratch.clear();
				put_utf8(content & 0x1FFFFFu, scratch);
				if (content_tag == 1) {
					for (const suffix& sfx : suffixes) {
						if (sfx.row != w.page_row || sfx.column != c)
							continue;
						for (std::uint16_t k = 0; k < sfx.n; ++k)
							put_utf8(static_cast<std::uint32_t>(reader{p, sfx.at + 4u * k}.u32()),
							         scratch);
						break;
					}
				}
				screen_grid::put(row, c, scratch.view(), wide == 1 ? 2 : 1, pen, link);
			}
		}
		page_first = page_end;
	}
	return true;
}

} // namespace lesh::ui::rex
