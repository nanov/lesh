#include "runtime/zpattern.h"

#include "runtime/pattern.h"
#include "cpu_clock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using namespace lesh::runtime;

// zsh's extended patterns (zpattern.h). The tables are zsh's own
// Misc/globtests and Misc/globtests.ksh, as D02glob.ztst quotes their output:
// every line is a [[ subject = pattern ]] zsh answers.

namespace {

struct globtest {
	bool matches;
	const char* subject;
	const char* pattern;
	bool approximate;
};

const globtest kGlobtests[] = {
	{true, "foo~", "foo~", false},
	{true, "foo~", "(foo~)", false},
	{true, "foo~", "(foo~|)", false},
	{true, "foo.c", "*.c~boo*", false},
	{false, "foo.c", "*.c~boo*~foo*", false},
	{true, "fofo", "(fo#)#", false},
	{true, "ffo", "(fo#)#", false},
	{true, "foooofo", "(fo#)#", false},
	{true, "foooofof", "(fo#)#", false},
	{true, "fooofoofofooo", "(fo#)#", false},
	{false, "foooofof", "(fo##)#", false},
	{false, "xfoooofof", "(fo#)#", false},
	{false, "foooofofx", "(fo#)#", false},
	{true, "ofxoofxo", "((ofo#x)#o)#", false},
	{false, "ofooofoofofooo", "(fo#)#", false},
	{true, "foooxfooxfoxfooox", "(fo#x)#", false},
	{false, "foooxfooxofoxfooox", "(fo#x)#", false},
	{true, "foooxfooxfxfooox", "(fo#x)#", false},
	{true, "ofxoofxo", "((ofo#x)#o)#", false},
	{true, "ofoooxoofxo", "((ofo#x)#o)#", false},
	{true, "ofoooxoofxoofoooxoofxo", "((ofo#x)#o)#", false},
	{true, "ofoooxoofxoofoooxoofxoo", "((ofo#x)#o)#", false},
	{false, "ofoooxoofxoofoooxoofxofo", "((ofo#x)#o)#", false},
	{true, "ofoooxoofxoofoooxoofxooofxofxo", "((ofo#x)#o)#", false},
	{true, "aac", "((a))#a(c)", false},
	{true, "ac", "((a))#a(c)", false},
	{false, "c", "((a))#a(c)", false},
	{true, "aaac", "((a))#a(c)", false},
	{false, "baaac", "((a))#a(c)", false},
	{true, "abcd", "?(a|b)c#d", false},
	{true, "abcd", "(ab|ab#)c#d", false},
	{true, "acd", "(ab|ab#)c#d", false},
	{true, "abbcd", "(ab|ab#)c#d", false},
	{true, "effgz", "(bc##d|ef#g?|(h|)i(j|k))", false},
	{true, "efgz", "(bc##d|ef#g?|(h|)i(j|k))", false},
	{true, "egz", "(bc##d|ef#g?|(h|)i(j|k))", false},
	{true, "egzefffgzbcdij", "(bc##d|ef#g?|(h|)i(j|k))#", false},
	{false, "egz", "(bc##d|ef##g?|(h|)i(j|k))", false},
	{true, "ofoofo", "(ofo##)#", false},
	{true, "oxfoxoxfox", "(oxf(ox)##)#", false},
	{false, "oxfoxfox", "(oxf(ox)##)#", false},
	{true, "ofoofo", "(ofo##|f)#", false},
	{true, "foofoofo", "(foo|f|fo)(f|ofo##)#", false},
	{true, "oofooofo", "(of|oofo##)#", false},
	{true, "fffooofoooooffoofffooofff", "(f#o#)#", false},
	{false, "fffooofoooooffoofffooofffx", "(f#o#)#", false},
	{true, "fofoofoofofoo", "(fo|foo)#", false},
	{true, "foo", "((^x))", false},
	{true, "foo", "((^x)*)", false},
	{false, "foo", "((^foo))", false},
	{true, "foo", "((^foo)*)", false},
	{true, "foobar", "((^foo))", false},
	{true, "foobar", "((^foo)*)", false},
	{false, "foot", "z*~*x", false},
	{true, "zoot", "z*~*x", false},
	{false, "foox", "z*~*x", false},
	{false, "zoox", "z*~*x", false},
	{true, "moo.cow", "(*~*.*).(*~*.*)", false},
	{false, "mad.moo.cow", "(*~*.*).(*~*.*)", false},
	{true, "moo.cow", "(^*.*).(^*.*)", false},
	{false, "sane.moo.cow", "(^*.*).(^*.*)", false},
	{false, "mucca.pazza", "mu(^c#)?.pa(^z#)?", false},
	{false, "_foo~", "_(|*[^~])", false},
	{true, "fff", "((^f))", false},
	{true, "fff", "((^f)#)", false},
	{true, "fff", "((^f)##)", false},
	{true, "ooo", "((^f))", false},
	{true, "ooo", "((^f)#)", false},
	{true, "ooo", "((^f)##)", false},
	{true, "foo", "((^f))", false},
	{true, "foo", "((^f)#)", false},
	{true, "foo", "((^f)##)", false},
	{false, "f", "((^f))", false},
	{false, "f", "((^f)#)", false},
	{false, "f", "((^f)##)", false},
	{true, "foot", "(^z*|*x)", false},
	{false, "zoot", "(^z*|*x)", false},
	{true, "foox", "(^z*|*x)", false},
	{true, "zoox", "(^z*|*x)", false},
	{true, "foo", "(^foo)#", false},
	{false, "foob", "(^foo)b*", false},
	{true, "foobb", "(^foo)b*", false},
	{false, "foob", "(*~foo)b*", false},
	{true, "foobb", "(*~foo)b*", false},
	{false, "zsh", "^z*", false},
	{true, "a%1X", "[[:alpha:][:punct:]]#[[:digit:]][^[:lower:]]", false},
	{false, "a%1", "[[:alpha:][:punct:]]#[[:digit:]][^[:lower:]]", false},
	{true, "[:", "[[:]#", false},
	{true, ":]", "[]:]#", false},
	{true, ":]", "[:]]#", false},
	{true, "[", "[[]", false},
	{true, "]", "[]]", false},
	{true, "[]", "[^]]]", false},
	{true, "fooxx", "(#i)FOOXX", false},
	{false, "fooxx", "(#l)FOOXX", false},
	{true, "FOOXX", "(#l)fooxx", false},
	{false, "fooxx", "(#i)FOO(#I)X(#i)X", false},
	{true, "fooXx", "(#i)FOO(#I)X(#i)X", false},
	{true, "fooxx", "((#i)FOOX)x", false},
	{false, "fooxx", "((#i)FOOX)X", false},
	{false, "BAR", "(bar|(#i)foo)", false},
	{true, "FOO", "(bar|(#i)foo)", false},
	{true, "Modules", "(#i)*m*", false},
	{true, "fooGRUD", "(#i)(bar|(#I)foo|(#i)rod)grud", false},
	{false, "FOOGRUD", "(#i)(bar|(#I)foo|(#i)rod)grud", false},
	{true, "readme", "(#i)readme~README|readme", false},
	{true, "readme", "(#i)readme~README|readme~README", false},
	{true, "633", "<1-1000>33", false},
	{true, "633", "<-1000>33", false},
	{true, "633", "<1->33", false},
	{true, "633", "<->33", false},
	{true, "12345678901234567890123456789012345678901234567890123456789012345678901234567890foo", "<42->foo", false},
	{true, "READ.ME", "(#ia1)readme", true},
	{false, "READ..ME", "(#ia1)readme", true},
	{true, "README", "(#ia1)readm", true},
	{true, "READM", "(#ia1)readme", true},
	{true, "README", "(#ia1)eadme", true},
	{true, "EADME", "(#ia1)readme", true},
	{true, "READEM", "(#ia1)readme", true},
	{false, "ADME", "(#ia1)readme", true},
	{false, "README", "(#ia1)read", true},
	{true, "bob", "(#a1)[b][b]", true},
	{false, "bob", "(#a1)[b][b]a", true},
	{true, "bob", "(#a1)[b]o[b]a", true},
	{false, "bob", "(#a1)[c]o[b]", true},
	{true, "abcd", "(#a2)XbcX", true},
	{true, "abcd", "(#a2)ad", true},
	{true, "ad", "(#a2)abcd", true},
	{true, "abcd", "(#a2)bd", true},
	{true, "bd", "(#a2)abcd", true},
	{true, "badc", "(#a2)abcd", true},
	{true, "adbc", "(#a2)abcd", true},
	{false, "dcba", "(#a2)abcd", true},
	{true, "dcba", "(#a3)abcd", true},
	{true, "aabaXaaabY", "(#a1)(a#b)#Y", true},
	{true, "aabaXaaabY", "(#a1)(a#b)(a#b)Y", true},
	{true, "aaXaaaaabY", "(#a1)(a#b)(a#b)Y", true},
	{true, "aaaXaaabY", "(#a1)(a##b)##Y", true},
	{true, "aaaXbaabY", "(#a1)(a##b)##Y", true},
	{false, "read.me", "(#ia1)README~READ.ME", true},
	{true, "read.me", "(#ia1)README~READ_ME", true},
	{false, "read.me", "(#ia1)README~(#a1)READ_ME", true},
	{true, "test", "*((#s)|/)test((#e)|/)*", false},
	{true, "test/path", "*((#s)|/)test((#e)|/)*", false},
	{true, "path/test", "*((#s)|/)test((#e)|/)*", false},
	{true, "path/test/ohyes", "*((#s)|/)test((#e)|/)*", false},
	{false, "atest", "*((#s)|/)test((#e)|/)*", false},
	{false, "testy", "*((#s)|/)test((#e)|/)*", false},
	{false, "testy/path", "*((#s)|/)test((#e)|/)*", false},
	{false, "path/atest", "*((#s)|/)test((#e)|/)*", false},
	{false, "atest/path", "*((#s)|/)test((#e)|/)*", false},
	{false, "path/testy", "*((#s)|/)test((#e)|/)*", false},
	{false, "path/testy/ohyes", "*((#s)|/)test((#e)|/)*", false},
	{false, "path/atest/ohyes", "*((#s)|/)test((#e)|/)*", false},
	{true, "XabcdabcY", "X(ab|c|d)(#c5)Y", false},
	{true, "XabcdabcY", "X(ab|c|d)(#c1,5)Y", false},
	{true, "XabcdabcY", "X(ab|c|d)(#c5,8)Y", false},
	{true, "XabcdabcY", "X(ab|c|d)(#c4,)Y", false},
	{false, "XabcdabcY", "X(ab|c|d)(#c6,)Y", false},
	{false, "XabcdabcY", "X(ab|c|d)(#c1,4)Y", false},
	{true, "ZX", "Z(|)(#c1)X", false},
	{true, "froofroo", "(fro(#c2))(#c2)", false},
	{false, "froofroofroo", "(fro(#c2))(#c2)", false},
	{false, "froofro", "(fro(#c2))(#c2)", false},
	{true, "ax", "?(#c1,2)x", false},
	{true, "ax", "?(#c1,)x", false},
	{true, "ax", "?(#c0,1)x", false},
	{false, "ax", "?(#c0,0)x", false},
	{false, "ax", "?(#c2,)x", false},
	{true, "aa", "a(#c1,2)a", false},
	{true, "aa", "a(#c1,)a", false},
	{true, "aa", "a(#c0,1)a", false},
	{false, "aa", "a(#c0,0)a", false},
	{false, "aa", "a(#c2,)a", false},
	{true, "test.zsh", "*.?(#c1)sh", false},
	{true, "test.bash", "*.?(#c2)sh", false},
	{true, "test.bash", "*.?(#c1,2)sh", false},
	{true, "test.bash", "*.?(#c1,)sh", false},
	{true, "test.zsh", "*.?(#c1,)sh", false},
};
const globtest kGlobtestsKsh[] = {
	{true, "fofo", "*(f*(o))", false},
	{true, "ffo", "*(f*(o))", false},
	{true, "foooofo", "*(f*(o))", false},
	{true, "foooofof", "*(f*(o))", false},
	{true, "fooofoofofooo", "*(f*(o))", false},
	{false, "foooofof", "*(f+(o))", false},
	{false, "xfoooofof", "*(f*(o))", false},
	{false, "foooofofx", "*(f*(o))", false},
	{true, "ofxoofxo", "*(*(of*(o)x)o)", false},
	{false, "ofooofoofofooo", "*(f*(o))", false},
	{true, "foooxfooxfoxfooox", "*(f*(o)x)", false},
	{false, "foooxfooxofoxfooox", "*(f*(o)x)", false},
	{true, "foooxfooxfxfooox", "*(f*(o)x)", false},
	{true, "ofxoofxo", "*(*(of*(o)x)o)", false},
	{true, "ofoooxoofxo", "*(*(of*(o)x)o)", false},
	{true, "ofoooxoofxoofoooxoofxo", "*(*(of*(o)x)o)", false},
	{true, "ofoooxoofxoofoooxoofxoo", "*(*(of*(o)x)o)", false},
	{false, "ofoooxoofxoofoooxoofxofo", "*(*(of*(o)x)o)", false},
	{true, "ofoooxoofxoofoooxoofxooofxofxo", "*(*(of*(o)x)o)", false},
	{true, "aac", "*(@(a))a@(c)", false},
	{true, "ac", "*(@(a))a@(c)", false},
	{false, "c", "*(@(a))a@(c)", false},
	{true, "aaac", "*(@(a))a@(c)", false},
	{false, "baaac", "*(@(a))a@(c)", false},
	{true, "abcd", "?@(a|b)*@(c)d", false},
	{true, "abcd", "@(ab|a*@(b))*(c)d", false},
	{true, "acd", "@(ab|a*(b))*(c)d", false},
	{true, "abbcd", "@(ab|a*(b))*(c)d", false},
	{true, "effgz", "@(b+(c)d|e*(f)g?|?(h)i@(j|k))", false},
	{true, "efgz", "@(b+(c)d|e*(f)g?|?(h)i@(j|k))", false},
	{true, "egz", "@(b+(c)d|e*(f)g?|?(h)i@(j|k))", false},
	{true, "egzefffgzbcdij", "*(b+(c)d|e*(f)g?|?(h)i@(j|k))", false},
	{false, "egz", "@(b+(c)d|e+(f)g?|?(h)i@(j|k))", false},
	{true, "ofoofo", "*(of+(o))", false},
	{true, "oxfoxoxfox", "*(oxf+(ox))", false},
	{false, "oxfoxfox", "*(oxf+(ox))", false},
	{true, "ofoofo", "*(of+(o)|f)", false},
	{true, "foofoofo", "@(foo|f|fo)*(f|of+(o))", false},
	{true, "oofooofo", "*(of|oof+(o))", false},
	{true, "fffooofoooooffoofffooofff", "*(*(f)*(o))", false},
	{false, "fffooofoooooffoofffooofffx", "*(*(f)*(o))", false},
	{true, "fofoofoofofoo", "*(fo|foo)", false},
	{true, "foo", "!(x)", false},
	{true, "foo", "!(x)*", false},
	{false, "foo", "!(foo)", false},
	{true, "foo", "!(foo)*", false},
	{true, "foobar", "!(foo)", false},
	{true, "foobar", "!(foo)*", false},
	{true, "moo.cow", "!(*.*).!(*.*)", false},
	{false, "mad.moo.cow", "!(*.*).!(*.*)", false},
	{false, "mucca.pazza", "mu!(*(c))?.pa!(*(z))?", false},
	{false, "_foo~", "_?(*[^~])", false},
	{true, "fff", "!(f)", false},
	{true, "fff", "*(!(f))", false},
	{true, "fff", "+(!(f))", false},
	{true, "ooo", "!(f)", false},
	{true, "ooo", "*(!(f))", false},
	{true, "ooo", "+(!(f))", false},
	{true, "foo", "!(f)", false},
	{true, "foo", "*(!(f))", false},
	{true, "foo", "+(!(f))", false},
	{false, "f", "!(f)", false},
	{false, "f", "*(!(f))", false},
	{false, "f", "+(!(f))", false},
	{true, "foot", "@(!(z*)|*x)", false},
	{false, "zoot", "@(!(z*)|*x)", false},
	{true, "foox", "@(!(z*)|*x)", false},
	{true, "zoox", "@(!(z*)|*x)", false},
	{true, "foo", "*(!(foo))", false},
	{false, "foob", "!(foo)b*", false},
	{true, "foobb", "!(foo)b*", false},
	{true, "fooxx", "(#i)FOOXX", false},
	{false, "fooxx", "(#l)FOOXX", false},
	{true, "FOOXX", "(#l)fooxx", false},
	{false, "fooxx", "(#i)FOO@(#I)X@(#i)X", false},
	{true, "fooXx", "(#i)FOO@(#I)X@(#i)X", false},
	{true, "fooxx", "@((#i)FOOX)x", false},
	{false, "fooxx", "@((#i)FOOX)X", false},
	{false, "BAR", "@(bar|(#i)foo)", false},
	{true, "FOO", "@(bar|(#i)foo)", false},
	{true, "Modules", "(#i)*m*", false},
};

constexpr uint8_t kExtended = pattern_extended | pattern_numeric;

bool zmatch(std::string_view pattern, std::string_view text, uint8_t dialect = kExtended) {
	return extended_match(pattern, dialect, text, false, nullptr);
}

} // namespace

