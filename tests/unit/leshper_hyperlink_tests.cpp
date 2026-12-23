// OSC 8 HYPERLINKS (#410): the URI's spelling, the blitter's bytes around
// linked cells - on a paint and on every kind of diff - and the completion
// popup's links, which take no column anywhere.

#include "leshper/blit.h"
#include "leshper/chrome_setting.h"
#include "leshper/layout.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "substrate/hyperlink.h"

#include <gtest/gtest.h>

#include <regex>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::leshper;
namespace hyperlink = lesh::hyperlink;

namespace {

std::string uri_of(std::string_view host, std::string_view directory, std::string_view name = {}) {
	std::string out;
	hyperlink::append_file_uri(out, host, directory, name);
	return out;
}

std::string open_of(std::string_view uri, std::string_view id = {}) {
	std::string out;
	hyperlink::append_open(out, uri, id);
	return out;
}

constexpr std::string_view kClose = "\x1b]8;;\x1b\\";

// `bytes` with every OSC 8 sequence taken out: what the terminal measures.
std::string without_links(const std::string& bytes) {
	static const std::regex osc8{"\x1b\\]8;[^\x1b]*\x1b\\\\"};
	return std::regex_replace(bytes, osc8, "");
}

std::string as_string(const lesh::tl::small_string& bytes) { return std::string{bytes.data(), bytes.size()}; }

} // namespace

TEST(LeshperHyperlink, AFileUriIsHostAndPathWithEverythingElsePercentEncoded) {
	EXPECT_EQ(uri_of("box", "/home/u", "a.txt"), "file://box/home/u/a.txt");
	EXPECT_EQ(uri_of("box", "/home/u/", "a.txt"), "file://box/home/u/a.txt") << "one slash";
	EXPECT_EQ(uri_of("box", "/"), "file://box/");
	// A space, `;`, `%`, a control byte and every byte of a multi-byte
	// character: printable ASCII out, whatever the name.
	EXPECT_EQ(uri_of("my host", "/tmp/a b;c%", "\xc3\xbc\x01.txt"),
	          "file://my%20host/tmp/a%20b%3Bc%25/%C3%BC%01.txt");
	// A host's `/` cannot start the path.
	EXPECT_EQ(uri_of("a/b", "/x"), "file://a%2Fb/x");
	for (const char c : uri_of("h\x1b", "/\x07\x9c\x7f", "n"))
		EXPECT_TRUE(c > 0x20 && c < 0x7f) << static_cast<int>(static_cast<unsigned char>(c));
}

TEST(LeshperHyperlink, TheSequencesAreOscEightEndedBySt) {
	EXPECT_EQ(open_of("file://h/x"), "\x1b]8;;file://h/x\x1b\\");
	EXPECT_EQ(open_of("file://h/x", "7"), "\x1b]8;id=7;file://h/x\x1b\\");
	std::string close;
	hyperlink::append_close(close);
	EXPECT_EQ(close, kClose);
}

TEST(LeshperHyperlink, OnlyTheHostsKnownToReadThemGetLinks) {
	using lesh::terminal_host;
	for (const terminal_host host : {terminal_host::rex, terminal_host::ghostty, terminal_host::kitty,
	                                 terminal_host::iterm, terminal_host::wezterm})
		EXPECT_TRUE(hyperlink::host_reads_hyperlinks(host)) << static_cast<int>(host);
	for (const terminal_host host : {terminal_host::unknown, terminal_host::other})
		EXPECT_FALSE(hyperlink::host_reads_hyperlinks(host)) << static_cast<int>(host);
}

TEST(LeshperHyperlink, ALinkIsPartOfThePictureAndTakesNoCell) {
	cluster_pool pool;
	surface plain{10, 1};
	(void)plain.write(pool, 0, 0, "ab cd", style{});
	surface linked = plain;
	linked.add_link(0, 3, 5, "file://h/cd");
	for (std::uint16_t column = 0; column < 10; ++column)
		EXPECT_EQ(plain.at(0, column), linked.at(0, column)) << column;
	EXPECT_FALSE(plain == linked) << "a diff must see a link come and go";
	// Clipped to the grid; an empty span adds nothing; a clear forgets them.
	linked.add_link(0, 8, 40, "file://h/x");
	linked.add_link(0, 4, 4, "file://h/y");
	linked.add_link(3, 0, 1, "file://h/z");
	ASSERT_EQ(linked.link_count(), 2u);
	EXPECT_EQ(linked.link(1).end, 10);
	linked.clear();
	EXPECT_FALSE(linked.has_links());
}

