#include "substrate/unicode_ctype.h"

#include <gtest/gtest.h>

#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::unicode;

// #397. The tables are generated from UnicodeData.txt; this reads the same
// vendored file at run time and checks every codepoint's category and simple
// case mappings through the trie, so a packing bug in the generator or an
// accessor that indexes the wrong record cannot pass. The behaviour tests below
// are what zsh's (U) (L) (C) and [[:class:]] answer on the reference machine.

namespace {

std::string mapped(std::string_view text, case_change mode) {
	std::string out;
	change_case(text, mode, [&](char c) { out.push_back(c); });
	return out;
}

std::string upper(std::string_view text) { return mapped(text, case_change::upper); }
std::string lower(std::string_view text) { return mapped(text, case_change::lower); }
std::string caps(std::string_view text) { return mapped(text, case_change::capitalize); }

constexpr const char* GC_NAMES[] = {"Cn", "Lu", "Ll", "Lt", "Lm", "Lo", "Mn", "Mc", "Me", "Nd",
                                    "Nl", "No", "Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po", "Sm",
                                    "Sc", "Sk", "So", "Zs", "Zl", "Zp", "Cc", "Cf", "Cs", "Co"};

} // namespace

TEST(UnicodeCtype, EveryCodepointAgreesWithUnicodeData) {
	std::ifstream file(std::string(LESH_UCD_DIR) + "/UnicodeData.txt");
	ASSERT_TRUE(file) << "vendored UnicodeData.txt is missing";
	std::vector<std::uint8_t> category(0x110000, 0);
	std::vector<char32_t> up(0x110000), low(0x110000);
	for (char32_t cp = 0; cp < 0x110000; ++cp)
		up[cp] = low[cp] = cp;
	std::string line;
	char32_t range_first = 0;
	std::size_t lines = 0;
	while (std::getline(file, line)) {
		std::vector<std::string> f;
		std::size_t start = 0;
		for (std::size_t i = 0; i <= line.size(); ++i) {
			if (i == line.size() || line[i] == ';') {
				f.emplace_back(line.substr(start, i - start));
				start = i + 1;
			}
		}
		ASSERT_EQ(f.size(), 15u) << line;
		const auto cp = static_cast<char32_t>(std::stoul(f[0], nullptr, 16));
		std::uint8_t gc = 0xFF;
		for (std::uint8_t i = 0; i < sizeof GC_NAMES / sizeof GC_NAMES[0]; ++i)
			if (f[2] == GC_NAMES[i])
				gc = i;
		ASSERT_NE(gc, 0xFF) << line;
		++lines;
		if (f[1].ends_with(", First>")) {
			range_first = cp;
			continue;
		}
		const char32_t first = f[1].ends_with(", Last>") ? range_first : cp;
		for (char32_t c = first; c <= cp; ++c)
			category[c] = gc;
		if (!f[12].empty())
			up[cp] = static_cast<char32_t>(std::stoul(f[12], nullptr, 16));
		if (!f[13].empty())
			low[cp] = static_cast<char32_t>(std::stoul(f[13], nullptr, 16));
	}
	EXPECT_GT(lines, 40000u);
	std::size_t wrong = 0;
	for (char32_t cp = 0; cp < 0x110000 && wrong < 5; ++cp) {
		if (static_cast<std::uint8_t>(category_of(cp)) != category[cp] || to_upper(cp) != up[cp] ||
		    to_lower(cp) != low[cp]) {
			++wrong;
			ADD_FAILURE() << "U+" << std::hex << static_cast<unsigned>(cp);
		}
	}
	EXPECT_EQ(wrong, 0u);
}

TEST(UnicodeCtype, PastTheCodespaceReadsAsReplacementCharacter) {
	EXPECT_EQ(category_of(0x110000), category::so);
	EXPECT_EQ(category_of(0xFFFFFFFF), category::so);
}

TEST(UnicodeCtype, AsciiIsUnchanged) {
	EXPECT_EQ(upper("hello, World! 09_az{}"), "HELLO, WORLD! 09_AZ{}");
	EXPECT_EQ(lower("HELLO, World! 09_AZ@["), "hello, world! 09_az@[");
	EXPECT_EQ(caps("the QUICK brown-fox's 3rd jump"), "The Quick Brown-Fox'S 3rd Jump");
	for (char32_t c = 0; c < 0x80; ++c) {
		const bool l = c >= 'a' && c <= 'z';
		const bool u = c >= 'A' && c <= 'Z';
		EXPECT_EQ(to_upper(c), l ? c - 32 : c);
		EXPECT_EQ(to_lower(c), u ? c + 32 : c);
	}
}

TEST(UnicodeCtype, Latin1GreekAndCyrillic) {
	EXPECT_EQ(upper("ténébreux ølaf encyclopædia"), "TÉNÉBREUX ØLAF ENCYCLOPÆDIA");
	EXPECT_EQ(lower("TÉNÉBREUX ØLAF ENCYCLOPÆDIA"), "ténébreux ølaf encyclopædia");
	EXPECT_EQ(upper("ÿ"), "Ÿ");  // two bytes to two, across blocks: U+00FF to U+0178
	EXPECT_EQ(upper("ωμέγα"), "ΩΜΈΓΑ");
	EXPECT_EQ(lower("ΩΜΈΓΑ"), "ωμέγα");
	EXPECT_EQ(upper("Ἐν ἀρχῇ"), "ἘΝ ἈΡΧῇ") << "Greek Extended; ῇ has only a full (three-codepoint) uppercase";
	EXPECT_EQ(upper("привет ёж"), "ПРИВЕТ ЁЖ");
	EXPECT_EQ(lower("ПРИВЕТ ЁЖ"), "привет ёж");
}