TEST(ZPattern, ZshGlobtests) {
	for (const globtest& t : kGlobtests) {
		EXPECT_EQ(zmatch(t.pattern, t.subject), t.matches) << t.subject << " = " << t.pattern;
	}
}

// `(#aN)` (#347): where a match ends, and the errors of a path's components.
TEST(ZPattern, ApproximateEnds) {
	const auto ends = [](std::string_view pattern, std::string_view text, bool shortest) {
		extended_pattern p;
		EXPECT_TRUE(p.compile(pattern, kExtended));
		return p.match_end(text, 0, text.size(), shortest);
	};
	EXPECT_EQ(ends("(#a1)abc", "abdabc", false), 3u);
	EXPECT_EQ(ends("(#a1)abc", "abcabd", true), 2u);
	EXPECT_EQ(ends("(#a2)abc", "abcabd", true), 1u);
	EXPECT_EQ(ends("(#a1)abc", "xxxx", false), extended_pattern::no_end);
	EXPECT_EQ(ends("(#a1)abc", "", true), extended_pattern::no_end);
}

TEST(ZPattern, ApproximateErrorsAddUp) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("(#a2)abc", kExtended));
	uint32_t errors = 0;
	EXPECT_TRUE(p.counts_errors("abc", errors));
	EXPECT_EQ(errors, 0u);
	EXPECT_TRUE(p.counts_errors("abx", errors));
	EXPECT_EQ(errors, 1u);
	EXPECT_TRUE(p.counts_errors("acb", errors));
	EXPECT_EQ(errors, 2u);
	EXPECT_FALSE(p.counts_errors("ab", errors));
	EXPECT_TRUE(p.counts_errors("abc", errors));
}

