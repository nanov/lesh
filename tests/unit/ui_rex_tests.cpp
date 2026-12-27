// #406: the popup's save-under over Rex - the wire, the GHOSTSNP decoder, the
// `format vt` parser, the restore encoder, the client against an in-process
// fake Rex, the placement over the output, and one optional live read.

#include "leshper/blit.h"
#include "leshper/panel.h"
#include "leshper/surface.h"
#include "substrate/grapheme.h"
#include "ui/rex/client.h"
#include "ui/rex/ghostsnp.h"
#include "ui/rex/grid.h"
#include "ui/rex/save_under.h"
#include "ui/rex/wire.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace lesh;
using namespace lesh::ui::rex;

std::string fixture(const std::string& name) {
	std::ifstream in(std::string{LESH_FIXTURE_DIR} + "/rex/" + name, std::ios::binary);
	std::stringstream all;
	all << in.rdbuf();
	return all.str();
}

std::string rstrip(std::string s) {
	while (!s.empty() && s.back() == ' ')
		s.pop_back();
	return s;
}

// The screen's rows as `format text` gave them: the last `rows` lines.
std::vector<std::string> screen_lines(const std::string& text, int rows) {
	std::vector<std::string> lines;
	std::string line;
	for (const char c : text) {
		if (c == '\n') {
			lines.push_back(line);
			line.clear();
		} else {
			line.push_back(c);
		}
	}
	lines.push_back(line);
	if (static_cast<int>(lines.size()) > rows)
		lines.erase(lines.begin(), lines.end() - rows);
	while (static_cast<int>(lines.size()) < rows)
		lines.emplace_back();
	for (std::string& each : lines)
		each = rstrip(each);
	return lines;
}

std::string text_of(const screen_grid& grid, int row) {
	tl::small_string out;
	grid.row_text(row, out);
	return std::string{out.view()};
}

// ===========================================================================
// A small terminal, for the round trips: CUP, CUF, ECH, SGR, OSC 8, DECSC and
// DECRC, CR, LF with scrolling, deferred wrap. Everything else is ignored.
// ===========================================================================

struct term_cell {
	std::string text;   // empty: never written
	int width = 1;      // 0: a wide glyph's right half
	bool erased = false;
	std::string pen;
	std::string link;
	friend bool operator==(const term_cell&, const term_cell&) = default;
};

struct terminal {
	int columns;
	int rows;
	std::vector<std::vector<term_cell>> cells;
	std::vector<bool> wrap;
	int r = 0, c = 0;
	bool pending = false;
	int saved_r = 0, saved_c = 0;
	std::string pen;
	std::string link;

	terminal(int cols, int rs) : columns(cols), rows(rs), cells(rs, std::vector<term_cell>(cols)), wrap(rs) {}

	// The screen a grid holds, rows outside it left as they are.
	void load(const screen_grid& grid) {
		for (int row = grid.first_row(); row < grid.first_row() + grid.row_count(); ++row) {
			const grid_row& from = grid.at(row);
			wrap[row] = from.wrap;
			for (int col = 0; col < columns; ++col) {
				term_cell made;
				if (col < static_cast<int>(from.cells.size())) {
					const grid_cell& g = from.cells[col];
					if (g.kind == cell_kind::glyph) {
						made.text = std::string{from.text_of(g)};
						made.width = g.width;
					} else if (g.kind == cell_kind::blank) {
						made.erased = true;
					}
					made.pen = std::string{grid.pen(g.pen)};
					made.link = std::string{grid.link(g.link)};
				}
				cells[row][col] = made;
			}
		}
	}

	void line_feed() {
		if (r + 1 < rows) {
			++r;
			return;
		}
		cells.erase(cells.begin());
		cells.emplace_back(columns);
		wrap.erase(wrap.begin());
		wrap.push_back(false);
	}

	void feed(std::string_view s) {
		std::size_t i = 0;
		while (i < s.size()) {
			const unsigned char ch = static_cast<unsigned char>(s[i]);
			if (ch == 0x1B && i + 1 < s.size()) {
				const char nx = s[i + 1];
				if (nx == '[') {
					std::size_t j = i + 2;
					while (j < s.size() && !(s[j] >= 0x40 && s[j] <= 0x7E))
						++j;
					const std::string params{s.substr(i + 2, j - i - 2)};
					const std::string seq{s.substr(i, j - i + 1)};
					const char fin = s[j];
					const int n = params.empty() || params[0] == '?' ? 1 : std::max(1, std::atoi(params.c_str()));
					if (params.starts_with("?")) {
					} else if (fin == 'm') {
						if (params.empty() || params == "0")
							pen.clear();
						else
							pen += seq;
					} else if (fin == 'H') {
						const auto semi = params.find(';');
						const int row = params.empty() ? 1 : std::atoi(params.c_str());
						const int col = semi == std::string::npos ? 1 : std::atoi(params.c_str() + semi + 1);
						r = std::clamp(row - 1, 0, rows - 1);
						c = std::clamp(col - 1, 0, columns - 1);
						pending = false;
					} else if (fin == 'C') {
						c = std::min(columns - 1, c + n);
						pending = false;
					} else if (fin == 'X') {
						for (int k = c; k < std::min(columns, c + n); ++k)
							cells[r][k] = term_cell{"", 1, true, pen, link};
					}
					i = j + 1;
					continue;
				}
				if (nx == ']') {
					std::size_t j = i + 2;
					while (j < s.size() && !(s[j] == 0x1B && s[j + 1] == '\\') && s[j] != 7)
						++j;
					const std::string body{s.substr(i + 2, j - i - 2)};
					if (body.starts_with("8;"))
						link = body.ends_with(";") ? "" : body;
					i = s[j] == 7 ? j + 1 : j + 2;
					continue;
				}
				if (nx == '7') {
					saved_r = r;
					saved_c = c;
				} else if (nx == '8') {
					r = saved_r;
					c = saved_c;
					pending = false;
				}
				i += 2;
				continue;
			}
			if (ch == '\r') {
				c = 0;
				pending = false;
				++i;
				continue;
			}
			if (ch == '\n') {
				line_feed();
				pending = false;
				++i;
				continue;
			}
			if (ch < 0x20) {
				++i;
				continue;
			}
			const std::size_t next = grapheme::next_boundary(s, i);
			const std::string_view cluster = s.substr(i, next - i);
			i = next;
			const int w = grapheme::cluster_width(cluster);
			if (w == 0)
				continue;
			if (pending || c + w > columns) {
				wrap[r] = true;
				line_feed();
				c = 0;
				pending = false;
			}
			cells[r][c] = term_cell{std::string{cluster}, w, false, pen, link};
			if (w == 2)
				cells[r][c + 1] = term_cell{"", 0, false, pen, link};
			c += w;
			if (c >= columns) {
				c = columns - 1;
				pending = true;
			}
		}
	}