TEST(LeshperHyperlink, APaintWrapsExactlyTheLinkedCells) {
	cluster_pool pool;
	const blitter blit{pool};
	surface plain{10, 1};
	(void)plain.write(pool, 0, 0, "ab cd", style{});
	surface linked = plain;
	linked.add_link(0, 3, 5, "file://h/cd");

	const std::string before = as_string(blit.paint(plain));
	const std::string after = as_string(blit.paint(linked));
	std::string expected = before;
	const std::size_t at = expected.find("cd");
	ASSERT_NE(at, std::string::npos) << before;
	expected.insert(at + 2, kClose);
	expected.insert(at, "\x1b]8;;file://h/cd\x1b\\");
	EXPECT_EQ(after, expected) << ::testing::PrintToString(after);
	EXPECT_EQ(without_links(after), before);
}

TEST(LeshperHyperlink, ADiffRewritesTheCellsWhoseLinkChangedAndNothingElse) {
	cluster_pool pool;
	const blitter blit{pool};
	surface plain{10, 1};
	(void)plain.write(pool, 0, 0, "ab cd", style{});
	surface linked = plain;
	linked.add_link(0, 3, 5, "file://h/cd");
	surface elsewhere = plain;
	elsewhere.add_link(0, 3, 5, "file://h/other");

	// Same cells, a link arrives: its cells written again inside it.
	const std::string arrive = as_string(blit.update(plain, linked));
	EXPECT_NE(arrive.find("\x1b]8;;file://h/cd\x1b\\cd\x1b]8;;\x1b\\"), std::string::npos)
		<< ::testing::PrintToString(arrive);
	EXPECT_EQ(arrive.find("ab"), std::string::npos) << ::testing::PrintToString(arrive);
	// It goes: the cells written again, outside any link.
	const std::string leave = as_string(blit.update(linked, plain));
	EXPECT_NE(leave.find("cd"), std::string::npos) << ::testing::PrintToString(leave);
	EXPECT_EQ(leave.find("\x1b]8"), std::string::npos) << ::testing::PrintToString(leave);
	// Another URI over the same cells.
	const std::string moved = as_string(blit.update(linked, elsewhere));
	EXPECT_NE(moved.find("\x1b]8;;file://h/other\x1b\\cd\x1b]8;;\x1b\\"), std::string::npos)
		<< ::testing::PrintToString(moved);
	// Nothing changed: nothing written.
	EXPECT_TRUE(blit.update(linked, surface{linked}).empty());

	// One cell inside an unchanged link: that cell alone, inside the link.
	surface edited{10, 1};
	(void)edited.write(pool, 0, 0, "ab ce", style{});
	edited.add_link(0, 3, 5, "file://h/cd");
	const std::string one = as_string(blit.update(linked, edited));
	EXPECT_NE(one.find("\x1b]8;;file://h/cd\x1b\\e\x1b]8;;\x1b\\"), std::string::npos)
		<< ::testing::PrintToString(one);
	EXPECT_EQ(without_links(one).find('c'), std::string::npos) << ::testing::PrintToString(one);
}

TEST(LeshperHyperlink, NoLinkIsLeftOpenOverAnEraseOrAMove) {
	cluster_pool pool;
	const blitter blit{pool};
	surface two{10, 2};
	(void)two.write(pool, 0, 0, "x", style{});
	(void)two.write(pool, 1, 0, "yz", style{});
	two.add_link(0, 0, 1, "file://h/x");
	two.add_link(1, 1, 2, "file://h/z");
	const std::string painted = as_string(blit.paint(two));
	// Every open closed before the next byte that is not a glyph of its own.
	std::size_t at = 0;
	int opens = 0;
	while ((at = painted.find("\x1b]8;;file", at)) != std::string::npos) {
		++opens;
		const std::size_t end = painted.find(kClose, at);
		ASSERT_NE(end, std::string::npos) << ::testing::PrintToString(painted);
		const std::size_t text = painted.find("\x1b\\", at) + 2;
		EXPECT_EQ(end - text, 1u) << "one glyph inside: " << ::testing::PrintToString(painted);
		at = end;
	}
	EXPECT_EQ(opens, 2);
	EXPECT_EQ(without_links(painted), as_string(blit.paint([&] {
		          surface bare{10, 2};
		          (void)bare.write(pool, 0, 0, "x", style{});
		          (void)bare.write(pool, 1, 0, "yz", style{});
		          return bare;
	          }())));
}