TEST(ZPattern, ApproximateBounds) {
	extended_pattern p;
	EXPECT_FALSE(p.compile("(#a)x", kExtended));
	EXPECT_FALSE(p.compile("(#a255)x", kExtended));
	ASSERT_TRUE(p.compile("(#a254)(x|y)#abc~(#a1)q", kExtended));
	EXPECT_TRUE(p.match("nothing like it"));
	// Characters of more than one byte, swapped and missing.
	ASSERT_TRUE(p.compile("(#a1)gr\xc3\xb6\xc3\x9f" "e", kExtended));
	EXPECT_TRUE(p.match("gr\xc3\x9f\xc3\xb6" "e"));
	EXPECT_TRUE(p.match("gr\xc3\x9f" "e"));
	EXPECT_FALSE(p.match("gre"));
}

TEST(ZPattern, ZshGlobtestsKsh) {
	for (const globtest& t : kGlobtestsKsh)
		EXPECT_EQ(zmatch(t.pattern, t.subject, kExtended | pattern_ksh), t.matches)
			<< t.subject << " = " << t.pattern;
}

TEST(ZPattern, OnlyExtendedSyntaxNeedsTheEngine) {
	EXPECT_FALSE(needs_extended("*.c", 0));
	EXPECT_FALSE(needs_extended("a#", 0));
	EXPECT_TRUE(needs_extended("a#", pattern_extended));
	EXPECT_FALSE(needs_extended("*.c", pattern_extended));
	EXPECT_FALSE(needs_extended("[^a]*", pattern_extended));
	EXPECT_FALSE(needs_extended("a\\#", pattern_extended));
	EXPECT_TRUE(needs_extended("^foo", pattern_extended));
	EXPECT_TRUE(needs_extended("*~*.o", pattern_extended));
	EXPECT_TRUE(needs_extended("(#i)x", pattern_extended));
	EXPECT_FALSE(needs_extended("@(a|b)", pattern_extended));
	EXPECT_TRUE(needs_extended("@(a|b)", pattern_ksh));
}