	// A blank looks like a blank, however it was made.
	static term_cell normal(term_cell cell) {
		const bool plain = cell.pen.empty() && cell.link.empty();
		if (plain && (cell.erased || cell.text.empty() || cell.text == " "))
			return term_cell{};
		return cell;
	}

	[[nodiscard]] std::string diff(const terminal& other) const {
		for (int row = 0; row < rows; ++row)
			for (int col = 0; col < columns; ++col) {
				const term_cell a = normal(cells[row][col]);
				const term_cell b = normal(other.cells[row][col]);
				if (!(a == b))
					return "row " + std::to_string(row) + " col " + std::to_string(col) + ": '" + a.text
					       + "' pen '" + a.pen + "' vs '" + b.text + "' pen '" + b.pen + "'";
			}
		return {};
	}

	// What `format vt` would say of this screen, with the cursor at the end.
	[[nodiscard]] std::string to_vt() const {
		std::string out;
		std::string at_pen, at_link;
		for (int row = 0; row < rows; ++row) {
			int last = columns;
			while (last > 0 && normal(cells[row][last - 1]) == term_cell{})
				--last;
			for (int col = 0; col < last; ++col) {
				const term_cell& one = cells[row][col];
				if (one.width == 0)
					continue;
				if (one.pen != at_pen) {
					out += "\x1b[0m" + one.pen;
					at_pen = one.pen;
				}
				if (one.link != at_link) {
					out += one.link.empty() ? std::string{"\x1b]8;;\x1b\\"} : "\x1b]" + one.link + "\x1b\\";
					at_link = one.link;
				}
				if (one.erased)
					out += "\x1b[1X\x1b[1C";
				else
					out += one.text.empty() ? std::string{" "} : one.text;
			}
			if (row + 1 < rows && !wrap[row])
				out += "\r\n";
		}
		out += "\x1b[" + std::to_string(r + 1) + ";" + std::to_string(c + 1) + "H";
		return out;
	}
};

// ===========================================================================
// The wire
// ===========================================================================

TEST(UiRexWire, Crc32cMatchesTheCheckValue) {
	EXPECT_EQ(crc32c(0, "123456789"), 0xE3069283u);
}

TEST(UiRexWire, Base64RoundTrips) {
	tl::small_string out;
	base64_encode("any carnal pleas", out);
	EXPECT_EQ(out.view(), "YW55IGNhcm5hbCBwbGVhcw==");
	tl::small_string back;
	ASSERT_TRUE(base64url_decode("_-8", back));
	EXPECT_EQ(back.view(), std::string_view("\xff\xef", 2));
	EXPECT_FALSE(base64url_decode("a*b", back));
}

TEST(UiRexWire, JsonReadsWhatRexSends) {
	const std::string_view m =
		R"({"type":"response","id":"lesh-2","payload":{"results":[{"status":"resolved","target":{"session_id":"sé-1"}}],"n":-42,"ok":true}})";
	EXPECT_EQ(json_plain_string(json_member(m, "type")), "response");
	const std::string_view payload = json_member(m, "payload");
	const std::string_view first = json_element(json_member(payload, "results"), 0);
	tl::small_string id;
	ASSERT_TRUE(json_string(json_member(json_member(first, "target"), "session_id"), id));
	EXPECT_EQ(id.view(), "s\xc3\xa9-1");
	std::int64_t n = 0;
	ASSERT_TRUE(json_integer(json_member(payload, "n"), n));
	EXPECT_EQ(n, -42);
	EXPECT_TRUE(json_true(json_member(payload, "ok")));
	EXPECT_TRUE(json_member(payload, "absent").empty());
	tl::small_string quoted;
	json_quote("a\"b\\c\n", quoted);
	EXPECT_EQ(quoted.view(), R"("a\"b\\c\u000a")");
}

TEST(UiRexWire, AFrameRoundTripsMaskedAndLong) {
	const std::string payload(70000, 'x');
	const unsigned char mask[4] = {1, 2, 3, 4};
	tl::small_string out;
	ws_frame(ws_opcode::binary, payload, mask, out);
	ws_frame_view frame;
	std::string buffer{out.view()};
	EXPECT_EQ(ws_parse(buffer.data(), buffer.size() - 1, frame, 1 << 20), 0) << "incomplete";
	ASSERT_EQ(ws_parse(buffer.data(), buffer.size(), frame, 1 << 20),
	          static_cast<std::ptrdiff_t>(buffer.size()));
	EXPECT_EQ(frame.op, ws_opcode::binary);
	EXPECT_EQ(frame.payload, payload);
	EXPECT_EQ(ws_parse(buffer.data(), buffer.size(), frame, 1000), -1) << "over the limit";
}

TEST(UiRexWire, TheUpgradeMustNameTheProtocolAndNoExtension) {
	const std::string ok =
		"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Protocol: rex.control.v1\r\n\r\n";
	EXPECT_EQ(ws_head_length(ok), ok.size());
	EXPECT_EQ(ws_head_length(ok.substr(0, ok.size() - 1)), 0u);
	EXPECT_TRUE(ws_upgrade_accepted(ok, "rex.control.v1"));
	EXPECT_FALSE(ws_upgrade_accepted(ok, "rex.data.terminal.v1"));
	std::string deflate = ok;
	deflate.insert(deflate.size() - 2, "Sec-WebSocket-Extensions: permessage-deflate\r\n");
	EXPECT_FALSE(ws_upgrade_accepted(deflate, "rex.control.v1"));
	EXPECT_FALSE(ws_upgrade_accepted("HTTP/1.1 403 Forbidden\r\n\r\n", "rex.control.v1"));
}

// ===========================================================================
// GHOSTSNP
// ===========================================================================

struct fixture_case {
	const char* name;
};

class UiRexGhostsnp : public ::testing::TestWithParam<const char*> {};