// --- The completion popup's links -------------------------------------------

namespace {

struct offered {
	std::string_view text;
	pager_kind kind = pager_kind::file;
	pager_origin origin = pager_origin::none;
};

state popup_state(std::string_view buffer, std::size_t from, const std::vector<offered>& list,
                  std::string_view directory) {
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), buffer);
	s.cursor = s.buffer.end_position();
	s.columns = 40;
	s.rows = 20;
	for (const offered& one : list) {
		pager_candidate made;
		made.text.assign(one.text);
		made.kind = one.kind;
		made.origin = static_cast<std::uint8_t>(one.origin);
		s.pager.candidates.push_back(made);
	}
	s.pager.open = true;
	s.pager.menu = complete_menu::popup;
	s.pager.replace_from = position::from_byte_offset(from);
	s.pager.replace_to = s.buffer.end_position();
	s.pager.link_directory.assign(directory);
	return s;
}

std::string text_at(const cluster_pool& pool, const surface& screen, const cell_link& one) {
	std::string out;
	for (std::uint16_t column = one.begin; column < one.end; ++column)
		if (!screen.at(one.row, column).glyph.is_continuation())
			out.append(pool.cluster_of(screen.at(one.row, column).glyph));
	return out;
}

} // namespace

TEST(LeshperHyperlinkPopup, ThePathsLabelsLinkToTheirFilesAndNothingElseDoes) {
	const state s = popup_state("cat a", 4,
	                            {{"album.txt"},
	                             {"a dir", pager_kind::directory},
	                             {"a\\ b", pager_kind::file},
	                             {"awk", pager_kind::executable, pager_origin::command},
	                             {"apple", pager_kind::word}},
	                            "/home/u");
	cluster_pool pool;
	layout_input in = input_for(s, "$ ");
	in.links = true;
	in.link_host = "box";
	layout linked;
	lay_out(pool, in, linked);

	ASSERT_EQ(linked.screen.link_count(), 2u);
	const cell_link& first = linked.screen.link(0);
	EXPECT_EQ(linked.screen.link_uri(first), "file://box/home/u/album.txt");
	EXPECT_EQ(text_at(pool, linked.screen, first), "album.txt");
	const cell_link& second = linked.screen.link(1);
	EXPECT_EQ(linked.screen.link_uri(second), "file://box/home/u/a%20dir");
	EXPECT_EQ(text_at(pool, linked.screen, second), "a dir");
	EXPECT_EQ(second.row, first.row + 1);
	EXPECT_TRUE(linked.popup_rect.contains(first.row, first.begin));

	// Off, or with no directory: the same cells, no link.
	for (const bool links : {false, true}) {
		state other = s;
		if (links)
			other.pager.link_directory.clear();
		layout_input plain_in = input_for(other, "$ ");
		plain_in.links = links;
		plain_in.link_host = "box";
		layout plain;
		lay_out(pool, plain_in, plain);
		EXPECT_FALSE(plain.screen.has_links()) << links;
		ASSERT_EQ(plain.screen.rows(), linked.screen.rows());
		for (std::uint16_t row = 0; row < plain.screen.rows(); ++row)
			for (std::uint16_t column = 0; column < plain.screen.columns(); ++column)
				ASSERT_EQ(plain.screen.at(row, column), linked.screen.at(row, column))
					<< "the link moved a cell at " << row << "," << column;

		// And the bytes: the linked frame is the plain one plus the links.
		const blitter blit{pool};
		EXPECT_EQ(without_links(as_string(blit.paint(linked.screen))),
		          as_string(blit.paint(plain.screen)));
	}
}