TEST(ZPattern, NegationTakesTheRestOfTheBranch) {
	EXPECT_TRUE(zmatch("a^b*", "axc"));
	EXPECT_FALSE(zmatch("a^b*", "abc"));
	EXPECT_FALSE(zmatch("a^bc", "abc"));
	EXPECT_TRUE(zmatch("^", "a"));
}

TEST(ZPattern, BadPatterns) {
	extended_pattern p;
	EXPECT_FALSE(p.compile("(#c0)foo", kExtended));
	EXPECT_FALSE(p.compile("#a", kExtended));
	EXPECT_FALSE(p.compile("x###", kExtended));
	EXPECT_FALSE(p.compile("*#", kExtended));
	EXPECT_FALSE(p.compile("(#z)x", kExtended));
	EXPECT_TRUE(p.compile("x##", kExtended));
	EXPECT_TRUE(p.compile("#a", 0));  // a literal without extendedglob
}

TEST(ZPattern, EscapedOperatorsAreLiteral) {
	EXPECT_TRUE(zmatch("a\\#", "a#"));
	EXPECT_TRUE(zmatch("\\^a", "^a"));
	EXPECT_TRUE(zmatch("a\\~b", "a~b"));
	EXPECT_TRUE(zmatch("a\\(b", "a(b"));
	EXPECT_TRUE(zmatch("foo~", "foo~"));
}