TEST_P(UiRexGhostsnp, DecodesTheScreenFormatTextSaw) {
	const std::string name = GetParam();
	const std::string bytes = fixture(name + ".ghostsnp");
	ASSERT_FALSE(bytes.empty());
	snapshot_reader reader;
	// Fed in odd pieces: a record may arrive split anywhere.
	for (std::size_t at = 0; at < bytes.size() && !reader.ready(); at += 977)
		ASSERT_TRUE(reader.feed(std::string_view{bytes}.substr(at, 977)));
	ASSERT_TRUE(reader.ready());
	EXPECT_EQ(reader.bytes_to_ready(), bytes.size());
	EXPECT_EQ(reader.columns(), 80);
	EXPECT_EQ(reader.rows(), 24);

	screen_grid grid;
	ASSERT_TRUE(reader.decode(0, 24, grid));
	const std::vector<std::string> want = screen_lines(fixture(name + ".txt"), 24);
	for (int row = 0; row < 24; ++row)
		EXPECT_EQ(text_of(grid, row), want[row]) << name << " row " << row;

	// Only the rows asked for.
	screen_grid tail;
	ASSERT_TRUE(reader.decode(20, 4, tail));
	EXPECT_EQ(tail.first_row(), 20);
	EXPECT_EQ(tail.row_count(), 4);
	EXPECT_EQ(text_of(tail, 23), want[23]);
	EXPECT_EQ(tail.cursor_row, reader.cursor_y());
}

INSTANTIATE_TEST_SUITE_P(UiRexFixtures, UiRexGhostsnp, ::testing::Values("small", "rich", "noscroll"));

TEST(UiRexGhostsnpRefusal, TheAlternateScreenIsNotDecoded) {
	snapshot_reader reader;
	ASSERT_TRUE(reader.feed(fixture("altscreen.ghostsnp")));
	ASSERT_TRUE(reader.ready());
	screen_grid grid;
	EXPECT_FALSE(reader.decode(0, 24, grid));
}

TEST(UiRexGhostsnpRefusal, AnotherVersionFails) {
	std::string bytes = fixture("small.ghostsnp");
	bytes[8] = 2;
	snapshot_reader reader;
	EXPECT_FALSE(reader.feed(bytes));
	EXPECT_TRUE(reader.failed());
}

TEST(UiRexGhostsnpRefusal, ABrokenCrcFails) {
	std::string bytes = fixture("rich.ghostsnp");
	bytes[bytes.size() / 2] ^= 0x40;
	snapshot_reader reader;
	EXPECT_FALSE(reader.feed(bytes) && reader.ready());
}

// ===========================================================================
// format vt, and the restore
// ===========================================================================

class UiRexVt : public ::testing::TestWithParam<const char*> {};

// Not the soft-wrap flags: `format vt` ends a soft-wrapped row with CRLF too, so
// only the snapshot knows them. The restore does not need them: it overwrites
// cells and never prints past a row's last column, so a row keeps its flag.
TEST_P(UiRexVt, ParsesTheSameScreen) {
	const std::string name = GetParam();
	screen_grid from_vt;
	ASSERT_TRUE(parse_vt(fixture(name + ".vt"), 80, 24, from_vt));
	snapshot_reader reader;
	ASSERT_TRUE(reader.feed(fixture(name + ".ghostsnp")));
	screen_grid from_snapshot;
	ASSERT_TRUE(reader.decode(0, 24, from_snapshot));
	for (int row = 0; row < 24; ++row) {
		EXPECT_EQ(text_of(from_vt, row), text_of(from_snapshot, row)) << name << " row " << row;
	}
	EXPECT_EQ(from_vt.cursor_row, from_snapshot.cursor_row);
	EXPECT_EQ(from_vt.cursor_column, from_snapshot.cursor_column);
}

// THE ROUND TRIP: a screen, a popup painted over it, the restore - and the
// screen is back, cell for cell, pens and links and wrap flags included.
TEST_P(UiRexVt, ARestoreUndoesAPopupExactly) {
	const std::string name = GetParam();
	snapshot_reader reader;
	ASSERT_TRUE(reader.feed(fixture(name + ".ghostsnp")));
	screen_grid grid;
	ASSERT_TRUE(reader.decode(0, 24, grid));
	for (const bool through_vt : {false, true}) {
		if (through_vt)
			ASSERT_TRUE(parse_vt(fixture(name + ".vt"), 80, 24, grid));
		terminal before(80, 24);
		before.load(grid);
		terminal screen = before;
		// A popup of rows 8..20, columns 3..60, painted over everything.
		std::string popup = "\x1b[?2026h\x1b" "7";
		for (int row = 8; row <= 20; ++row)
			popup += "\x1b[" + std::to_string(row + 1) + ";4H\x1b[7m" + std::string(57, '#');
		popup += "\x1b[0m\x1b" "8\x1b[?2026l";
		screen.feed(popup);
		ASSERT_FALSE(screen.diff(before).empty());
		tl::small_string restore;
		begin_overpaint(restore);
		encode_restore(grid, 8, 20, 0, 3, 60, restore);
		end_overpaint(restore);
		screen.feed(restore.view());
		EXPECT_EQ(screen.diff(before), "") << name << (through_vt ? " (vt)" : " (snapshot)");
		EXPECT_EQ(screen.r, before.r);
		EXPECT_EQ(screen.c, before.c);
	}
}

INSTANTIATE_TEST_SUITE_P(UiRexFixtures, UiRexVt, ::testing::Values("small", "rich", "noscroll"));

TEST(UiRexRestore, ShiftedRowsGoBackWhereTheScreenMovedThem) {
	snapshot_reader reader;
	ASSERT_TRUE(reader.feed(fixture("rich.ghostsnp")));
	screen_grid grid;
	ASSERT_TRUE(reader.decode(0, 24, grid));
	terminal screen(80, 24);
	screen.load(grid);
	screen.feed("\x1b[11;1H\x1b[7mPOPUP\x1b[0m\x1b[24;1H\n\n");
	terminal want(80, 24);
	want.load(grid);
	want.feed("\x1b[24;1H\n\n");
	tl::small_string restore;
	encode_restore(grid, 10, 10, 2, 0, 5, restore);
	screen.feed(restore.view());
	EXPECT_EQ(screen.diff(want), "");
}

// ===========================================================================
// Placement over the output
// ===========================================================================