TEST(UnicodeCtype, SimpleMappingsOnly) {
	// ß has no single-codepoint uppercase: zsh's ${(U)x} leaves it.
	EXPECT_EQ(upper("straße"), "STRAßE");
	EXPECT_EQ(lower("ẞ"), "ß");
	// Σ is σ wherever it stands; final sigma needs context.
	EXPECT_EQ(lower("ΣΑΣ"), "σασ");
	EXPECT_EQ(upper("ς"), "Σ");
	// The ligature ﬁ has no simple uppercase.
	EXPECT_EQ(upper("ﬁ"), "ﬁ");
}

TEST(UnicodeCtype, MappingsThatChangeLength) {
	// İ (two bytes) lowercases to i (one), ı uppercases to I. Not Turkish rules:
	// simple mappings are locale-free, and so is lesh.
	EXPECT_EQ(lower("İ"), "i");
	EXPECT_EQ(upper("ı"), "I");
	EXPECT_EQ(upper("i"), "I");
	// Ⱥ (U+023A, two bytes) and ⱥ (U+2C65, three).
	EXPECT_EQ(lower("Ⱥ"), "ⱥ");
	EXPECT_EQ(upper("ⱥ"), "Ⱥ");
	// K KELVIN SIGN (three bytes) lowercases to ASCII k.
	EXPECT_EQ(lower("\xE2\x84\xAA"), "k");
	// Deseret: four bytes both ways.
	EXPECT_EQ(lower("\xF0\x90\x90\x80"), "\xF0\x90\x90\xA8");
}

TEST(UnicodeCtype, UncasedTextIsCopied) {
	EXPECT_EQ(upper("漢字 ホ א ก"), "漢字 ホ א ก");
	EXPECT_EQ(upper("a\xCC\x90"), "A\xCC\x90") << "the base maps, the combining mark stays";
	EXPECT_EQ(upper("€½«»"), "€½«»");
}

TEST(UnicodeCtype, BytesThatStartNoCharacterAreCopied) {
	EXPECT_EQ(upper("a\xC3" "b"), "A\xC3" "B");
	EXPECT_EQ(upper("\xFF\xE9z"), "\xFF\xE9Z");
	EXPECT_EQ(lower("\xED\xA0\x80" "A"), "\xED\xA0\x80" "a") << "a surrogate half";
	EXPECT_EQ(caps("\xC3" "ab"), "\xC3" "Ab") << "and for (C) is no alnum";
}

TEST(UnicodeCtype, CapitalizeStartsAWordAfterAnythingNotAlnum) {
	EXPECT_EQ(caps("je suis le ténébreux, l'inconsolé"), "Je Suis Le Ténébreux, L'Inconsolé");
	EXPECT_EQ(caps("l'état c'est moi"), "L'État C'Est Moi");
	EXPECT_EQ(caps("ølaf«ødd»éa"), "Ølaf«Ødd»Éa") << "« is punct, so a word starts after it";
	EXPECT_EQ(caps("漢x éA"), "漢x Éa") << "漢 is alnum: x is inside its word";
	EXPECT_EQ(caps("٣ab"), "٣ab") << "an Nd digit is alnum";
	EXPECT_EQ(caps("ΩΜΈΓΑ ΣΑΣ"), "Ωμέγα Σασ");
}

TEST(UnicodeCtype, ClassNames) {
	posix_class k{};
	EXPECT_TRUE(posix_class_named("alpha", k));
	EXPECT_EQ(k, posix_class::alpha);
	EXPECT_TRUE(posix_class_named("cntrl", k));
	EXPECT_EQ(k, posix_class::cntrl);
	EXPECT_FALSE(posix_class_named("ALPHA", k));
	EXPECT_FALSE(posix_class_named("word", k));
	EXPECT_FALSE(posix_class_named("", k));
}

TEST(UnicodeCtype, AsciiClassesAreThePosixLocales) {
	for (char32_t c = 0; c < 0x80; ++c) {
		const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
		const bool digit = c >= '0' && c <= '9';
		EXPECT_EQ(in_class(posix_class::alpha, c), alpha);
		EXPECT_EQ(in_class(posix_class::alnum, c), alpha || digit);
		EXPECT_EQ(in_class(posix_class::punct, c), c > 0x20 && c < 0x7F && !alpha && !digit);
		EXPECT_EQ(in_class(posix_class::cntrl, c), c < 0x20 || c == 0x7F);
	}
}

TEST(UnicodeCtype, AlphaIsTheLettersAndGraphIsPrintWithoutSpace) {
	for (char32_t cp = 0x80; cp < 0x110000; ++cp) {
		const category g = category_of(cp);
		const bool letter = g == category::lu || g == category::ll || g == category::lt ||
		                    g == category::lm || g == category::lo;
		ASSERT_EQ(in_class(posix_class::alpha, cp), letter) << std::hex << static_cast<unsigned>(cp);
		if (in_class(posix_class::upper, cp) || in_class(posix_class::lower, cp))
			ASSERT_TRUE(in_class(posix_class::graph, cp));
		// graph is print without the spaces.
		ASSERT_EQ(in_class(posix_class::graph, cp),
		          in_class(posix_class::print, cp) && !in_class(posix_class::space, cp))
		    << std::hex << static_cast<unsigned>(cp);
	}
}