TEST(ZPattern, Backreferences) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("(#b)(*)left(?)", kExtended));
	pattern_captures caps;
	ASSERT_TRUE(p.match("aleftkept", 0, 6, false, &caps));
	EXPECT_TRUE(caps.backrefs);
	ASSERT_EQ(caps.count, 2u);
	EXPECT_EQ(caps.begin[0], 0u);
	EXPECT_EQ(caps.end[0], 1u);
	EXPECT_EQ(caps.begin[1], 5u);
	EXPECT_EQ(caps.end[1], 6u);
}

TEST(ZPattern, WholeMatchFlag) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("(#m)[ac]", kExtended));
	EXPECT_TRUE(p.wants_captures());
	pattern_captures caps;
	ASSERT_TRUE(p.match("xa", 1, 2, false, &caps));
	EXPECT_TRUE(caps.whole);
	EXPECT_EQ(caps.match_begin, 1u);
	EXPECT_EQ(caps.match_end, 2u);
}

TEST(ZPattern, TheEndIsTheShortestOrTheFirstFound) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("(*_)(#c2)", kExtended));
	EXPECT_EQ(p.match_end("1_2_3_4_", 0, 8, true), 4u);
	EXPECT_EQ(p.match_end("1_2_3_4_", 0, 8, false), 8u);
	ASSERT_TRUE(p.compile("s#", kExtended));
	EXPECT_EQ(p.match_end("pws", 3, 3, true), 3u);
	// zsh takes the first alternative that matches, bash the longest (#347).
	ASSERT_TRUE(p.compile("(a|ab)", pattern_groups));
	EXPECT_EQ(p.match_end("xab", 1, 3, false), 2u);
	EXPECT_EQ(p.match_end("xab", 0, 3, false), extended_pattern::no_end);
	ASSERT_TRUE(p.compile("(ab|a)", pattern_groups));
	EXPECT_EQ(p.match_end("xab", 1, 3, false), 3u);
	EXPECT_EQ(p.match_end("xab", 1, 3, true), 2u);
	ASSERT_TRUE(p.compile("@(a|ab)", pattern_ksh | pattern_bash));
	EXPECT_EQ(p.match_end("xab", 1, 3, false), 3u);
}