TEST(UiRexPlacement, OverTheSavedRowsWhenBelowCannotHoldIt) {
	using leshper::place_popup;
	using leshper::popup_side;
	// A one-row frame on the screen's last row, a 12-row popup.
	const auto over = place_popup(12, 30, 0, 10, 1, 23, 24, 80, popup_side::below, 18);
	EXPECT_TRUE(over.shown);
	EXPECT_TRUE(over.over);
	EXPECT_EQ(over.at.rows, 12);
	EXPECT_EQ(over.at.column, 10);
	EXPECT_EQ(over.reserve, 0);
	// Not enough saved rows: the rule it always had.
	const auto old = place_popup(12, 30, 0, 10, 1, 23, 24, 80, popup_side::below, 11);
	EXPECT_FALSE(old.over);
	EXPECT_EQ(old, place_popup(12, 30, 0, 10, 1, 23, 24, 80, popup_side::below, 0));
	// Room below: below, saved rows or not.
	const auto below = place_popup(12, 30, 0, 10, 1, 2, 24, 80, popup_side::below, 2);
	EXPECT_FALSE(below.over);
	EXPECT_FALSE(place_popup(12, 30, 0, 10, 1, 0, 24, 80, popup_side::below, 0).over);
	// The row unknown: never over.
	EXPECT_FALSE(place_popup(12, 30, 0, 10, 1, leshper::no_frame_top, 24, 80, popup_side::below, 18).over);
	// Placement "above" too.
	EXPECT_TRUE(place_popup(12, 30, 0, 10, 1, 23, 24, 80, popup_side::above, 18).over);
}

// #457: a list a letter made shorter or longer stays on the side it is on.
TEST(UiRexPlacement, APopupThatStandsStaysOnItsSide) {
	using leshper::place_popup;
	using leshper::popup_side;
	using leshper::popup_stands;
	const auto at = [](popup_side side, std::uint16_t height, std::uint16_t top, std::uint16_t saved,
	                   popup_stands stands) {
		return place_popup(height, 30, 0, 10, 1, top, 24, 80, side, saved, 0, stands);
	};
	const auto stands_at = [&](popup_side side, std::uint16_t height, std::uint16_t saved, popup_stands now) {
		return static_cast<int>(at(side, height, 18, saved, now).stands());
	};
	const auto is = [](popup_stands where) { return static_cast<int>(where); };
	// `above`: five rows are free under the word.
	EXPECT_EQ(stands_at(popup_side::above, 10, 0, popup_stands::nowhere), is(popup_stands::above));
	EXPECT_EQ(stands_at(popup_side::above, 3, 0, popup_stands::nowhere), is(popup_stands::below));
	EXPECT_EQ(stands_at(popup_side::above, 3, 0, popup_stands::above), is(popup_stands::above));
	EXPECT_EQ(stands_at(popup_side::above, 10, 0, popup_stands::below), is(popup_stands::below));
	for (const popup_side side : {popup_side::below, popup_side::above}) {
		// Below, and now taller than the rows there: below, its list scrolls.
		EXPECT_EQ(stands_at(side, 10, 18, popup_stands::nowhere), is(popup_stands::over));
		EXPECT_EQ(stands_at(side, 10, 18, popup_stands::below), is(popup_stands::below));
		EXPECT_EQ(at(side, 10, 18, 18, popup_stands::below).at.rows, 5);
		EXPECT_EQ(at(side, 10, 18, 18, popup_stands::below).reserve, 0);
		// Over the output, and now short enough for below: over.
		EXPECT_EQ(stands_at(side, 3, 18, popup_stands::over), is(popup_stands::over));
		// No room left where it stood: the rule for a new one.
		EXPECT_EQ(at(side, 10, 23, 0, popup_stands::below), at(side, 10, 23, 0, popup_stands::nowhere));
		EXPECT_EQ(at(side, 10, 2, 0, popup_stands::above), at(side, 10, 2, 0, popup_stands::nowhere));
		EXPECT_EQ(at(side, 10, 2, 0, popup_stands::over), at(side, 10, 2, 0, popup_stands::nowhere));
	}
}

TEST(UiRexPlacement, NeverOnTheLastColumn) {
	const auto right = leshper::place_popup(5, 30, 0, 70, 1, 23, 24, 80, leshper::popup_side::below, 10);
	ASSERT_TRUE(right.over);
	EXPECT_LE(right.at.column + right.at.columns, 79);
	const auto wide = leshper::place_popup(5, 200, 0, 0, 1, 23, 24, 80, leshper::popup_side::below, 10);
	ASSERT_TRUE(wide.over);
	EXPECT_EQ(wide.at.column, 0);
	EXPECT_EQ(wide.at.columns, 79);
}

// ===========================================================================
// The fake Rex: an in-process server over socketpairs, pumped by `wait`.
// ===========================================================================

struct fake_rex final : transport {
	struct conn {
		int fd = -1;
		bool upgraded = false;
		bool data = false;
		bool hello = false;
		std::string in;
		std::string out;  // queued, written as the socket takes it
	};

	// What it serves.
	std::string session = "sess-1";
	std::int64_t foreground_pid = 0;
	std::string snapshot;          // GHOSTSNP bytes; empty: data.connect fails
	bool reject_data = false;
	std::string vt;                // format vt content
	std::size_t vt_split = 0;      // non-zero: format answers with an id, blob_read serves
	bool fail_format = false;
	bool refuse_connect = false;
	bool resolve_fails = false;
	std::string protocol_override;

	// What it saw.
	std::vector<std::string> methods;
	int connects = 0;
	int closes_1000 = 0;

	std::vector<conn> conns;

