#include "substrate/grapheme.h"

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace lesh::grapheme;

// #108. The correctness claim for a hand-rolled segmenter is only worth making
// because Unicode ships the evidence: auxiliary/GraphemeBreakTest.txt is 766
// machine-readable cases covering exactly GB1-GB13 and GB999. The vendored file
// is read at run time rather than baked into a generated fixture, so a stale
// table and a stale expectation cannot go stale together.

namespace {

std::string encode(char32_t cp) {
	std::string out;
	if (cp < 0x80) {
		out += static_cast<char>(cp);
	} else if (cp < 0x800) {
		out += static_cast<char>(0xC0 | (cp >> 6));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else if (cp < 0x10000) {
		out += static_cast<char>(0xE0 | (cp >> 12));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else {
		out += static_cast<char>(0xF0 | (cp >> 18));
		out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	}
	return out;
}

std::string encode(std::initializer_list<char32_t> cps) {
	std::string out;
	for (const char32_t cp : cps)
		out += encode(cp);
	return out;
}

struct conformance_case {
	std::string text;               // the case, encoded
	std::vector<std::size_t> boundaries;  // byte offsets, including 0 and size()
	std::string source;             // the original line, for the failure message
};

// `÷ 0061 × 0300 ÷` - U+00F7 marks a boundary, U+00D7 marks its absence.
std::vector<conformance_case> load_conformance(const std::string& path) {
	std::vector<conformance_case> cases;
	std::ifstream file(path);
	EXPECT_TRUE(file.is_open()) << "cannot open " << path;

	std::string line;
	while (std::getline(file, line)) {
		const std::string source = line;
		const auto hash = line.find('#');
		if (hash != std::string::npos)
			line.erase(hash);
		std::istringstream tokens(line);
		std::string token;
		conformance_case entry;
		while (tokens >> token) {
			if (token == "\xC3\xB7")
				entry.boundaries.push_back(entry.text.size());
			else if (token == "\xC3\x97")
				continue;
			else
				entry.text += encode(static_cast<char32_t>(std::stoul(token, nullptr, 16)));
		}
		if (entry.boundaries.empty())
			continue;
		entry.source = source;
		cases.push_back(std::move(entry));
	}
	return cases;
}

std::vector<std::size_t> forward_boundaries(std::string_view text) {
	std::vector<std::size_t> out{0};
	for (std::size_t i = 0; i < text.size();)
		out.push_back(i = next_boundary(text, i));
	return out;
}

std::vector<std::size_t> backward_boundaries(std::string_view text) {
	std::vector<std::size_t> out{text.size()};
	for (std::size_t i = text.size(); i > 0;)
		out.insert(out.begin(), i = prev_boundary(text, i));
	return out;
}

const std::vector<conformance_case>& conformance() {
	static const std::vector<conformance_case> cases =
		load_conformance(std::string(LESH_UCD_DIR) + "/GraphemeBreakTest.txt");
	return cases;
}

} // namespace

// ---------------------------------------------------------------------------
// The standard's own evidence
// ---------------------------------------------------------------------------

TEST(GraphemeConformance, TheVendoredFileIsTheOneWeMeasured) {
	// If this number moves, the UCD under third_party/ucd is not Unicode 17.0.0
	// and the generator's pin and the tables disagree about what is being tested.
	EXPECT_EQ(conformance().size(), 766u);
	EXPECT_STREQ(UNICODE_VERSION, "17.0.0");
}

TEST(GraphemeConformance, AllCasesSegmentForwards) {
	std::size_t passed = 0;
	for (const conformance_case& entry : conformance()) {
		const std::vector<std::size_t> got = forward_boundaries(entry.text);
		if (got == entry.boundaries)
			++passed;
		else
			ADD_FAILURE() << "forward: " << entry.source;
	}
	EXPECT_EQ(passed, conformance().size());
}

TEST(GraphemeConformance, AllCasesSegmentBackwards) {
	// prev_boundary re-derives the same set from the other end. GB12/GB13 and
	// GB9c are not decidable backwards, so this is the check that the safe-start
	// backup really is safe rather than merely usually right.
	std::size_t passed = 0;
	for (const conformance_case& entry : conformance()) {
		const std::vector<std::size_t> got = backward_boundaries(entry.text);
		if (got == entry.boundaries)
			++passed;
		else
			ADD_FAILURE() << "backward: " << entry.source;
	}
	EXPECT_EQ(passed, conformance().size());
}

// ---------------------------------------------------------------------------
// Boundaries, by hand
// ---------------------------------------------------------------------------

TEST(GraphemeBoundary, AsciiIsOneClusterPerByte) {
	EXPECT_EQ(next_boundary("hello", 0), 1u);
	EXPECT_EQ(next_boundary("hello", 4), 5u);
	EXPECT_EQ(prev_boundary("hello", 5), 4u);
	EXPECT_EQ(prev_boundary("hello", 1), 0u);
	EXPECT_EQ(prev_boundary("hello", 0), 0u);
}

TEST(GraphemeBoundary, CrLfIsOneCluster) {
	EXPECT_EQ(next_boundary("\r\n", 0), 2u);
	EXPECT_EQ(prev_boundary("\r\n", 2), 0u);
	// GB4/GB5 the other way round: LF then CR is two.
	EXPECT_EQ(next_boundary("\n\r", 0), 1u);
}

TEST(GraphemeBoundary, OneBackspaceDeletesTheWholeCluster) {
	// What the editor actually asks this module. Each of these is one keypress.
	const std::string acute = encode({0x0041, 0x0301});          // A + combining acute
	EXPECT_EQ(prev_boundary(acute, acute.size()), 0u);

	const std::string family = encode({0x1F469, 0x200D, 0x1F466});
	EXPECT_EQ(prev_boundary(family, family.size()), 0u);

	const std::string flag = encode({0x1F1E9, 0x1F1EA});
	EXPECT_EQ(prev_boundary(flag, flag.size()), 0u);

	// GB9c, the rule Unicode 15.1 added: क + virama + ष is one conjunct.
	const std::string conjunct = encode({0x0915, 0x094D, 0x0937});
	EXPECT_EQ(prev_boundary(conjunct, conjunct.size()), 0u);

	// Hangul jamo compose into one syllable (GB6-GB8).
	const std::string syllable = encode({0x1100, 0x1161, 0x11A8});
	EXPECT_EQ(prev_boundary(syllable, syllable.size()), 0u);
}

TEST(GraphemeBoundary, FlagsCountFromTheStartOfTheRun) {
	// GB12/GB13 pair regional indicators from the left, so the third flag letter
	// starts a new cluster. This is the case a naive backwards scan gets wrong.
	const std::string three = encode({0x1F1E9, 0x1F1EA, 0x1F1E9});
	EXPECT_EQ(next_boundary(three, 0), 8u);
	EXPECT_EQ(prev_boundary(three, three.size()), 8u);
	EXPECT_EQ(prev_boundary(three, 8), 0u);
}

// ---------------------------------------------------------------------------
// Width - the half no surveyed library answers (N-4)
// ---------------------------------------------------------------------------

TEST(GraphemeWidth, CombiningMarksCostNothing) {
	EXPECT_EQ(cluster_width(encode({0x0041, 0x0301})), 1);
	EXPECT_EQ(cluster_width(encode({0x0041, 0x0301, 0x0308, 0x0331})), 1);
	EXPECT_EQ(string_width("hello"), 5);
}

TEST(GraphemeWidth, ClusterWidthIsNotTheSumOfCodepointWidths) {
	// The measurement that decided #88: summing per-codepoint widths gives 4 for
	// each of these, and a clustering terminal renders 2. utf8proc has no API
	// that answers this, and neither does anything else surveyed.
	EXPECT_EQ(cluster_width(encode({0x1F469, 0x200D, 0x1F466})), 2);   // woman-ZWJ-boy
	EXPECT_EQ(cluster_width(encode({0x1F469, 0x1F3FB})), 2);           // + skin tone
	EXPECT_EQ(cluster_width(encode({0x1F1E9, 0x1F1EA})), 2);           // DE flag

	// helix's open TODO, spelled out: man facepalming, medium-light skin tone.
	EXPECT_EQ(cluster_width(encode({0x1F926, 0x1F3FC, 0x200D, 0x2642, 0xFE0F})), 2);
}

TEST(GraphemeWidth, WideCjkTakesTwoColumns) {
	EXPECT_EQ(cluster_width(encode({0x4E00})), 2);   // W
	EXPECT_EQ(cluster_width(encode({0x3000})), 2);   // F, ideographic space
	EXPECT_EQ(cluster_width(encode({0xFF21})), 2);   // F, fullwidth A
	EXPECT_EQ(cluster_width(encode({0x1100, 0x1161, 0x11A8})), 2);   // Hangul syllable
	EXPECT_EQ(string_width(encode({0x4E00, 0x0041, 0x4E01})), 5);
}

TEST(GraphemeWidth, VariationSelectorsOutrankTheDefaultPresentation) {
	EXPECT_EQ(cluster_width(encode({0x2764})), 1);            // heart, text by default
	EXPECT_EQ(cluster_width(encode({0x2764, 0xFE0F})), 2);    // VS16: emoji
	EXPECT_EQ(cluster_width(encode({0x2764, 0xFE0E})), 1);    // VS15: text
}

// THE WIDTHS REX DRAWS (#406). The popup's save-under restores cells Rex
// measured, and paints cells lesh measured beside them, so the two must agree.
// Each case was measured in a throwaway Rex 1.0.1 session (libghostty), by the
// cursor's column after the cluster.
TEST(GraphemeWidth, AgreesWithLibghostty) {
	EXPECT_EQ(cluster_width(encode({0x2764, 0xFE0F})), 2);             // red heart
	EXPECT_EQ(cluster_width(encode({0x263A, 0xFE0F})), 2);             // smiling face, emoji
	EXPECT_EQ(cluster_width(encode({0x263A})), 1);                     // and as text
	EXPECT_EQ(cluster_width(encode({0x1F469, 0x200D, 0x1F4BB})), 2);   // woman technologist
	EXPECT_EQ(cluster_width(encode({0x1F1E7, 0x1F1EC})), 2);           // BG flag
	EXPECT_EQ(cluster_width(encode({0x1F44D, 0x1F3FD})), 2);           // thumbs up, skin tone
	EXPECT_EQ(cluster_width(encode({0x0915, 0x094D, 0x0937})), 2);     // ksha, a conjunct
	EXPECT_EQ(cluster_width(encode({0x0915, 0x093F})), 2);             // ki, a spacing mark
	EXPECT_EQ(cluster_width(encode({0x0915, 0x094D})), 1);             // half ka
	EXPECT_EQ(string_width(encode({0x0928, 0x092E, 0x0938, 0x094D, 0x0924, 0x0947})), 4);
	EXPECT_EQ(cluster_width(encode({0x0E01, 0x0E48})), 1);             // Thai, a tone mark
	EXPECT_EQ(cluster_width(encode({0x0061, 0xFE0F})), 1);             // VS16 on a letter
	EXPECT_EQ(cluster_width(encode({0x0031, 0xFE0F})), 2);             // and on a keycap base
	EXPECT_EQ(cluster_width(encode({0x0023, 0xFE0F})), 2);
	EXPECT_EQ(cluster_width(encode({0x2714, 0xFE0E})), 1);             // heavy check, text
	EXPECT_EQ(cluster_width(encode({0x231A, 0xFE0E})), 1);             // watch, text
	EXPECT_EQ(cluster_width(encode({0x00A9, 0xFE0F})), 2);             // copyright, emoji
	EXPECT_EQ(cluster_width(encode({0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467})), 2);
}

// THE TWO MODELS (#410), one cluster class per line: what a terminal draws with
// mode 2027 on (the cluster is one glyph) and with it off (each codepoint its
// own cells). Ghostty is the reference for both: src/unicode/grapheme.zig
// `graphemeWidthEffect` for the first, `width` in src/build/uucode_config.zig
// for the second.
TEST(GraphemeWidth, ClusterClassesUnderBothModels) {
	width_policy codepoints;
	codepoints.clusters = false;
	struct one_case {
		const char* name;
		std::vector<char32_t> cps;
		int clustered;
		int summed;
	};
	const std::vector<one_case> cases{
		{"ZWJ family", {0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467}, 2, 6},
		{"woman-ZWJ-boy", {0x1F469, 0x200D, 0x1F466}, 2, 4},
		{"flag", {0x1F1E9, 0x1F1EA}, 2, 4},
		{"lone regional indicator", {0x1F1E9}, 2, 2},
		{"skin tone on an emoji", {0x1F44D, 0x1F3FD}, 2, 4},
		{"skin tone on a text-default base", {0x261D, 0x1F3FB}, 2, 3},
		{"lone skin tone", {0x1F3FB}, 2, 2},
		{"VS16 on a text-default pictograph", {0x2764, 0xFE0F}, 2, 1},
		{"VS16 on a keycap base", {0x0031, 0xFE0F, 0x20E3}, 2, 1},
		{"VS15 on an emoji-default pictograph", {0x231A, 0xFE0E}, 1, 2},
		{"VS15 on a CJK ideograph: ignored", {0x4E00, 0xFE0E}, 2, 2},
		{"combining marks", {0x0041, 0x0301, 0x0308}, 1, 1},
		{"emoji presentation", {0x1F600}, 2, 2},
		{"CJK", {0x4E00}, 2, 2},
		{"Hangul L V T", {0x1100, 0x1161, 0x11A8}, 2, 2},
		{"conjunct", {0x0915, 0x094D, 0x0937}, 2, 2},
		{"tone mark", {0x0E01, 0x0E48}, 1, 1},
	};
	for (const one_case& c : cases) {
		std::string text;
		for (const char32_t cp : c.cps)
			text += encode(cp);
		EXPECT_EQ(cluster_width(text), c.clustered) << c.name << ", clustered";
		EXPECT_EQ(cluster_width(text, codepoints), c.summed) << c.name << ", summed";
		EXPECT_EQ(next_boundary(text, 0), text.size()) << c.name << " is one cluster";
	}
	// Segmentation does not depend on the model: a line still steps by cluster.
	const std::string line = encode({0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467, 0x1F1E9, 0x1F1EA});
	EXPECT_EQ(string_width(line), 4);
	EXPECT_EQ(string_width(line, codepoints), 10);
	EXPECT_EQ(string_width("plain", codepoints), 5);
}

TEST(GraphemeWidth, ControlsOccupyNoColumn) {
	EXPECT_EQ(cluster_width("\t"), 0);
	EXPECT_EQ(cluster_width("\n"), 0);
	EXPECT_EQ(cluster_width(""), 0);
	EXPECT_EQ(cluster_width(encode({0x200B})), 0);   // zero width space
}

TEST(GraphemeWidth, PolicyBendsTheAnswerWithoutTouchingTheTables) {
	// The helix lesson: the right width belongs to the terminal on the far side
	// of the pty, not to Unicode. These are the three knobs #108 asks to exist.
	constexpr char32_t INVERTED_BANG = 0x00A1;   // East_Asian_Width Ambiguous
	EXPECT_EQ(cluster_width(encode({INVERTED_BANG})), 1);

	width_policy cjk;
	cjk.ambiguous = 2;
	EXPECT_EQ(cluster_width(encode({INVERTED_BANG}), cjk), 2);

	width_policy unicode8;
	unicode8.emoji_presentation = 1;
	EXPECT_EQ(cluster_width(encode({0x1F469}), unicode8), 1);

	width_policy no_clustering;
	no_clustering.clusters = false;
	EXPECT_EQ(cluster_width(encode({0x1F469, 0x200D, 0x1F466}), no_clustering), 4);

	// The default is unchanged by any of that.
	EXPECT_EQ(cluster_width(encode({0x1F469, 0x200D, 0x1F466})), 2);
}

TEST(GraphemeWidth, AmbiguousIsSurfacedAsAClassNotSilentlyResolved) {
	// widecharwidth's design, and UAX #11's reason for it: a caller that cares
	// can see that a choice was made on its behalf.
	EXPECT_EQ(codepoint_width_class(0x00A1), width_class::ambiguous);
	EXPECT_EQ(codepoint_width_class(0x4E00), width_class::two);
	EXPECT_EQ(codepoint_width_class(0x0041), width_class::one);
	EXPECT_EQ(codepoint_width_class(0x0301), width_class::zero);
}

// ---------------------------------------------------------------------------
// The ASCII fast path (#305)
//
// next_boundary, cluster_width and string_width answer a printable ASCII byte
// on its own without the state machine or the tables. The property: over every
// ASCII byte, followed by every ASCII byte, a combining mark, a ZWJ, each
// variation selector and the end of input, the shortcut and the general path
// give the same answer under every width policy.
// ---------------------------------------------------------------------------

namespace {

std::vector<width_policy> every_policy_knob() {
	std::vector<width_policy> policies(5);
	policies[1].ambiguous = 2;
	policies[2].emoji_presentation = 1;
	policies[3].clusters = false;
	policies[4].ambiguous = 2;
	policies[4].emoji_presentation = 1;
	policies[4].clusters = false;
	return policies;
}

// The general string_width: every cluster through the general path.
int general_string_width(std::string_view text, const width_policy& policy) {
	int total = 0;
	for (std::size_t i = 0; i < text.size();) {
		const std::size_t next = detail::next_boundary_general(text, i);
		total += cluster_width_general(text.substr(i, next - i), policy);
		i = next;
	}
	return total;
}

} // namespace

TEST(GraphemeAsciiFastPath, AgreesWithTheGeneralPathAfterEveryAsciiByte) {
	std::vector<std::string> followers;
	for (int b = 0; b < 0x80; ++b)
		followers.emplace_back(1, static_cast<char>(b));
	followers.push_back(encode({0x0301}));   // combining acute: joins a base
	followers.push_back(encode({0x200D}));   // ZWJ
	followers.push_back(encode({0xFE0E}));   // VS15
	followers.push_back(encode({0xFE0F}));   // VS16: `#` VS16 is a keycap
	followers.emplace_back();                // end of input

	const std::vector<width_policy> policies = every_policy_knob();
	for (int lead = 0; lead < 0x80; ++lead) {
		for (const std::string& follower : followers) {
			const std::string text = std::string(1, static_cast<char>(lead)) + follower;
			SCOPED_TRACE(::testing::Message() << "lead 0x" << std::hex << lead
			                                  << ", follower of " << std::dec
			                                  << follower.size() << " bytes, first 0x"
			                                  << std::hex
			                                  << (follower.empty() ? -1
			                                      : static_cast<unsigned char>(follower[0])));
			const std::size_t boundary = next_boundary(text, 0);
			EXPECT_EQ(boundary, detail::next_boundary_general(text, 0));
			for (const width_policy& policy : policies) {
				EXPECT_EQ(cluster_width(text, policy),
				          cluster_width_general(text, policy));
				EXPECT_EQ(string_width(text, policy), general_string_width(text, policy));
			}
			if (is_lone_printable_ascii(text, 0)) {
				EXPECT_EQ(boundary, 1u);
				for (const width_policy& policy : policies)
					EXPECT_EQ(cluster_width_general(text, policy), 1);
			}
		}
	}
}

TEST(GraphemeAsciiFastPath, ControlsTabAndDelStayZeroColumnsUnderEveryPolicy) {
	// Not printable, so not the shortcut's: the general path answers them, and
	// its answer is zero whatever the policy says.
	for (const width_policy& policy : every_policy_knob()) {
		for (int b = 0; b < 0x20; ++b) {
			const std::string one(1, static_cast<char>(b));
			EXPECT_FALSE(is_lone_printable_ascii(one, 0));
			EXPECT_EQ(cluster_width(one, policy), 0) << "byte 0x" << std::hex << b;
		}
		EXPECT_FALSE(is_lone_printable_ascii("\x7f", 0));
		EXPECT_EQ(cluster_width("\x7f", policy), 0);
		EXPECT_EQ(cluster_width("\tx", policy), 0);
		EXPECT_EQ(string_width("a\tb\x7f" "c", policy), 3);
	}
}

// ---------------------------------------------------------------------------
// Malformed UTF-8 (N-4)
//
// The line editor's buffer is bytes the user typed or pasted, which is to say
// bytes. Every one of these runs under ASan and UBSan on the ctest --preset
// debug gate, where #59, #62 and #63 each caught real undefined behaviour from a
// one-line input.
// ---------------------------------------------------------------------------

TEST(GraphemeMalformed, EveryBadByteIsItsOwnCluster) {
	// One byte consumed per malformed unit: a caller always advances, so a scan
	// over arbitrary bytes terminates.
	EXPECT_EQ(next_boundary("\xFF", 0), 1u);
	EXPECT_EQ(next_boundary("\x80", 0), 1u);            // stray continuation
	EXPECT_EQ(next_boundary("\xC0\x80", 0), 1u);        // overlong NUL
	EXPECT_EQ(next_boundary("\xED\xA0\x80", 0), 1u);    // surrogate half
	EXPECT_EQ(next_boundary("\xF5\x80\x80\x80", 0), 1u);// above U+10FFFF
	EXPECT_EQ(next_boundary("\xE2\x82", 0), 1u);        // truncated at end of input
	EXPECT_EQ(next_boundary("\xE2\x82" "a", 0), 1u);    // truncated by a lead byte
}

TEST(GraphemeMalformed, ScansTerminateAndAdvanceOverArbitraryBytes) {
	std::string junk;
	for (int b = 0; b < 256; ++b)
		junk += static_cast<char>(b);
	junk += encode({0x1F469, 0x200D, 0x1F466});
	junk += "\xF0\x9F";

	std::size_t steps = 0;
	for (std::size_t i = 0; i < junk.size(); ++steps) {
		const std::size_t next = next_boundary(junk, i);
		ASSERT_GT(next, i) << "next_boundary stalled at " << i;
		i = next;
	}
	EXPECT_GT(steps, 0u);

	for (std::size_t i = junk.size(); i > 0;) {
		const std::size_t prev = prev_boundary(junk, i);
		ASSERT_LT(prev, i) << "prev_boundary stalled at " << i;
		i = prev;
	}

	// Width over the same garbage is finite and never negative.
	EXPECT_GT(string_width(junk), 0);
}

TEST(GraphemeMalformed, ValidTextSurroundedByGarbageStillSegments) {
	const std::string text = "\xFF" + encode({0x0041, 0x0301}) + "\xC0" + encode({0x4E00});
	EXPECT_EQ(next_boundary(text, 0), 1u);            // the bad byte alone
	EXPECT_EQ(next_boundary(text, 1), 4u);            // A + acute
	EXPECT_EQ(next_boundary(text, 4), 5u);            // the second bad byte
	EXPECT_EQ(next_boundary(text, 5), 8u);            // the ideograph
	EXPECT_EQ(prev_boundary(text, text.size()), 5u);
}

TEST(GraphemeMalformed, DecodingRejectsTheSequencesThatBypassLengthChecks) {
	EXPECT_FALSE(decode("\xC0\xAF", 0).valid);              // overlong '/'
	EXPECT_FALSE(decode("\xE0\x80\xAF", 0).valid);          // overlong '/'
	EXPECT_FALSE(decode("\xF0\x80\x80\xAF", 0).valid);      // overlong '/'
	EXPECT_TRUE(decode("\x2F", 0).valid);
	EXPECT_EQ(static_cast<unsigned>(decode("\xC0\xAF", 0).cp), 0xFFFDu);
	EXPECT_EQ(decode("\xC0\xAF", 0).length, 1u);
	EXPECT_EQ(decode("", 0).length, 0u);                    // end of input, no stall
}

// ---------------------------------------------------------------------------
// The tables themselves
// ---------------------------------------------------------------------------

TEST(GraphemeTables, StayTheSizeTheResearchBudgeted) {
	// ~33 KB was the number ADR-0005 was argued against, so it is the number that
	// has to hold. utf8proc's equivalent data is 336,606 bytes; ICU is 33 MB.
	constexpr std::size_t total =
		sizeof(tables::STAGE1) + sizeof(tables::STAGE2) + sizeof(tables::RECORDS);
	static_assert(total < 40 * 1024, "the trie has outgrown its budget");
	EXPECT_LT(total, 40u * 1024u);

	// Everything is constant-folded: the tables cost binary size and nothing else.
	static_assert(lookup(U'一').east_asian_width == eaw::w);
	static_assert(lookup(0x200D).cluster_break == gcb::zwj);
	static_assert(lookup(0x094D).conjunct == incb::linker);
	static_assert(lookup(0x1F469).extended_pictographic);
	static_assert(cluster_width("A") == 1);
}

TEST(GraphemeTables, CodepointsPastTheCodespaceDegradeRatherThanReadOffTheEnd) {
	EXPECT_EQ(lookup(0x110000).cluster_break, lookup(0xFFFD).cluster_break);
	EXPECT_EQ(lookup(0xFFFFFFFF).east_asian_width, lookup(0xFFFD).east_asian_width);
}

// `${#x}` (#235). Code points, not clusters and not bytes - bash 5.3 and zsh 5.9
// both count `e` + U+0301 as two. Malformed bytes follow zsh 5.9 on macOS,
// measured: each counts one, except a tail that is still a well-formed PREFIX
// when the string ends, which counts one in all.
TEST(GraphemeCharacters, CountsCodePoints) {
	EXPECT_EQ(characters(""), 0u);
	EXPECT_EQ(characters("hello"), 5u);
	EXPECT_EQ(characters("\xC3\xA9\xE4\xB8\xAD" "x"), 3u);          // é中x
	EXPECT_EQ(characters("e\xCC\x81"), 2u) << "a combining mark is its own code point";
	EXPECT_EQ(characters("\xF0\x9F\x98\x80"), 1u);
	EXPECT_EQ(characters(std::string_view("a\0b", 3)), 3u);
}

TEST(GraphemeCharacters, MalformedBytesCountAsZshCountsThem) {
	EXPECT_EQ(characters("\xFF\xFE" "a"), 3u);
	EXPECT_EQ(characters("\x80\x80" "a"), 3u) << "a stray continuation is a character";
	EXPECT_EQ(characters("\xC0\x80"), 2u) << "overlong";
	EXPECT_EQ(characters("\xED\xA0\x80"), 3u) << "surrogate";
	EXPECT_EQ(characters("\xF4\x90\x80\x80"), 4u) << "past U+10FFFF";
	EXPECT_EQ(characters("\xF8\x88\x80\x80\x80"), 5u);
	EXPECT_EQ(characters("\xE3\x81" "a"), 3u) << "truncated by an ASCII byte";
	EXPECT_EQ(characters("\xE3\x81\xE3\x81"), 3u) << "truncated by a lead, then a tail";
	EXPECT_EQ(characters("\xC3\xA9\x80"), 2u);
	EXPECT_EQ(characters("\x80\xC3\xA9"), 2u);
	EXPECT_EQ(characters("\xE1\x80\x80\x80"), 2u);
}

TEST(GraphemeCharacters, AnIncompleteTailCountsOnceOnlyIfItCouldStillBeValid) {
	EXPECT_EQ(characters("\xE3\x81"), 1u);
	EXPECT_EQ(characters("\xF0\x9F\x98"), 1u);
	EXPECT_EQ(characters("x\xF0\x9F\x98"), 2u);
	EXPECT_EQ(characters("a\xF0\x9F"), 2u);
	EXPECT_EQ(characters("\xE0\xA0"), 1u);
	EXPECT_EQ(characters("\xC3"), 1u);
	EXPECT_EQ(characters("\xE0\x80"), 2u) << "can only become an overlong";
	EXPECT_EQ(characters("\xED\xA0"), 2u) << "can only become a surrogate";
	EXPECT_EQ(characters("\xF4\x90"), 2u) << "can only pass U+10FFFF";
	EXPECT_EQ(characters("\xF0\x9F\x98\x98\x98"), 2u) << "complete, then a stray byte";
}

// `${x:offset:length}` (#239) slices by the rule characters() counts by, so the
// character at every index advance_characters() reaches is one of the ones
// characters() counted, and `${x:0:${#x}}` is always all of x.
TEST(GraphemeCharacters, AdvancingStepsOverWhatCharactersCounts) {
	EXPECT_EQ(advance_characters("abcdef", 0, 0), 0u);
	EXPECT_EQ(advance_characters("abcdef", 0, 2), 2u);
	EXPECT_EQ(advance_characters("abcdef", 2, 3), 5u);
	EXPECT_EQ(advance_characters("abcdef", 0, 99), 6u) << "stops at the end";
	EXPECT_EQ(advance_characters("abcdefghijklmnopqrstuvwxyz", 1, 17), 18u)
		<< "past the eight-byte stride and back to single steps";
	const std::string_view mixed = "\xC3\xA9\xE4\xB8\xAD" "x";   // é中x
	EXPECT_EQ(advance_characters(mixed, 0, 1), 2u);
	EXPECT_EQ(advance_characters(mixed, 0, 2), 5u);
	EXPECT_EQ(advance_characters(mixed, 2, 1), 5u);
	EXPECT_EQ(advance_characters(mixed, 0, 3), 6u);
	EXPECT_EQ(advance_characters("e\xCC\x81x", 0, 1), 1u) << "a code point, not a cluster";
	EXPECT_EQ(advance_characters("\xFF\xFE" "ab", 0, 1), 1u) << "a bad byte is one";
	EXPECT_EQ(advance_characters("a\xE3\x81", 0, 2), 3u)
		<< "a viable unfinished tail is one character, as characters() counts it";
	EXPECT_EQ(advance_characters("\xE0\x80", 0, 1), 1u) << "a dead tail is byte by byte";

	for (const std::string_view s :
	     {std::string_view("hello"), mixed, std::string_view("a\xE3\x81"),
	      std::string_view("\x80\xC3\xA9\xF0\x9F\x98")})
		EXPECT_EQ(advance_characters(s, 0, characters(s)), s.size()) << s;
}

// character_length and character_before are the step behind characters() (#238):
// walked forwards they must count what characters() counts, and walked backwards
// they must land on exactly the boundaries the forward walk found.
TEST(GraphemeCharacters, TheStepWalksTheSameBoundariesBothWays) {
	for (const std::string_view text :
	     {std::string_view{"hello"}, std::string_view{"\xC3\xA9\xE4\xB8\xAD" "x"},
	      std::string_view{"\x80\x80" "a"}, std::string_view{"\xE3\x81" "a"},
	      std::string_view{"\xE3\x81\xE3\x81"}, std::string_view{"\xC3\xA9\x80"},
	      std::string_view{"\xE1\x80\x80\x80"}, std::string_view{"\xF0\x9F\x98\x98\x98"},
	      std::string_view{"a\xF0\x9F\x98"}, std::string_view{"\xE0\x80"},
	      std::string_view{"\x80\x80\x80\x80\x80\xC3\xA9"},
	      std::string_view{"\xF0\x9F\x98\x80\x80\x80\x80"}}) {
		std::vector<std::size_t> forward{0};
		for (std::size_t at = 0; at < text.size();)
			forward.push_back(at += character_length(text, at));
		EXPECT_EQ(forward.size() - 1, characters(text));
		std::vector<std::size_t> backward{text.size()};
		for (std::size_t at = text.size(); at > 0;)
			backward.insert(backward.begin(), at = character_before(text, at));
		EXPECT_EQ(forward, backward);
	}
}