TEST(ZPattern, PeriodIsSpecialForWildcardsOnly) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("^foo", kExtended));
	EXPECT_FALSE(p.match(".bar", 0, 4, true, nullptr));
	EXPECT_TRUE(p.match("bar", 0, 3, true, nullptr));
	ASSERT_TRUE(p.compile(".(#i)B*", kExtended));
	EXPECT_TRUE(p.match(".bar", 0, 4, true, nullptr));
}

TEST(ZPattern, CharactersNotBytes) {
	EXPECT_TRUE(zmatch("?#", "\xc3\xa9t\xc3\xa9"));
	EXPECT_TRUE(zmatch("(?)(#c3)", "\xc3\xa9t\xc3\xa9"));
	EXPECT_FALSE(zmatch("(?)(#c4)", "\xc3\xa9t\xc3\xa9"));
}

// (#i) and (#l) fold by Unicode's simple case mapping (#397), as zsh's
// towlower does, and a class answers by General_Category.
TEST(ZPattern, CaseFoldingAndClassesBeyondAscii) {
	EXPECT_TRUE(zmatch("(#i)\xc3\xa9t\xc3\xa9", "\xc3\x89T\xc3\x89"));     // é vs É
	EXPECT_TRUE(zmatch("(#i)\xd0\x96", "\xd0\xb6"));                        // Ж vs ж
	EXPECT_TRUE(zmatch("(#i)\xe1\xba\x9e", "\xc3\x9f"));                    // ẞ vs ß
	EXPECT_TRUE(zmatch("(#i)i", "\xc4\xb0")) << "İ lowercases to i";
	EXPECT_TRUE(zmatch("(#i)k", "\xe2\x84\xaa")) << "the Kelvin sign lowercases to k";
	EXPECT_FALSE(zmatch("(#i)\xcf\x82", "\xce\xa3")) << "Σ lowercases to σ, not ς";
	EXPECT_TRUE(zmatch("(#l)\xd0\xb6", "\xd0\x96")) << "(#l): a lowercase pattern takes both";
	EXPECT_FALSE(zmatch("(#l)\xd0\x96", "\xd0\xb6")) << "(#l): an uppercase one only itself";
	EXPECT_FALSE(zmatch("\xd0\xb6", "\xd0\x96"));
	EXPECT_TRUE(zmatch("[[:upper:]][[:lower:]]##", "\xe1\xbc\x98\xce\xbd\xce\xbd"));  // Ἐνν
	EXPECT_FALSE(zmatch("[[:alpha:]]##", "\xe6\xbc\xa2\xe2\x82\xac"));      // 漢€
	EXPECT_TRUE(zmatch("(#i)a\xc3", "A\xc3")) << "a byte that starts no character folds to itself";
}