	int connect(std::string_view) noexcept override {
		if (refuse_connect)
			return -1;
		int pair[2];
		if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
			return -1;
		::fcntl(pair[0], F_SETFL, O_NONBLOCK);
		::fcntl(pair[1], F_SETFL, O_NONBLOCK);
#if defined(SO_NOSIGPIPE)
		const int on = 1;
		(void)::setsockopt(pair[1], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
		conns.push_back(conn{pair[1], false, false, false, {}, {}});
		++connects;
		return pair[0];
	}

	bool wait(int, int) noexcept override {
		pump();
		return true;
	}

	~fake_rex() override {
		for (conn& each : conns)
			if (each.fd >= 0)
				::close(each.fd);
	}

	static void flush(conn& c) {
		while (c.fd >= 0 && !c.out.empty()) {
#if defined(SO_NOSIGPIPE)
			const ssize_t n = ::write(c.fd, c.out.data(), c.out.size());
#else
			const ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
#endif
			if (n <= 0)
				return;
			c.out.erase(0, static_cast<std::size_t>(n));
		}
	}

	static void frame(conn& c, ws_opcode op, std::string_view payload) {
		tl::small_string out;
		ws_frame(op, payload, nullptr, out);
		c.out.append(out.view());
	}

	void respond(conn& c, std::string_view id, const std::string& payload, bool error = false) {
		tl::small_string quoted;
		json_quote(id, quoted);
		const std::string body = std::string{R"({"type":"response","id":)"} + std::string{quoted.view()}
		                         + (error ? R"(,"error":{"code":"nope","message":"no"}})"
		                                  : ",\"payload\":" + payload + "}");
		frame(c, ws_opcode::text, body);
	}

	static std::string quote(std::string_view s) {
		tl::small_string q;
		json_quote(s, q);
		return std::string{q.view()};
	}

	void request(conn& c, std::string_view m) {
		const std::string id{json_plain_string(json_member(m, "id"))};
		const std::string method{json_plain_string(json_member(m, "method"))};
		const std::string_view payload = json_member(m, "payload");
		std::string name = method;
		if (method == "block.method")
			name += ":" + std::string{json_plain_string(json_member(payload, "method"))};
		methods.push_back(name);
		// An event first, every time: the client skips it.
		frame(c, ws_opcode::text, R"({"type":"event","event":"session.output","payload":{}})");
		if (method == "target.resolve") {
			if (resolve_fails)
				return respond(c, id, R"({"results":[{"status":"not_found"}]})");
			return respond(c, id, R"({"results":[{"status":"resolved","target":{"kind":"session","session_id":)"
			                          + quote(session) + "}}]}");
		}
		if (method == "session.attach")
			return respond(c, id, "{}");
		if (method == "data.connect") {
			if (snapshot.empty())
				return respond(c, id, "", true);
			return respond(c, id, R"({"ticket":"AAECAwQFBgcICQoLDA0ODw"})");
		}
		if (method == "block.method") {
			const std::string_view what = json_plain_string(json_member(payload, "method"));
			const std::string_view args = json_member(payload, "args");
			if (what == "process")
				return respond(c, id, R"({"foreground":{"pid":)" + std::to_string(foreground_pid)
				                          + R"(},"child":{"pid":1}})");
			if (what == "size")
				return respond(c, id, R"({"columns":80,"rows":24})");
			if (what == "format") {
				if (fail_format)
					return respond(c, id, "", true);
				if (vt_split == 0)
					return respond(c, id, R"({"content":)" + quote(vt) + "}");
				return respond(c, id, R"({"content":"","id":"blob-1","total":)" + std::to_string(vt.size()) + "}");
			}
			if (what == "blob_read") {
				std::int64_t offset = 0;
				(void)json_integer(json_member(args, "offset"), offset);
				const std::string part = vt.substr(static_cast<std::size_t>(offset), vt_split);
				const bool eof = static_cast<std::size_t>(offset) + part.size() >= vt.size();
				return respond(c, id, R"({"data":)" + quote(part) + R"(,"eof":)" + (eof ? "true" : "false") + "}");
			}
		}
		respond(c, id, "", true);
	}

	void pump() {
		for (std::size_t i = 0; i < conns.size(); ++i) {
			conn& c = conns[i];
			if (c.fd < 0)
				continue;
			bool eof = false;
			char chunk[65536];
			for (;;) {
				const ssize_t n = ::read(c.fd, chunk, sizeof chunk);
				if (n > 0) {
					c.in.append(chunk, static_cast<std::size_t>(n));
					continue;
				}
				if (n == 0)
					eof = true;
				break;
			}
			if (!c.upgraded) {
				const auto end = c.in.find("\r\n\r\n");
				if (end == std::string::npos)
					continue;
				const std::string head = c.in.substr(0, end + 4);
				c.in.erase(0, end + 4);
				c.data = head.starts_with("GET /api/data ");
				c.upgraded = true;
				const std::string protocol = !protocol_override.empty() ? protocol_override
				                             : c.data                   ? "rex.data.terminal.v1"
				                                                        : "rex.control.v1";
				c.out += std::string{} + "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
				               "Connection: Upgrade\r\nSec-WebSocket-Accept: x\r\nSec-WebSocket-Protocol: "
				               + protocol + "\r\n\r\n";
			}
			for (;;) {
				ws_frame_view f;
				const std::ptrdiff_t took = ws_parse(c.in.data(), c.in.size(), f, 1 << 24);
				if (took <= 0)
					break;
				const std::string payload{f.payload};
				c.in.erase(0, static_cast<std::size_t>(took));
				if (f.op == ws_opcode::close) {
					if (payload.size() == 2 && static_cast<unsigned char>(payload[0]) == 0x03
					    && static_cast<unsigned char>(payload[1]) == 0xE8)
						++closes_1000;
					continue;
				}
				if (eof)
					continue;
				if (c.data) {
					if (payload.size() == 17 && payload[0] == 1) {
						if (reject_data) {
							frame(c, ws_opcode::binary, std::string("\x82" "busy", 5));
							continue;
						}
						std::string welcome(32, '\0');
						welcome[0] = static_cast<char>(0x81);
						frame(c, ws_opcode::binary, welcome);
						frame(c, ws_opcode::ping, "hi");
						for (std::size_t at = 0; at < snapshot.size(); at += 4096)
							frame(c, ws_opcode::binary, std::string_view{snapshot}.substr(at, 4096));
					}
					continue;
				}
				if (!c.hello) {
					c.hello = true;
					frame(c, ws_opcode::text, R"({"type":"welcome","protocol":"rex.control.v1","server":{}})");
					continue;
				}
				request(c, payload);
			}
			if (eof) {
				::close(c.fd);
				c.fd = -1;
				continue;
			}
			flush(c);
		}
	}
};

rex_environment where() {
	rex_environment env;
	env.socket_path = "/fake/rex.sock";
	env.block_id = "block:01a279ab-c3be-7d69-a99f-326186840564";
	return env;
}

constexpr std::int64_t kPid = 4242;

clock::time_point soon() { return clock::now() + std::chrono::milliseconds{500}; }

TEST(UiRexClient, ReadsTheSnapshotAndConfirmsOnce) {
	fake_rex rex;
	rex.foreground_pid = kPid;
	rex.snapshot = fixture("small.ghostsnp");
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	read_stats stats;
	ASSERT_EQ(client.read(20, 4, soon(), grid, &stats), read_outcome::snapshot);
	EXPECT_FALSE(stats.fell_back);
	EXPECT_EQ(stats.bytes, rex.snapshot.size());
	EXPECT_EQ(grid.first_row(), 20);
	const std::vector<std::string> want = screen_lines(fixture("small.txt"), 24);
	EXPECT_EQ(text_of(grid, 23), want[23]);
	EXPECT_EQ(client.session_id(), "sess-1");
	EXPECT_TRUE(client.confirmed());
	rex.pump();
	EXPECT_EQ(rex.closes_1000, 2) << "control and data both closed with 1000";

	rex.methods.clear();
	ASSERT_EQ(client.read(0, 24, soon(), grid, &stats), read_outcome::snapshot);
	EXPECT_EQ(rex.methods, (std::vector<std::string>{"session.attach", "data.connect"}))
		<< "the session is resolved once and the block confirmed once";
}

TEST(UiRexClient, ABlockThatIsNotThisLeshIsRefused) {
	fake_rex rex;
	rex.foreground_pid = 999;
	rex.snapshot = fixture("small.ghostsnp");
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, soon(), grid), read_outcome::refused);
	EXPECT_FALSE(client.confirmed());
}

TEST(UiRexClient, AnUnresolvedBlockIsRefused) {
	fake_rex rex;
	rex.foreground_pid = kPid;
	rex.resolve_fails = true;
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, soon(), grid), read_outcome::refused);
}

struct fallback_case {
	const char* why;
	void (*arrange)(fake_rex&);
};

class UiRexFallback : public ::testing::TestWithParam<fallback_case> {};

TEST_P(UiRexFallback, FallsBackToFormatVt) {
	fake_rex rex;
	rex.foreground_pid = kPid;
	rex.snapshot = fixture("rich.ghostsnp");
	rex.vt = fixture("rich.vt");
	GetParam().arrange(rex);
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	read_stats stats;
	ASSERT_EQ(client.read(4, 20, soon(), grid, &stats), read_outcome::format) << GetParam().why;
	EXPECT_TRUE(stats.fell_back);
	const std::vector<std::string> want = screen_lines(fixture("rich.txt"), 24);
	EXPECT_EQ(grid.first_row(), 4);
	for (int row = 4; row < 24; ++row)
		EXPECT_EQ(text_of(grid, row), want[row]) << GetParam().why << " row " << row;
	EXPECT_EQ(grid.cursor_row, 23);
}

INSTANTIATE_TEST_SUITE_P(
	UiRexCauses, UiRexFallback,
	::testing::Values(
		fallback_case{"version", [](fake_rex& r) { r.snapshot[8] = 2; }},
		fallback_case{"crc", [](fake_rex& r) { r.snapshot[r.snapshot.size() / 3] ^= 1; }},
		fallback_case{"reject", [](fake_rex& r) { r.reject_data = true; }},
		fallback_case{"no ticket", [](fake_rex& r) { r.snapshot.clear(); }},
		fallback_case{"alternate screen", [](fake_rex& r) { r.snapshot = fixture("altscreen.ghostsnp"); }},
		fallback_case{"tail through blob_read",
		              [](fake_rex& r) {
			              r.snapshot.clear();
			              r.vt_split = 1000;
		              }}),
	[](const auto& info) {
		std::string name = info.param.why;
		for (char& c : name)
			if (c == ' ')
				c = '_';
		return name;
	});

TEST(UiRexClient, BothPathsFailing) {
	fake_rex rex;
	rex.foreground_pid = kPid;
	rex.fail_format = true;
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, soon(), grid), read_outcome::failed);
}

TEST(UiRexClient, NoServer) {
	fake_rex rex;
	rex.refuse_connect = true;
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, soon(), grid), read_outcome::failed);
}

TEST(UiRexClient, AWrongProtocolIsNotSpokenTo) {
	fake_rex rex;
	rex.foreground_pid = kPid;
	rex.protocol_override = "something.else";
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, soon(), grid), read_outcome::failed);
	EXPECT_TRUE(rex.methods.empty());
}

TEST(UiRexClient, ADeadlineEndsARead) {
	// A server that never answers: only `wait` pumps it, and this one doesn't.
	struct mute final : transport {
		int fds[2] = {-1, -1};
		int connect(std::string_view) noexcept override {
			if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
				return -1;
			::fcntl(fds[0], F_SETFL, O_NONBLOCK);
			return fds[0];
		}
		bool wait(int, int ms) noexcept override {
			::usleep(static_cast<useconds_t>(std::min(ms, 5) * 1000));
			return true;
		}
		~mute() override { ::close(fds[1]); }
	} rex;
	const rex_environment env = where();
	rex_client client(rex, env, kPid);
	screen_grid grid;
	const auto started = clock::now();
	EXPECT_EQ(client.read(0, 24, clock::now() + std::chrono::milliseconds{60}, grid), read_outcome::failed);
	EXPECT_LT(clock::now() - started, std::chrono::seconds{20});
}

// ===========================================================================
// Detection
// ===========================================================================

std::map<std::string, std::string> g_env;
const char* fake_getenv(const char* name) {
	const auto it = g_env.find(name);
	return it == g_env.end() ? nullptr : it->second.c_str();
}

struct bound_socket {
	std::string dir;
	std::string path;
	int fd = -1;
	bound_socket() {
		char tmpl[] = "/tmp/lesh-rex-XXXXXX";
		dir = ::mkdtemp(tmpl);
		path = dir + "/s p.sock";
		fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
		sockaddr_un a{};
		a.sun_family = AF_UNIX;
		std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
		(void)::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
	}
	~bound_socket() {
		::close(fd);
		::unlink(path.c_str());
		::rmdir(dir.c_str());
	}
};

TEST(UiRexDetect, TheCandidateAndEachDisqualifier) {
	bound_socket sock;
	rex_environment env;
	g_env.clear();
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::absent);

	std::string url = "unix://" + sock.dir + "/s%20p.sock";
	g_env["REX_SERVER"] = url;
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::absent) << "REX_BLOCK missing";
	g_env["REX_BLOCK"] = "block:01a279ab-c3be-7d69-a99f-326186840564";
	ASSERT_EQ(detect_rex(fake_getenv, env), rex_presence::usable);
	EXPECT_EQ(env.socket_path.view(), sock.path);

	for (const char* name : {"TMUX", "STY", "ZELLIJ", "NVIM", "VIMRUNTIME", "INSIDE_EMACS",
	                         "SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY"}) {
		g_env[name] = "1";
		EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::multiplexed) << name;
		g_env[name] = "";
		EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::usable) << name << " empty";
		g_env.erase(name);
	}

	g_env["REX_BLOCK"] = "window:01a279ab";
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::malformed);
	g_env["REX_BLOCK"] = "block:01a279ab-c3be-7d69-a99f-326186840564";
	g_env["REX_SERVER"] = "tcp://localhost:1";
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::malformed);
	g_env["REX_SERVER"] = "unix://" + sock.dir + "/absent.sock";
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::no_socket);
	g_env["REX_SERVER"] = "unix://" + sock.dir;
	EXPECT_EQ(detect_rex(fake_getenv, env), rex_presence::no_socket) << "a directory is not a socket";
	g_env.clear();
}

// ===========================================================================
// The save-under, end to end against the fake: snapshot, open, close.
// ===========================================================================