// No backtracking blowup: the visited set makes every one of these polynomial,
// where a plain backtracker takes exponential time on the failing subject.
TEST(ZPattern, PathologicalPatternsStayFast) {
	const std::string subject = std::string(40, 'a') + "b";
	const auto start = lesh::testing::thread_cpu_clock::now();
	EXPECT_FALSE(zmatch("(a#)#c", subject));
	EXPECT_FALSE(zmatch("((a|aa)#)#c", subject));
	EXPECT_FALSE(zmatch("(^b)#c", subject));
	EXPECT_FALSE(zmatch("(*~*b*)#c", subject));
	EXPECT_FALSE(zmatch("*a*a*a*a*a*a*a*a*c", subject));
	const auto elapsed = lesh::testing::thread_cpu_clock::now() - start;
	EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 2000);
}

// --- the search in one pass (#503) -------------------------------------------

namespace {

using taking = extended_pattern::taking;

// What search answers, asked start by start of the walk.
extended_pattern::span start_by_start(const extended_pattern& p, std::string_view text, size_t from,
                                      size_t last, taking what) {
	extended_pattern::span out;
	size_t length = 1;
	for (size_t at = from; at <= last; at += length) {
		size_t end = extended_pattern::no_end;
		if (what == taking::to_end || what == taking::to_end_last)
			end = p.match(text, at, text.size(), false, nullptr) ? text.size() : end;
		else if (what == taking::found_first || what == taking::shortest)
			end = p.match_end(text, at, text.size(), what == taking::shortest);
		else
			for (size_t e = at, step = 1;; e += step) {
				if (p.match(text, at, e, false, nullptr))
					end = e;
				if (e == text.size())
					break;
				std::ignore = pattern_detail::read_char(text, e, step);
			}
		if (end != extended_pattern::no_end) {
			out = {at, end};
			if (what != taking::to_end_last && what != taking::last_start)
				return out;
		}
		if (at == text.size())
			break;
		std::ignore = pattern_detail::read_char(text, at, length);
	}
	return out;
}

} // namespace

TEST(ZPattern, OnePassFindsWhatEachStartAskedAloneDoes) {
	uint32_t seed = 503;
	const auto pick = [&](uint32_t n) {
		seed = seed * 1664525u + 1013904223u;
		return (seed >> 16) % n;
	};
	const char* const pieces[] = {"a", "b", "1", "2", "\xc3\xa9", "\\\xff", "?", "*", "[ab]", "[^a1]", "[[:alpha:]]",
	                              "(", "(", "(", ")", ")", ")", "|", "|", "#", "##", "(#c1,2)", "<1-20>", "<->",
	                              "<5->", "<0-1>", "(#s)", "(#e)", "(#i)", "(#l)A", "B"};
	const char* const characters[] = {"a", "b", "A", "1", "2", "0", "\xc3\xa9", "\xc3", "\xa9", "\xff"};
	constexpr taking all[] = {taking::found_first, taking::longest, taking::shortest,
	                          taking::to_end, taking::to_end_last, taking::last_start};
	int matched = 0;
	for (int round = 0; round < 6000; ++round) {
		std::string pattern;
		for (uint32_t k = pick(9) + 1; k > 0; --k)
			pattern += pieces[pick(std::size(pieces))];
		extended_pattern p;
		if (!p.compile(pattern, pattern_extended | pattern_numeric) || !p.searches())
			continue;
		std::string text;
		const uint32_t kinds = pick(std::size(characters)) + 1;
		for (uint32_t k = pick(12); k > 0; --k)
			text += characters[pick(kinds)];
		for (const taking what : all) {
			const auto want = start_by_start(p, text, 0, text.size(), what);
			const auto got = p.search(text, 0, text.size(), what);
			ASSERT_EQ(got.begin, want.begin) << pattern << " in " << text << ", " << int(what);
			if (what != taking::last_start)
				ASSERT_EQ(got.end, want.end) << pattern << " in " << text << ", " << int(what);
			matched += want.begin != extended_pattern::no_end;
		}
		// Match after match, as a substitution asks: the search remembers what led
		// nowhere behind the one before.
		std::string long_text;
		for (uint32_t k = 20 + pick(20); k > 0; --k)
			long_text += characters[pick(kinds)];
		for (const taking what : {taking::found_first, taking::longest, taking::shortest})
			for (size_t at = 0; at < long_text.size();) {
				const auto want = start_by_start(p, long_text, at, long_text.size(), what);
				const auto got = p.search(long_text, at, long_text.size(), what);
				ASSERT_EQ(got.begin, want.begin) << pattern << " in " << long_text << " from " << at << ", " << int(what);
				ASSERT_EQ(got.end, want.end) << pattern << " in " << long_text << " from " << at << ", " << int(what);
				if (want.begin == extended_pattern::no_end)
					break;
				at = want.end > want.begin ? want.end : want.end + 1;
				while (at < long_text.size() && (long_text[at] & 0xC0) == 0x80 && pattern_detail::ascii(long_text) == false)
					++at;
			}
	}
	EXPECT_GT(matched, 3000);
}