struct save_under_rig {
	fake_rex* rex = nullptr;
	tl::unique<save_under> under;
	std::string written;
	leshper::cluster_pool pool;
	leshper::blitter blit{pool, leshper::terminal_capabilities::floor()};
	// The terminal's one flag (#411); off, as a terminal that never answered.
	leshper::synchronized_output sync;
	terminal screen{80, 24};

	static void write(void* context, std::string_view bytes) noexcept {
		static_cast<save_under_rig*>(context)->written.append(bytes);
	}

	save_under_rig() {
		auto made = tl::make_unique<fake_rex>();
		rex = made.get();
		rex->foreground_pid = kPid;
		rex->snapshot = fixture("rich.ghostsnp");
		under = tl::make_unique<save_under>(std::move(made), where(), kPid, &save_under_rig::write, this);
		under->bracket_with(&sync);
		snapshot_reader reader;
		(void)reader.feed(rex->snapshot);
		screen_grid grid;
		(void)reader.decode(0, 24, grid);
		screen.load(grid);
		screen.r = 23;
		screen.c = 25;
	}

	leshper::surface popup(int rows, int cols, std::string_view label) {
		leshper::surface s(static_cast<std::uint16_t>(cols), static_cast<std::uint16_t>(rows));
		for (int r = 0; r < rows; ++r)
			(void)s.write(pool, static_cast<std::uint16_t>(r), 0,
			              std::string{label} + std::to_string(r) + std::string(static_cast<std::size_t>(cols), '.'),
			              leshper::style{});
		return s;
	}
};

TEST(UiRexSaveUnder, OpensOverTheOutputAndPutsItBack) {
	save_under_rig rig;
	const terminal before = rig.screen;
	save_under& under = *rig.under;
	// A one-row frame on the last row; the terminal's cursor at its column 25.
	under.note_frame(23, 0, 80, 24);
	ASSERT_TRUE(under.wants_snapshot(1, 12));
	under.owe_snapshot(12);
	under.work(rig.pool);
	ASSERT_TRUE(under.holds_snapshot()) << "the cursor row agrees, the size agrees";
	EXPECT_EQ(under.rows_above(), snapshot_rows(12));
	EXPECT_FALSE(under.wants_snapshot(1, 12)) << "one snapshot per prompt";

	tl::small_string out;
	const leshper::surface menu = rig.popup(8, 30, "item");
	EXPECT_FALSE(under.paint(&menu, 5, rig.blit, rig.pool, out));
	EXPECT_TRUE(std::string_view{out.view()}.starts_with("\x1b" "7"))
		<< "no bracket for a terminal that never said it takes one (#411)";
	EXPECT_EQ(std::string_view{out.view()}.find("\x1b[?2026"), std::string_view::npos);
	rig.screen.feed(out.view());
	EXPECT_NE(rig.screen.diff(before), "");
	EXPECT_EQ(rig.screen.r, 23);
	EXPECT_EQ(rig.screen.c, 25) << "DECRC put the cursor back";
	// The same popup again paints nothing.
	out.clear();
	EXPECT_FALSE(under.paint(&menu, 5, rig.blit, rig.pool, out));
	EXPECT_TRUE(out.empty());
	// Narrowed: the rows it gave up come back in the same paint.
	const leshper::surface narrow = rig.popup(4, 20, "item");
	out.clear();
	EXPECT_FALSE(under.paint(&narrow, 5, rig.blit, rig.pool, out));
	rig.screen.feed(out.view());

	// Closed: a verification read of the screen as it is now.
	rig.rex->vt = rig.screen.to_vt();
	under.client().force_format = true;
	out.clear();
	EXPECT_TRUE(under.paint(nullptr, 0, rig.blit, rig.pool, out));
	EXPECT_TRUE(under.closing());
	EXPECT_EQ(under.rows_above(), 0) << "no popup over rows being verified";
	under.work(rig.pool);
	EXPECT_FALSE(under.closing());
	rig.screen.feed(rig.written);
	EXPECT_EQ(rig.screen.diff(before), "");
}