TEST(ZPattern, ANumberIsReadOnceForEveryValueItMayHave) {
	extended_pattern p;
	const auto found = [&](const char* pattern, std::string_view text, taking what) {
		EXPECT_TRUE(p.compile(pattern, pattern_extended | pattern_numeric));
		const auto s = p.search(text, 0, text.size(), what);
		return s.begin == extended_pattern::no_end ? std::string{"none"}
		                                           : std::string{text.substr(s.begin, s.end - s.begin)};
	};
	const std::string zeros(30, '0');
	EXPECT_EQ(found("<1-20>", "x" + zeros + "123", taking::found_first), zeros + "12");
	EXPECT_EQ(found("<1-20>", "x" + zeros + "123", taking::shortest), zeros + "1");
	EXPECT_EQ(found("<21-99>", "x1234", taking::found_first), "23");
	EXPECT_EQ(found("<5->y", "99999999999999999999999999999999y", taking::found_first),
	          "99999999999999999999999999999999y");
	EXPECT_EQ(found("<5-9223372036854775807>y", "99999999999999999999999999999999y", taking::found_first),
	          "999999999999999999y") << "eighteen digits are the most that stay below the bound";
	EXPECT_EQ(found("<1-3><7-9>", "3338", taking::found_first), "38");
}

// The steps of `${s//pattern/}` over a value, and the states held for it.
TEST(ZPattern, ASearchReadsAValueOnceWhateverItsLength) {
	for (const char* const pattern : {"(a|b)", "(a|ab)", "(#m)[ab]", "[a-c]##", "(#i)(Q|R)", "(#b)(x)(y)", "<1-20>",
	                                  "x(*q|)", "x([a-z]#q|)", "(x|y)(*(q|r)|)"})
		for (const size_t length : {size_t{1000}, size_t{10000}}) {
			std::string text;
			while (text.size() < length)
				text += "xyzab";
			constexpr uint8_t kDialect = pattern_extended | pattern_numeric | pattern_groups;
			const search_pattern search = prepare_search(pattern, nullptr, kDialect);
			const extended_pattern* const engine = extended_cached(pattern, kDialect);
			ASSERT_NE(engine, nullptr);
			const uint64_t before = engine->characters_read();
			for (size_t at = 0; at < text.size();) {
				const match_span m = find_longest(search, text, at, true);
				if (m.start == no_match)
					break;
				at = m.start + m.length;
			}
			const uint64_t read = engine->characters_read() - before;
			EXPECT_GE(read, length - 100) << pattern;
			EXPECT_LE(read, 6 * length) << pattern;
			// A trim that finds nothing.
			const uint64_t trimmed = engine->characters_read();
			std::ignore = match_affix_dialect(pattern, text, false, true, kDialect, nullptr);
			std::ignore = match_affix_dialect(pattern, text, false, false, kDialect, nullptr);
			EXPECT_LE(engine->characters_read() - trimmed, 2 * length + 2) << pattern;
		}
}

// What led nowhere in a part of a text may lead to a match in the whole of it,
// which begins at the same address.
TEST(ZPattern, WhatLedNowhereIsKnownOfThatTextAlone) {
	extended_pattern p;
	ASSERT_TRUE(p.compile("x(*y|)", pattern_extended));
	std::string text;
	while (text.size() < 200)
		text += "xab";
	const size_t part = text.size();
	text += "y";
	const std::string_view whole{text};
	const auto first = p.search(whole.substr(0, part), 0, part, taking::found_first);
	EXPECT_EQ(first.begin, 0u);
	EXPECT_EQ(first.end, 1u);
	const auto next = p.search(whole, first.end, whole.size(), taking::found_first);
	EXPECT_EQ(next.begin, 3u);
	EXPECT_EQ(next.end, whole.size());
	// And the other way round: a state dead in the whole is looked at anew in a part.
	const auto shorter = p.search(whole.substr(0, part), 1, part, taking::found_first);
	EXPECT_EQ(shorter.begin, 3u);
	EXPECT_EQ(shorter.end, 4u);
}