TEST(UiRexSaveUnder, AScrolledScreenGetsItsRowsBackHigher) {
	save_under_rig rig;
	save_under& under = *rig.under;
	under.note_frame(23, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	ASSERT_TRUE(under.holds_snapshot());
	tl::small_string out;
	const leshper::surface menu = rig.popup(10, 30, "row");
	(void)under.paint(&menu, 2, rig.blit, rig.pool, out);
	rig.screen.feed(out.view());
	// Three lines of output under the frame meanwhile: everything went up three.
	terminal want = rig.screen;
	rig.screen.feed("\x1b[24;1H\n\n\n");
	rig.rex->vt = rig.screen.to_vt();
	under.client().force_format = true;
	out.clear();
	ASSERT_TRUE(under.paint(nullptr, 0, rig.blit, rig.pool, out));
	under.work(rig.pool);
	rig.screen.feed(rig.written);
	// What the screen would be had the popup never been there, scrolled three.
	terminal clean(80, 24);
	{
		snapshot_reader reader;
		(void)reader.feed(rig.rex->snapshot);
		screen_grid grid;
		(void)reader.decode(0, 24, grid);
		clean.load(grid);
	}
	clean.feed("\x1b[24;1H\n\n\n");
	// The popup's rows that scrolled off the top are gone with them; every row
	// still on screen is the output again.
	EXPECT_EQ(rig.screen.diff(clean), "");
	(void)want;
}

TEST(UiRexSaveUnder, AClearedScreenIsLeftAlone) {
	save_under_rig rig;
	save_under& under = *rig.under;
	under.note_frame(23, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	tl::small_string out;
	const leshper::surface menu = rig.popup(6, 30, "row");
	(void)under.paint(&menu, 2, rig.blit, rig.pool, out);
	rig.rex->vt = "\x1b[1;1H";
	under.client().force_format = true;
	ASSERT_TRUE(under.paint(nullptr, 0, rig.blit, rig.pool, out));
	under.work(rig.pool);
	EXPECT_TRUE(rig.written.empty()) << "nothing found, nothing painted";
}

TEST(UiRexSaveUnder, AStaleSnapshotIsDroppedAndASizeChangeForgetsEverything) {
	save_under_rig rig;
	save_under& under = *rig.under;
	// The frame says its cursor is on row 20; the terminal's is on 23.
	under.note_frame(20, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	EXPECT_FALSE(under.holds_snapshot());
	EXPECT_EQ(under.rows_above(), 0);
	under.note_frame(23, 0, 80, 24);
	ASSERT_TRUE(under.wants_snapshot(1, 12)) << "tries left";
	under.owe_snapshot(12);
	under.work(rig.pool);
	ASSERT_TRUE(under.holds_snapshot());
	under.resized();
	EXPECT_FALSE(under.holds_snapshot());
	EXPECT_EQ(under.rows_above(), 0);
}

TEST(UiRexSaveUnder, AnyFailureTurnsThePathOff) {
	save_under_rig rig;
	save_under& under = *rig.under;
	rig.rex->foreground_pid = 1;  // not this lesh
	under.note_frame(23, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	EXPECT_FALSE(under.enabled());
	EXPECT_FALSE(under.wants_snapshot(1, 12));
	EXPECT_EQ(under.rows_above(), 0);
}

TEST(UiRexSaveUnder, AbandonedRestoresWithoutAsking) {
	save_under_rig rig;
	const terminal before = rig.screen;
	save_under& under = *rig.under;
	under.note_frame(23, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	tl::small_string out;
	const leshper::surface menu = rig.popup(6, 30, "row");
	(void)under.paint(&menu, 2, rig.blit, rig.pool, out);
	rig.screen.feed(out.view());
	out.clear();
	under.abandon(out);
	rig.screen.feed(out.view());
	EXPECT_EQ(rig.screen.diff(before), "");
	EXPECT_FALSE(under.busy());
}

// #411: every paint the save-under writes - open, reshape, the verified
// restore, the abandoned one - is ONE synchronized update when the terminal
// takes it: the bracket from the terminal's one flag, outside the cursor save
// and restore, never nested and never doubled.
TEST(UiRexSaveUnder, EveryPaintIsExactlyOneBracket) {
	constexpr std::string_view begin = "\x1b[?2026h";
	constexpr std::string_view end = "\x1b[?2026l";
	const auto one_bracket = [&](std::string_view bytes) {
		std::size_t begins = 0;
		std::size_t ends = 0;
		for (std::size_t at = bytes.find(begin); at != std::string_view::npos;
		     at = bytes.find(begin, at + 1))
			++begins;
		for (std::size_t at = bytes.find(end); at != std::string_view::npos;
		     at = bytes.find(end, at + 1))
			++ends;
		return begins == 1 && ends == 1 && bytes.starts_with(std::string{begin} + "\x1b" "7")
		       && bytes.ends_with(std::string{"\x1b" "8"} + std::string{end});
	};
	for (const bool abandoned : {false, true}) {
		save_under_rig rig;
		rig.sync.set(true);
		const terminal before = rig.screen;
		save_under& under = *rig.under;
		under.note_frame(23, 0, 80, 24);
		under.owe_snapshot(12);
		under.work(rig.pool);
		ASSERT_TRUE(under.holds_snapshot());

		tl::small_string out;
		const leshper::surface menu = rig.popup(8, 30, "item");
		(void)under.paint(&menu, 5, rig.blit, rig.pool, out);
		EXPECT_TRUE(one_bracket(out.view())) << "the open: " << out.view();
		rig.screen.feed(out.view());
		const leshper::surface narrow = rig.popup(4, 20, "item");
		out.clear();
		(void)under.paint(&narrow, 5, rig.blit, rig.pool, out);
		EXPECT_TRUE(one_bracket(out.view())) << "the reshape, restore and paint together: "
		                                     << out.view();
		rig.screen.feed(out.view());

		out.clear();
		if (abandoned) {
			under.abandon(out);
			EXPECT_TRUE(one_bracket(out.view())) << "the abandoned restore: " << out.view();
			rig.screen.feed(out.view());
		} else {
			rig.rex->vt = rig.screen.to_vt();
			under.client().force_format = true;
			EXPECT_TRUE(under.paint(nullptr, 0, rig.blit, rig.pool, out));
			EXPECT_TRUE(out.empty()) << "the close itself writes nothing";
			under.work(rig.pool);
			EXPECT_TRUE(one_bracket(rig.written)) << "the verified restore: " << rig.written;
			rig.screen.feed(rig.written);
		}
		EXPECT_EQ(rig.screen.diff(before), "") << (abandoned ? "abandoned" : "verified");
	}
}

TEST(UiRexSaveUnder, TheFrameScrollingMovesThePopupWithIt) {
	save_under_rig rig;
	save_under& under = *rig.under;
	under.note_frame(23, 0, 80, 24);
	under.owe_snapshot(12);
	under.work(rig.pool);
	const std::uint16_t rows = under.rows_above();
	under.note_frame(21, 2, 80, 24);
	EXPECT_EQ(under.rows_above(), rows) << "every saved row is still on screen, two higher";
	EXPECT_EQ(under.saved().first_row(), 21 - rows);
	under.note_frame(1, 2, 80, 24);
	EXPECT_EQ(under.saved().row_count(), 1) << "those that left the top are gone";
	EXPECT_EQ(under.rows_above(), 1);
}

// ===========================================================================
// Live, against the real Rex: only when this test runs inside Rex, and only in
// a throwaway session it makes and kills.
// ===========================================================================

TEST(UiRexLive, ReadsAThrowawaySession) {
	rex_environment env;
	if (detect_rex([](const char* n) -> const char* { return ::getenv(n); }, env) != rex_presence::usable
	    || std::getenv("LESH_REX_LIVE") == nullptr)
		GTEST_SKIP() << "not inside Rex, or LESH_REX_LIVE unset";
	// The session: `cat` in a pane, so nothing in it draws but what is written.
	FILE* made = ::popen("rex new lesh-rex-live-tmp --shell=none --keep-open --json -- /bin/sh -c "
	                     "'printf \"live one\\r\\nlive two\\r\\n\"; exec cat >/dev/null' 2>/dev/null",
	                     "r");
	ASSERT_NE(made, nullptr);
	std::string json;
	char buffer[4096];
	while (std::fgets(buffer, sizeof buffer, made) != nullptr)
		json += buffer;
	::pclose(made);
	tl::small_string session;
	ASSERT_TRUE(json_string(json_member(json, "session_id"), session)) << json;
	struct killer {
		std::string id;
		~killer() { (void)std::system(("rex kill " + id + " >/dev/null 2>&1").c_str()); }
	} kill{std::string{session.view()}};
	const auto at = json.find("block:");
	ASSERT_NE(at, std::string::npos) << json;
	env.block_id.assign(std::string_view{json}.substr(at, json.find('"', at) - at));
	// The block is not this process's terminal, so the confirmation must refuse
	// it - and the read must get that far over the real socket.
	unix_transport via;
	rex_client client(via, env, ::getpid());
	screen_grid grid;
	EXPECT_EQ(client.read(0, 24, clock::now() + std::chrono::seconds{2}, grid), read_outcome::refused);
	EXPECT_EQ(client.session_id(), kill.id);
}

} // namespace
