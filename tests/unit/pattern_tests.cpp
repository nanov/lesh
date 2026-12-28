#include "runtime/pattern.h"

#include "runtime/glob.h"
#include "runtime/zpattern.h"

#include "substrate/grapheme.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

using namespace lesh::runtime;

// One matcher, three callers (#23): globbing, `case`, and ${x#pat}. These tests
// pin the shared behaviour so all three inherit it.

TEST(Pattern, LiteralTextMatchesItself) {
	EXPECT_TRUE(pattern_match("abc", "abc"));
	EXPECT_FALSE(pattern_match("abc", "abd"));
}

TEST(Pattern, MatchIsAnchoredAtBothEnds) {
	// Shell patterns are not regular expressions: `case abc in b)` does NOT match.
	EXPECT_FALSE(pattern_match("b", "abc"));
	EXPECT_FALSE(pattern_match("ab", "abc"));
	EXPECT_FALSE(pattern_match("bc", "abc"));
}

TEST(Pattern, StarMatchesAnythingIncludingEmpty) {
	EXPECT_TRUE(pattern_match("*", ""));
	EXPECT_TRUE(pattern_match("*", "anything"));
	EXPECT_TRUE(pattern_match("a*", "a"));
	EXPECT_TRUE(pattern_match("a*c", "abc"));
	EXPECT_TRUE(pattern_match("a*c", "abbbbc"));
	EXPECT_FALSE(pattern_match("a*c", "abd"));
}

TEST(Pattern, QuestionMatchesExactlyOne) {
	EXPECT_TRUE(pattern_match("a?c", "abc"));
	EXPECT_FALSE(pattern_match("a?c", "ac"));
	EXPECT_FALSE(pattern_match("a?c", "abbc"));
	EXPECT_FALSE(pattern_match("?", ""));
}

TEST(Pattern, BracketMatchesAnyMember) {
	EXPECT_TRUE(pattern_match("[abc]", "b"));
	EXPECT_FALSE(pattern_match("[abc]", "d"));
	EXPECT_TRUE(pattern_match("x[abc]z", "xbz"));
}

TEST(Pattern, BracketRanges) {
	EXPECT_TRUE(pattern_match("[a-z]", "m"));
	EXPECT_FALSE(pattern_match("[a-z]", "M"));
	EXPECT_TRUE(pattern_match("[0-9]", "5"));
	EXPECT_TRUE(pattern_match("[a-cx-z]", "y"));
}

TEST(Pattern, NegatedBracket) {
	EXPECT_TRUE(pattern_match("[!abc]", "d"));
	EXPECT_FALSE(pattern_match("[!abc]", "a"));
	EXPECT_TRUE(pattern_match("[^abc]", "d")) << "^ is accepted as well as !";
}

TEST(Pattern, UnterminatedBracketIsALiteralBracket) {
	// POSIX: a '[' that opens nothing is an ordinary character.
	EXPECT_TRUE(pattern_match("[abc", "[abc"));
}

TEST(Pattern, CharacterClasses) {
	// POSIX's twelve, in the C locale - the only locale lesh has.
	EXPECT_TRUE(pattern_match("[[:lower:]]", "a"));
	EXPECT_FALSE(pattern_match("[[:upper:]]", "a"));
	EXPECT_TRUE(pattern_match("[[:alpha:]]", "a"));
	EXPECT_FALSE(pattern_match("[[:digit:]]", "a"));
	EXPECT_TRUE(pattern_match("[[:alnum:]]", "a"));
	EXPECT_FALSE(pattern_match("[[:punct:]]", "a"));
	EXPECT_TRUE(pattern_match("[[:punct:]]", "!"));
	EXPECT_TRUE(pattern_match("[[:graph:]]", "a"));
	EXPECT_FALSE(pattern_match("[[:graph:]]", " "));
	EXPECT_TRUE(pattern_match("[[:print:]]", " "));
	EXPECT_FALSE(pattern_match("[[:cntrl:]]", "a"));
	EXPECT_TRUE(pattern_match("[[:cntrl:]]", "\t"));
	EXPECT_TRUE(pattern_match("[[:blank:]]", "\t"));
	EXPECT_FALSE(pattern_match("[[:blank:]]", "\n"));
	EXPECT_TRUE(pattern_match("[[:space:]]", "\n"));
	EXPECT_TRUE(pattern_match("[[:xdigit:]]", "f"));
	EXPECT_FALSE(pattern_match("[[:xdigit:]]", "g"));
}

TEST(Pattern, AClassIsOneMemberOfASetLikeAnyOther) {
	EXPECT_TRUE(pattern_match("[a[:digit:]]", "a"));
	EXPECT_TRUE(pattern_match("[a[:digit:]]", "7"));
	EXPECT_FALSE(pattern_match("[a[:digit:]]", "b"));
	EXPECT_TRUE(pattern_match("[![:digit:]]", "a")) << "and negation still applies";
	EXPECT_FALSE(pattern_match("[![:digit:]]", "7"));
}

TEST(Pattern, AnUnknownClassNameMatchesNothing) {
	// POSIX leaves it undefined; dash matches nothing, including the bytes the
	// construct is spelled with.
	EXPECT_FALSE(pattern_match("[[:nosuch:]]", "a"));
	EXPECT_FALSE(pattern_match("[[:nosuch:]]", "["));
	EXPECT_FALSE(pattern_match("[[:nosuch:]]", ":"));
}

TEST(Pattern, AnUnterminatedClassLeavesTheOpeningBracketOrdinary) {
	// POSIX leaves a `[:` that never closes undefined. The answer here is the one
	// POSIX already gives a '[' that opens nothing - it is an ordinary character -
	// rather than a second rule, and it agrees with dash on the two spellings
	// anyone could write: neither the class's own bytes nor the '[' matches.
	EXPECT_FALSE(pattern_match("[[:]", ":"));
	EXPECT_FALSE(pattern_match("[[:]", "["));
	EXPECT_FALSE(pattern_match("[[:x]", ":"));
	// The `[` having opened nothing, what follows is read again from there - and
	// `[:]` is a perfectly good bracket expression holding a colon.
	EXPECT_TRUE(pattern_match("[[:]", "[:"));
}

TEST(Pattern, CollatingSymbolsAndEquivalenceClasses) {
	// In the C locale each names exactly one character, which is what makes
	// `[[.0.]-[.2.]]` a range: both endpoints are single characters written the
	// long way.
	EXPECT_TRUE(pattern_match("[[.a.]]", "a"));
	EXPECT_FALSE(pattern_match("[[.a.]]", "b"));
	EXPECT_TRUE(pattern_match("[[=a=]]", "a"));
	EXPECT_TRUE(pattern_match("[[.0.]-[.2.]]", "1"));
	EXPECT_FALSE(pattern_match("[[.0.]-[.2.]]", "3"));
	EXPECT_TRUE(pattern_match("[[.a.]-[.c.]]", "b"));
	EXPECT_FALSE(pattern_match("[[.ab.]]", "a")) << "no multi-character symbol in C";
}

TEST(Pattern, ABackslashInsideABracketEscapesTheNextCharacter) {
	// POSIX leaves this to the locale, but the SHELL has already put the backslash
	// there on purpose: quoting a metacharacter is translated into `\` on its way
	// here, so `["*"]` must be the set holding an asterisk and not the set holding
	// a backslash as well. dash agrees on every line.
	EXPECT_TRUE(pattern_match("[\\*]", "*"));
	EXPECT_FALSE(pattern_match("[\\*]", "\\"));
	EXPECT_TRUE(pattern_match("[\\]]", "]")) << "and an escaped ']' does not close it";
	EXPECT_TRUE(pattern_match("[a\\-c]", "-")) << "an escaped '-' is not a range";
	EXPECT_FALSE(pattern_match("[a\\-c]", "b"));
}

TEST(Pattern, ADashBeforeTheClosingBracketIsAnOrdinaryCharacter) {
	EXPECT_TRUE(pattern_match("[a-]", "-"));
	EXPECT_TRUE(pattern_match("[a-]", "a"));
	EXPECT_FALSE(pattern_match("[a-]", "b"));
}

TEST(Pattern, ARightBracketFirstIsAMemberRatherThanTheTerminator) {
	EXPECT_TRUE(pattern_match("[]a]", "]"));
	EXPECT_TRUE(pattern_match("[]a]", "a"));
	EXPECT_FALSE(pattern_match("[!]a]", "]"));
	EXPECT_TRUE(pattern_match("[!]a]", "b"));
}

TEST(Pattern, BackslashEscapesAMetacharacter) {
	EXPECT_TRUE(pattern_match("a\\*b", "a*b"));
	EXPECT_FALSE(pattern_match("a\\*b", "axxb"));
}

TEST(Pattern, MultipleStarsDoNotExplode) {
	// Recursion on '*' is O(2^n) on this input and can blow the stack. The matcher
	// backtracks iteratively instead, so this must return promptly.
	EXPECT_FALSE(pattern_match("*a*a*a*a*a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
	EXPECT_TRUE(pattern_match("*a*a*a*b", "aaaaaaaaaaaaaaab"));
}

TEST(Pattern, LeadingPeriodMustBeMatchedExplicitly) {
	// The rule for filenames: `*` does not match `.hidden`.
	EXPECT_FALSE(pattern_match("*", ".hidden", /*period_is_special=*/true));
	EXPECT_TRUE(pattern_match(".*", ".hidden", true));
	EXPECT_TRUE(pattern_match("*", "visible", true));
	// ...and it does NOT apply to `case` or parameter trimming.
	EXPECT_TRUE(pattern_match("*", ".hidden", /*period_is_special=*/false));
}

TEST(Pattern, MetacharacterDetectionSkipsEscaped) {
	EXPECT_TRUE(has_pattern_characters("a*b"));
	EXPECT_TRUE(has_pattern_characters("a?b"));
	EXPECT_TRUE(has_pattern_characters("a[bc]d"));
	EXPECT_FALSE(has_pattern_characters("plain"));
	EXPECT_FALSE(has_pattern_characters("a\\*b")) << "an escaped star is literal";
	// It is asked of a SEGMENT, so it stays generous about `[`: a bracket
	// expression can open in one segment and close in another. is_pattern below is
	// the strict one, and the two differ on exactly this input.
	EXPECT_TRUE(has_pattern_characters("[a")) << "a segment that may yet open one";
}

// --- the bracket rule at the glob gate (#204) --------------------------------
//
// POSIX 2.13.1: a '[' with no matching ']' later in the same word is an ordinary
// character. The MATCHER has always known that - `pattern_match("[abc", "[abc")`
// above is the same rule - but the gate that decides whether to walk the
// filesystem at all did not, so `[ $i -lt 1 ]` opened the current directory twice
// per loop iteration to match two words that could only ever match themselves.

TEST(Pattern, AnUnterminatedBracketIsNotAPattern) {
	EXPECT_FALSE(is_pattern("[")) << "nothing to close it";
	EXPECT_FALSE(is_pattern("[abc"));
	EXPECT_FALSE(is_pattern("a[b"));
	// A ']' first is a MEMBER rather than the terminator, so `[]` opens a bracket
	// expression whose first element is ']' and then runs out of word.
	EXPECT_FALSE(is_pattern("[]"));
	EXPECT_FALSE(is_pattern("[!"));
	EXPECT_FALSE(is_pattern("[a\\]")) << "an escaped ']' does not close it either";
}

TEST(Pattern, ARightBracketAloneIsNeverAPattern) {
	EXPECT_FALSE(is_pattern("]"));
	EXPECT_FALSE(is_pattern("a]b"));
	EXPECT_FALSE(is_pattern("]["));
}

TEST(Pattern, AWellFormedBracketIsStillAPattern) {
	EXPECT_TRUE(is_pattern("[a]"));
	EXPECT_TRUE(is_pattern("[!a]"));
	EXPECT_TRUE(is_pattern("[^a]"));
	EXPECT_TRUE(is_pattern("x[abc]z"));
	EXPECT_TRUE(is_pattern("[a-z]"));
	EXPECT_TRUE(is_pattern("[]a]")) << "a ']' first is a member, and the second closes";
	EXPECT_TRUE(is_pattern("[a\\]]")) << "the escaped ']' is a member, the third closes";
	EXPECT_TRUE(is_pattern("[[:alpha:]]"));
	// The matcher re-reads from the byte after a '[' that opened nothing, so the
	// first '[' here is literal and the SECOND opens a character class. Testing
	// only the first '[' would call this word literal and stop globbing it.
	EXPECT_TRUE(is_pattern("[[:alpha:]"));
	EXPECT_TRUE(is_pattern("[[:]")) << "`[` then the bracket expression `[:]`";
}

TEST(Pattern, TheOtherMetacharactersAreUnaffectedByTheBracketRule) {
	EXPECT_TRUE(is_pattern("*"));
	EXPECT_TRUE(is_pattern("?"));
	EXPECT_TRUE(is_pattern("[abc*")) << "the '[' is literal but the '*' is not";
	EXPECT_FALSE(is_pattern("plain"));
	EXPECT_FALSE(is_pattern(""));
}

TEST(Pattern, QuotingIsUnchangedByTheBracketRule) {
	// `\[` was already literal and stays so; the rule adds nothing here. Quoting
	// reaches the matcher as backslashes, which is the form the expander emits.
	EXPECT_FALSE(is_pattern("\\["));
	EXPECT_FALSE(is_pattern("\\[a\\]"));
	EXPECT_FALSE(is_pattern("\\*"));
	// ...and an escaped '[' does not open the expression a later ']' would close.
	EXPECT_FALSE(is_pattern("\\[a]"));
}

// --- the ${x#pat} family -----------------------------------------------------

TEST(Pattern, PrefixMatchShortestAndLongest) {
	// ${x#*/} versus ${x##*/} on "/a/b/c"
	EXPECT_EQ(match_prefix("*/", "/a/b/c", /*longest=*/false), 1u);
	EXPECT_EQ(match_prefix("*/", "/a/b/c", /*longest=*/true), 5u);
}

// The trims search for a plain text beside a `*` (#334): the answer is what
// trying every split point gives.
TEST(Pattern, APlainTrimIsWhatEverySplitPointGives) {
	const char* const texts[] = {"", "a", "ab", "aab", "abab", "/a/b//c", "x.tar.gz", "\u00e9a/\u00e9b/",
	                             "a*b*", "[a]", "a\\b", "\xc3", "a\xe2\x82"};
	const char* const patterns[] = {"", "*", "a", "ab", "*a", "a*", "*a*", "*/", "/*", "*//*", ".*", "*.",
	                                "*ab", "ab*", "**a", "a**", "*a*b", "\\*", "*\\*", "\\**", "a\\*b\\**",
	                                "\\[*", "*\\]", "\\\\*", "?*", "*[a]", "\u00e9*", "*\u00e9", "zz*", "*zz"};
	for (const std::string_view text : texts)
		for (const std::string_view pattern : patterns) {
			size_t prefix[2] = {no_match, no_match};
			size_t suffix[2] = {no_match, no_match};
			for (size_t at = 0;; at += lesh::grapheme::character_length(text, at)) {
				if (pattern_match(pattern, text.substr(0, at))) {
					prefix[1] = at;
					if (prefix[0] == no_match)
						prefix[0] = at;
				}
				if (pattern_match(pattern, text.substr(at))) {
					suffix[0] = text.size() - at;
					if (suffix[1] == no_match)
						suffix[1] = text.size() - at;
				}
				if (at == text.size())
					break;
			}
			for (const bool longest : {false, true}) {
				EXPECT_EQ(match_prefix(pattern, text, longest), prefix[longest])
					<< text << " # " << pattern << ' ' << longest;
				EXPECT_EQ(match_suffix(pattern, text, longest), suffix[longest])
					<< text << " % " << pattern << ' ' << longest;
			}
		}
}

// Every pattern of up to four of these elements: a body beside a `*` is searched
// for, a `*` between two others takes one pass. The texts are longer than
// the ones tried at every split point first.
TEST(Pattern, ATrimIsWhatEverySplitPointGives) {
	const char* const texts[] = {"", "a", "b1", "a-b-1", "release-12.4.1-b", "/a-1/b.b//c1/aa-bb/1",
	                             "\u00e9a-\u00e91b\u00e9", "aaaaaaaaaaaaaaaaaaaaaaab", "\u6f22\u5b57 1\u00e9a*[]-b1\u00e9\u00e9ab"};
	const char* const elements[] = {"*", "?", "[a-c]", "[!a]", "[[:digit:]]", "a", "-", "\\*",
	                                "\u00e9", "[\u00e0-\u00ff]", "[", "[.]]"};
	constexpr size_t kinds = std::size(elements);
	for (size_t n = 0; n < kinds * kinds * kinds * kinds; ++n) {
		std::string pattern;
		for (size_t rest = n, i = 0; i < 4 && (rest != 0 || i == 0); ++i, rest /= kinds)
			pattern += elements[rest % kinds];
		for (const std::string_view text : texts) {
			size_t prefix[2] = {no_match, no_match};
			size_t suffix[2] = {no_match, no_match};
			for (size_t at = 0;; at += lesh::grapheme::character_length(text, at)) {
				if (pattern_match(pattern, text.substr(0, at))) {
					prefix[1] = at;
					if (prefix[0] == no_match)
						prefix[0] = at;
				}
				if (pattern_match(pattern, text.substr(at))) {
					suffix[0] = text.size() - at;
					if (suffix[1] == no_match)
						suffix[1] = text.size() - at;
				}
				if (at == text.size())
					break;
			}
			for (const bool longest : {false, true}) {
				ASSERT_EQ(match_prefix(pattern, text, longest), prefix[longest])
					<< text << " # " << pattern << ' ' << longest;
				ASSERT_EQ(match_suffix(pattern, text, longest), suffix[longest])
					<< text << " % " << pattern << ' ' << longest;
			}
		}
	}
}

// The square of 200,000 characters would take minutes.
TEST(Pattern, ATrimIsLinearInTheValue) {
	const std::string text(200'000, 'a');
	const std::string accented = [] {
		std::string s;
		for (int i = 0; i < 100'000; ++i)
			s += "\u00e9";
		return s;
	}();
	for (const char* const pattern : {"*[-]", "[!a]*", "*[-]*", "*[-]*[.]", "*a[-]", "[-]a*", "*\u00e8", "\u00e8*"})
		for (const std::string_view value : {std::string_view{text}, std::string_view{accented}})
			for (const bool longest : {false, true}) {
				if (value == accented && std::string_view{pattern} == "[!a]*")
					continue;
				EXPECT_EQ(match_prefix(pattern, value, longest), no_match) << pattern;
				EXPECT_EQ(match_suffix(pattern, value, longest), no_match) << pattern;
			}
}

// extendedglob's `x#` and `x##` as a whole trim are read without the engine; the
// answer is what the engine gives at every split point.
TEST(Pattern, ATrimOfARepeatIsWhatEverySplitPointGives) {
	const char* const texts[] = {"", " ", "   ", "a", "  a b  ", "a  ", "00420", "\u00e9\u00e9a\u00e9", "\t a#", "##a##"};
	const char* const elements[] = {"[[:space:]]", "[ ]", "[^ ]", "[!a]", " ", "0", "a", "\\#", "\\ ",
	                                "[\u00e0-\u00ff]", "[]a]", "?", "(a)", "(#i)A", "^a", "ab", "[a", "\u00e9"};
	for (const std::string element : elements)
		for (const std::string repeat : {"#", "##"})
			for (const std::string_view text : texts) {
				const std::string pattern = element + repeat;
				size_t prefix[2] = {no_match, no_match};
				size_t suffix[2] = {no_match, no_match};
				for (size_t at = 0;; at += lesh::grapheme::character_length(text, at)) {
					if (pattern_match(pattern, text.substr(0, at), false, pattern_extended)) {
						prefix[1] = at;
						if (prefix[0] == no_match)
							prefix[0] = at;
					}
					if (pattern_match(pattern, text.substr(at), false, pattern_extended)) {
						suffix[0] = text.size() - at;
						if (suffix[1] == no_match)
							suffix[1] = text.size() - at;
					}
					if (at == text.size())
						break;
				}
				for (const bool longest : {false, true}) {
					EXPECT_EQ(match_prefix(pattern, text, longest, pattern_extended), prefix[longest])
						<< text << " # " << pattern << ' ' << longest;
					EXPECT_EQ(match_suffix(pattern, text, longest, pattern_extended), suffix[longest])
						<< text << " % " << pattern << ' ' << longest;
				}
			}
}

TEST(Pattern, SuffixMatchShortestAndLongest) {
	// ${x%.*} versus ${x%%.*} on "a.b.c"
	EXPECT_EQ(match_suffix(".*", "a.b.c", /*longest=*/false), 2u);
	EXPECT_EQ(match_suffix(".*", "a.b.c", /*longest=*/true), 4u);
}

TEST(Pattern, NoMatchIsDistinctFromAnEmptyMatch) {
	// Zero is a legitimate result - `*` matches the empty string - so "no match"
	// needs its own value rather than being conflated with length zero.
	EXPECT_EQ(match_prefix("x", "abc", false), no_match);
	EXPECT_EQ(match_prefix("*", "abc", false), 0u);
}

// --- the filesystem walk (#69) -----------------------------------------------
//
// The matcher above is not what #69 was about: pattern_match is right, and the
// walk in glob.cpp that turns matches into pathnames is what asserted a file
// existed without being permitted to check. See issue #69.

// #273: `.*` returned `.` and `..`. bash 5.2 (globskipdots, on by default) and zsh
// never let a pattern match either; dash does. zsh parity, and `rm -rf .*` no
// longer reaches the parent.
TEST(Pattern, AGlobNeverMatchesDotOrDotDot) {
	lesh::testing::temp_path scratch;
	{
		std::ofstream touch(scratch.file(".hidden"));
		ASSERT_TRUE(touch.good());
	}
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	for (const char* pattern : {".*", ".?", ".[.]*", "[.]*"}) {
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file(pattern), out));
		std::vector<std::string> got(out.begin(), out.end());
		const std::string want = std::string(pattern) == ".*" ? scratch.file(".hidden")
		                                                      : scratch.file(pattern);
		EXPECT_EQ(got, (std::vector<std::string>{want})) << pattern;
	}
}

// #273: a run of slashes in the word came back as one. bash, dash and zsh keep
// the word's own separators: `d//*` is `d//e`.
TEST(Pattern, AGlobKeepsTheWordsOwnSlashes) {
	lesh::testing::temp_path scratch;
	ASSERT_EQ(::mkdir(scratch.file("d").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("d/e").c_str(), 0755), 0);
	{
		std::ofstream touch(scratch.file("d/e/f"));
		ASSERT_TRUE(touch.good());
	}
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	const std::pair<const char*, const char*> cases[] = {
		{"d//*", "d//e"}, {"d//e//*", "d//e//f"}, {"d/e//f*", "d/e//f"},
		{"d//*//", "d//e//"}, {"d///*/f", "d///e/f"},
	};
	for (const auto& [pattern, want] : cases) {
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file(pattern), out));
		ASSERT_EQ(out.size(), 1u) << pattern;
		EXPECT_EQ(out[0], scratch.file(want)) << pattern;
	}
}

// #364: the last component has no separators after it, and the walk copied that
// empty run from a default string_view, whose data() is null. glibc declares
// memcpy's pointers nonnull even for a size of zero, so Linux's UBSan stopped the
// gate; macOS's libc carries no such attribute and never reported it. Both ways
// the last component is reached - scanned, and literal after a scan - so the
// sanitized Linux gate runs each copy.
TEST(Pattern, AGlobsLastComponentEndsWithNoSeparators) {
	lesh::testing::temp_path scratch;
	ASSERT_EQ(::mkdir(scratch.file("d").c_str(), 0755), 0);
	{
		std::ofstream touch(scratch.file("d/e"));
		ASSERT_TRUE(touch.good());
	}
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	const std::pair<const char*, const char*> cases[] = {
		{"d/*", "d/e"}, {"[d]/e", "d/e"}, {"*/e", "d/e"},
	};
	for (const auto& [pattern, want] : cases) {
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file(pattern), out));
		ASSERT_EQ(out.size(), 1u) << pattern;
		EXPECT_EQ(out[0], scratch.file(want)) << pattern;
		EXPECT_EQ(out[0].data()[out[0].size()], '\0') << pattern;
	}
}

TEST(Pattern, ALiteralComponentPastAnUnsearchableDirectoryIsNotConfirmed) {
	// Root bypasses directory search permission entirely, so this would pass for
	// the wrong reason - the walk would never even attempt the check this test
	// exists to exercise.
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores search permission; the check under test never runs";

	lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("no_search_dir");
	ASSERT_EQ(::mkdir(dir.c_str(), 0755), 0);
	{
		std::ofstream touch(dir + "/file");
		ASSERT_TRUE(touch.good());
	}
	// Read but not search: readdir() can still list `file`, but resolving
	// `dir/file` by name needs the `x` bit this removes.
	ASSERT_EQ(::chmod(dir.c_str(), 0644), 0);

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	lesh::tl::arena_array<std::string_view> out{pool, 4};
	const std::string word = scratch.dir() + "/no_search_d*r/file";

	EXPECT_TRUE(expand_pathnames(blocks, word, out));
	// A literal `file` after a directory the walk cannot search is unconfirmable,
	// not confirmed: POSIX leaves the whole pattern alone rather than have lesh
	// assert a file exists that it was never permitted to look for.
	ASSERT_EQ(out.size(), 1u);
	EXPECT_EQ(out[0], word);

	// Restore before temp_path's destructor tries to remove this directory's
	// contents, or the scratch tree is left behind for every run after this one.
	ASSERT_EQ(::chmod(dir.c_str(), 0755), 0);
}

// --- the bracket rule at the walk (#204) -------------------------------------

TEST(Pattern, AnUnterminatedBracketDoesNotOpenADirectory) {
	// The observable is expand_pathnames' RETURN VALUE. `false` is decided by
	// is_pattern before the walk starts - it is the first statement in the
	// function - so it is precisely the assertion that no opendir happened.
	// Timing would prove nothing against a warm page cache, and counting through
	// a fake filesystem would be asserting something about the fake.
	lesh::testing::temp_path present;
	// These files EXIST, which is the harder half: a word that names a real file
	// must still not be walked to find it. The walk would produce the same
	// pathname; what it would cost is the point.
	for (const char* name : {"[", "]", "[abc", "a[b", "[]"}) {
		std::ofstream touch(present.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}
	lesh::testing::temp_path absent;  // ...and here none of them do.

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	for (const lesh::testing::temp_path* scratch : {&present, &absent}) {
		for (const char* name : {"[", "]", "[abc", "a[b", "[]", "\\["}) {
			lesh::tl::arena_array<std::string_view> out{pool, 4};
			const std::string word = scratch->file(name);
			EXPECT_FALSE(expand_pathnames(blocks, word, out)) << word;
			EXPECT_EQ(out.size(), 0u) << word;
		}
	}
}

TEST(Pattern, AWellFormedBracketStillWalksTheDirectory) {
	// The control for the test above: the same directory, reached the same way, is
	// scanned when the bracket expression actually closes - so `false` there is the
	// rule at work and not a scratch directory nothing could ever match in.
	lesh::testing::temp_path scratch;
	for (const char* name : {"a", "b"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	{
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("[a]"), out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], scratch.file("a"));
	}
	{
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("[!a]"), out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], scratch.file("b"));
	}
	{
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("[ab]"), out));
		ASSERT_EQ(out.size(), 2u);
		EXPECT_EQ(out[0], scratch.file("a"));
		EXPECT_EQ(out[1], scratch.file("b"));
	}
}

TEST(Pattern, ABracketExpressionCannotSpanAPathComponent) {
	// `[a/b]` holds a '[' and a ']', but POSIX gives '/' to the path separator
	// alone: neither component is a pattern, so neither directory is opened and
	// the word names itself.
	lesh::testing::temp_path scratch;
	ASSERT_EQ(::mkdir(scratch.file("[a").c_str(), 0755), 0);
	{
		std::ofstream touch(scratch.file("[a/b]"));
		ASSERT_TRUE(touch.good());
	}

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	lesh::tl::arena_array<std::string_view> out{pool, 4};
	const std::string word = scratch.file("[a/b]");
	// True, because the word-level test cannot see that the '/' separates them -
	// but each COMPONENT is taken literally, so the walk extends the path by name
	// and confirms it with lstat instead of scanning either directory.
	EXPECT_TRUE(expand_pathnames(blocks, word, out));
	ASSERT_EQ(out.size(), 1u);
	EXPECT_EQ(out[0], word);
}

TEST(Pattern, ATrailingSlashSelectsOnlyDirectories) {
	// `*/` names directories, so every match is checked for being one: a symlink
	// to a directory stays, while a regular file, a symlink to one and a dangling
	// symlink go. The last named component before the slash has no later opendir
	// to drop it, and readdir reports every symlink as DT_LNK whatever it points
	// at. bash, dash and zsh all print `d/ ld/` here.
	lesh::testing::temp_path scratch;
	{
		std::ofstream touch(scratch.file("f"));
		ASSERT_TRUE(touch.good());
	}
	ASSERT_EQ(::mkdir(scratch.file("d").c_str(), 0755), 0);
	ASSERT_EQ(::symlink("f", scratch.file("lf").c_str()), 0);
	ASSERT_EQ(::symlink("d", scratch.file("ld").c_str()), 0);
	ASSERT_EQ(::symlink("nowhere", scratch.file("dang").c_str()), 0);

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	{
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("*/"), out));
		ASSERT_EQ(out.size(), 2u);
		EXPECT_EQ(out[0], scratch.file("d/"));
		EXPECT_EQ(out[1], scratch.file("ld/"));
	}
	{
		// A literal component before the slash is confirmed the same way: `*/f/`
		// names no directory anywhere here, so the word stands for itself.
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		const std::string word = scratch.file("*/f/");
		EXPECT_TRUE(expand_pathnames(blocks, word, out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], word);
	}
}

// --- characters, not bytes (#238) --------------------------------------------
//
// lesh reads text as UTF-8 whatever the locale (#235), and a character here is
// grapheme::characters' character: a code point, an invalid byte on its own, or
// a viable but unfinished sequence at the very end. Every expectation marked
// "zsh" was measured against zsh 5.9 under en_US.UTF-8; bash 5.3 agrees except
// where noted.

namespace {
constexpr std::string_view kEacute = "\xC3\xA9";                   // é
constexpr std::string_view kZhong = "\xE4\xB8\xAD";                // 中
constexpr std::string_view kMixed = "\xC3\xA9\xE4\xB8\xAD" "x";    // é中x
} // namespace

TEST(PatternUtf8, QuestionMatchesOneCharacter) {
	EXPECT_TRUE(pattern_match("???", kMixed));    // zsh, bash: `case $x in ???)`
	EXPECT_FALSE(pattern_match("??", kMixed));
	EXPECT_FALSE(pattern_match("????", kMixed));
	EXPECT_FALSE(pattern_match("??????", kMixed)) << "six bytes are three characters";
	EXPECT_TRUE(pattern_match("?", kZhong));
}

TEST(PatternUtf8, TheIssueTableTrims) {
	// ${x#?} ${x#??} ${x#[é]} ${x%?} on x=é中x - zsh and bash.
	EXPECT_EQ(match_prefix("?", kMixed, false), 2u);
	EXPECT_EQ(match_prefix("??", kMixed, false), 5u);
	EXPECT_EQ(match_prefix("[\xC3\xA9]", kMixed, false), 2u);
	EXPECT_EQ(match_suffix("?", kMixed, false), 1u);
	EXPECT_EQ(match_suffix("?", "x\xE4\xB8\xAD", false), 3u);
	EXPECT_EQ(match_suffix("??", "x\xE4\xB8\xAD", true), 4u);
}

TEST(PatternUtf8, StarStopsOnlyOnCharacterBoundaries) {
	EXPECT_EQ(match_prefix("*", kMixed, false), 0u);
	EXPECT_EQ(match_prefix("*", kMixed, true), 6u);
	EXPECT_EQ(match_prefix("?*", "\xE4\xB8\xAD" "a", false), 3u);
	EXPECT_EQ(match_suffix("*?", "a\xE4\xB8\xAD", false), 3u);
	EXPECT_EQ(match_suffix("?*", kMixed, true), 6u);
	EXPECT_EQ(match_suffix("*", kMixed, false), 0u);
	// `*` backtracking resumes a character on, not a byte on.
	EXPECT_TRUE(pattern_match("*\xE4\xB8\xAD", "a\xE4\xB8\xAD"));
	EXPECT_TRUE(pattern_match("*?x", kMixed));
	EXPECT_FALSE(pattern_match("*\xB8\xAD", "\xE4\xB8\xAD"))
	    << "the tail bytes of a character are not characters of their own";
	EXPECT_EQ(match_prefix("*\xE4\xB8\xAD", "\xE4\xB8\xAD\xE4\xB8\xAD", false), 3u);
	EXPECT_EQ(match_prefix("*\xE4\xB8\xAD", "\xE4\xB8\xAD\xE4\xB8\xAD", true), 6u);
}

TEST(PatternUtf8, ABracketMatchesOneCharacter) {
	EXPECT_TRUE(pattern_match("[\xC3\xA9]", kEacute));
	EXPECT_TRUE(pattern_match("[a\xC3\xA9z]", kEacute));
	EXPECT_FALSE(pattern_match("[\xC3\xA9]", "\xC3")) << "half of é is not é";
	EXPECT_FALSE(pattern_match("[\xC3\xA9]", "\xA9"));
	EXPECT_FALSE(pattern_match("[\xC3\xA9]?", kEacute))
	    << "the set took the whole character, leaving nothing for `?`";
}

TEST(PatternUtf8, ANegatedBracketMatchesOneWholeCharacter) {
	EXPECT_TRUE(pattern_match("[!a]", kZhong));           // zsh
	EXPECT_TRUE(pattern_match("[^a]", kZhong));
	EXPECT_FALSE(pattern_match("[!\xC3\xA9]", kEacute));  // zsh
	EXPECT_TRUE(pattern_match("[!\xC3\xA9]", "e"));
	EXPECT_EQ(match_prefix("[!a]", kMixed, false), 2u);
}

TEST(PatternUtf8, RangesCompareCodePoints) {
	// [à-ÿ] is U+00E0..U+00FF and holds é (U+00E9) - zsh and bash.
	EXPECT_TRUE(pattern_match("[\xC3\xA0-\xC3\xBF]", kEacute));
	// ÿ is past é - zsh and bash.
	EXPECT_FALSE(pattern_match("[\xC3\xA0-\xC3\xA9]", "\xC3\xBF"));
	EXPECT_TRUE(pattern_match("[a-\xC3\xA9]", "z"));
	EXPECT_FALSE(pattern_match("[a-\xC3\xA9]", kZhong));
	EXPECT_TRUE(pattern_match("[\xC3\xA9-\xE4\xB8\xAD]", kZhong));
	EXPECT_FALSE(pattern_match("[a-z]", kEacute));
}

TEST(PatternUtf8, ClassesAnswerForTheWholeCharacterByItsCategory) {
	// #238 made a class take the whole character; #397 makes it answer by the
	// character's General_Category, as zsh and bash do: é is [:alpha:].
	EXPECT_TRUE(pattern_match("[[:alpha:]]", kEacute));
	EXPECT_FALSE(pattern_match("[![:alpha:]]", kEacute));
	EXPECT_TRUE(pattern_match("[[:alpha:]\xC3\xA9]", kEacute));
	EXPECT_EQ(match_prefix("[[:alpha:]]", kMixed, false), 2u);
	EXPECT_EQ(match_prefix("[![:alpha:]]", "\xE2\x82\xAC" "a", false), 3u);  // €
	EXPECT_FALSE(pattern_match("[[:alpha:]]", "\xC3")) << "half of é is no letter";
	EXPECT_TRUE(pattern_match("[![:alpha:]]", "\xC3"));
	EXPECT_FALSE(pattern_match("[[:print:]]", "\xC3")) << "a byte that starts no character";
	EXPECT_FALSE(pattern_match("[[:nosuch:]]", kEacute));
}

namespace {

// Whether `[[:<name>:]]` holds `ch`, through the character matcher.
bool holds(std::string_view name, std::string_view ch) {
	std::string pattern = "[[:";
	pattern.append(name);
	pattern.append(":]]");
	return pattern_match(pattern, ch);
}

} // namespace

TEST(PatternUtf8, LettersOfEveryScriptAreAlphaAndCasedOnesUpperOrLower) {
	for (const std::string_view upper : {"\xC3\x89", "\xCE\xA9", "\xD0\x96", "\xE1\xBC\x98",
	                                     "\xEF\xBC\xA6"}) {  // É Ω Ж Ἐ Ｆ
		EXPECT_TRUE(holds("alpha", upper)) << upper;
		EXPECT_TRUE(holds("upper", upper)) << upper;
		EXPECT_FALSE(holds("lower", upper)) << upper;
		EXPECT_TRUE(holds("alnum", upper)) << upper;
		EXPECT_FALSE(holds("xdigit", upper)) << upper << ": only 0-9 a-f A-F";
	}
	for (const std::string_view lower : {"\xC3\xA9", "\xC3\x9F", "\xCF\x89", "\xD0\xB6"}) {  // é ß ω ж
		EXPECT_TRUE(holds("lower", lower)) << lower;
		EXPECT_FALSE(holds("upper", lower)) << lower;
	}
	// Uncased letters - CJK, kana, Hebrew, Thai, a modifier letter - are alpha
	// and neither case; so is a titlecase digraph, as in zsh.
	for (const std::string_view uncased : {"\xE6\xBC\xA2", "\xE3\x83\x9B", "\xD7\x90",
	                                       "\xE0\xB8\x81", "\xCA\xB0", "\xC7\x85"}) {
		EXPECT_TRUE(holds("alpha", uncased)) << uncased;
		EXPECT_FALSE(holds("upper", uncased)) << uncased;
		EXPECT_FALSE(holds("lower", uncased)) << uncased;
	}
}

TEST(PatternUtf8, MarksNumbersAndSymbolsAreNotLetters) {
	// U+0301 COMBINING ACUTE on its own: graph, no letter.
	EXPECT_FALSE(holds("alpha", "\xCC\x81"));
	EXPECT_TRUE(holds("graph", "\xCC\x81"));
	// ARABIC-INDIC THREE: alnum, not digit - ISO C's iswdigit is 0-9, and zsh agrees.
	EXPECT_TRUE(holds("alnum", "\xD9\xA3"));
	EXPECT_FALSE(holds("digit", "\xD9\xA3"));
	EXPECT_FALSE(holds("xdigit", "\xD9\xA3"));
	// ½ ² Ⅳ: numbers that are no Nd.
	for (const std::string_view n : {"\xC2\xBD", "\xC2\xB2", "\xE2\x85\xA3"}) {
		EXPECT_FALSE(holds("alnum", n)) << n;
		EXPECT_TRUE(holds("graph", n)) << n;
	}
	// € × ©: symbols are print and not punct; « § EM DASH are punct.
	for (const std::string_view sym : {"\xE2\x82\xAC", "\xC3\x97", "\xC2\xA9"}) {
		EXPECT_FALSE(holds("punct", sym)) << sym;
		EXPECT_TRUE(holds("print", sym)) << sym;
	}
	for (const std::string_view p : {"\xC2\xAB", "\xC2\xA7", "\xE2\x80\x94"})
		EXPECT_TRUE(holds("punct", p)) << p;
	// An emoji and a private-use character are graph.
	EXPECT_TRUE(holds("graph", "\xF0\x9F\x98\x80"));
	EXPECT_TRUE(holds("graph", "\xEE\x80\x80"));
	// Unassigned U+0378 is in no class.
	for (const std::string_view k : {"alpha", "print", "graph", "punct", "cntrl", "space"})
		EXPECT_FALSE(holds(k, "\xCD\xB8")) << k;
}

TEST(PatternUtf8, SpacesAndControlsBeyondAscii) {
	// NBSP, EM SPACE, IDEOGRAPHIC SPACE: space and print, not graph, not blank.
	for (const std::string_view sp : {"\xC2\xA0", "\xE2\x80\x83", "\xE3\x80\x80"}) {
		EXPECT_TRUE(holds("space", sp)) << sp;
		EXPECT_FALSE(holds("blank", sp)) << sp;
		EXPECT_TRUE(holds("print", sp)) << sp;
		EXPECT_FALSE(holds("graph", sp)) << sp;
	}
	// LINE SEPARATOR: space, and not print (zsh).
	EXPECT_TRUE(holds("space", "\xE2\x80\xA8"));
	EXPECT_FALSE(holds("print", "\xE2\x80\xA8"));
	// NEL (Cc), ZWSP and SOFT HYPHEN (Cf): cntrl, never space or print.
	for (const std::string_view c : {"\xC2\x85", "\xE2\x80\x8B", "\xC2\xAD"}) {
		EXPECT_TRUE(holds("cntrl", c)) << c;
		EXPECT_FALSE(holds("space", c)) << c;
		EXPECT_FALSE(holds("print", c)) << c;
	}
}

TEST(PatternUtf8, CollatingSymbolsAndEscapesTakeAWholeCharacter) {
	EXPECT_TRUE(pattern_match("[[.\xC3\xA9.]]", kEacute));
	EXPECT_TRUE(pattern_match("[[=\xC3\xA9=]]", kEacute));
	EXPECT_TRUE(pattern_match("[[.a.]-[.\xC3\xA9.]]", "z"));
	EXPECT_TRUE(pattern_match("\\\xC3\xA9", kEacute));
	EXPECT_TRUE(pattern_match("[\\\xC3\xA9]", kEacute));
	EXPECT_TRUE(is_pattern("[\xC3\xA9]"));
	EXPECT_TRUE(is_pattern("[[.\xC3\xA9.]]"));
}

TEST(PatternUtf8, AnInvalidByteIsOneCharacter) {
	// x=$'\x80\x80a' - zsh and bash: ${x#?} leaves `\x80a`.
	constexpr std::string_view kBad = "\x80\x80" "a";
	EXPECT_EQ(match_prefix("?", kBad, false), 1u);
	EXPECT_TRUE(pattern_match("???", kBad));
	EXPECT_TRUE(pattern_match("[!a]", "\x80"));   // zsh, bash
	EXPECT_TRUE(pattern_match("[\x80]", "\x80"));  // zsh, bash
	EXPECT_TRUE(pattern_match("\x80", "\x80"));
	EXPECT_FALSE(pattern_match("\x81", "\x80"));
	EXPECT_FALSE(pattern_match("[\x80-\x81]", "a"));
	// A lone lead byte in the pattern is a character of its own, not the first
	// byte of the subject's é - zsh (bash matches byte-wise here).
	EXPECT_FALSE(pattern_match("\xC3?", kEacute));
	EXPECT_FALSE(pattern_match("\xC3*", kEacute));
	// Two invalid bytes mid-text are two characters, even though the same two at
	// the very end would be one: the prefix is cut from the WHOLE value.
	EXPECT_EQ(match_prefix("??", "\xE3\x81" "a", false), 2u);
	EXPECT_EQ(match_prefix("?", "\xE3\x81" "a", true), 1u);
	EXPECT_EQ(match_suffix("?", "\xE3\x81" "a", false), 1u);
	EXPECT_EQ(match_suffix("??", "\xE3\x81" "a", false), 2u);
}

TEST(PatternUtf8, AnUnfinishedSequenceAtTheEndIsOneCharacterAsInTheLength) {
	// ONE DEFINITION OF A CHARACTER: ${#x} counts `a\343\201` as two (zsh too),
	// so `??` matches it here. zsh's matcher, unlike its own ${#x}, walks that
	// tail byte by byte (`???` matches, ${x%?} leaves `a\343`) - lesh keeps the
	// count and the match in agreement instead.
	constexpr std::string_view kTail = "a\xE3\x81";
	EXPECT_TRUE(pattern_match("??", kTail));
	EXPECT_FALSE(pattern_match("???", kTail));
	EXPECT_TRUE(pattern_match(kTail, kTail));
	EXPECT_EQ(match_suffix("?", kTail, false), 2u);
	EXPECT_EQ(match_prefix("a?", kTail, false), 3u);
}

TEST(PatternUtf8, ALeadingPeriodRuleIsUnchanged) {
	EXPECT_FALSE(pattern_match("?\xC3\xA9", ".\xC3\xA9", true));
	EXPECT_TRUE(pattern_match(".?", ".\xC3\xA9", true));
}

TEST(PatternUtf8, GlobbingMatchesMultibyteNamesByCharacter) {
	lesh::testing::temp_path scratch;
	for (const char* name : {"\xC3\xA9", "a", "ab", "\xE4\xB8\xAD\xC3\xA9"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	const auto names = [&](const char* pattern) {
		lesh::tl::arena_array<std::string_view> out{pool, 8};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file(pattern), out)) << pattern;
		std::vector<std::string> got;
		for (const std::string_view path : out)
			got.emplace_back(path.substr(scratch.dir().size() + 1));
		std::sort(got.begin(), got.end());
		return got;
	};
	EXPECT_EQ(names("?"), (std::vector<std::string>{"a", "\xC3\xA9"}));
	EXPECT_EQ(names("??"), (std::vector<std::string>{"ab", "\xE4\xB8\xAD\xC3\xA9"}));
	EXPECT_EQ(names("[\xC3\xA9]"), (std::vector<std::string>{"\xC3\xA9"}));
	EXPECT_EQ(names("?\xC3\xA9"), (std::vector<std::string>{"\xE4\xB8\xAD\xC3\xA9"}));
}

// --- quote removal, and the two forms of one field (#210) ---------------------

TEST(Pattern, RemovingEscapesKeepsTheEscapedByteAndDropsTheBackslash) {
	// The inverse of the escaping the expander does on the way in. Sized for the
	// worst case, which is the input length: unescaping only ever shortens.
	const auto unescaped = [](std::string_view pattern) {
		std::string out(pattern.size(), '\0');
		out.resize(remove_pattern_escapes(pattern, out.data()));
		return out;
	};

	EXPECT_EQ(unescaped("a\\*b"), "a*b");
	EXPECT_EQ(unescaped("plain"), "plain");
	EXPECT_EQ(unescaped("\\\\"), "\\") << "an escaped backslash is one backslash";
	EXPECT_EQ(unescaped("a\\"), "a\\")
		<< "a trailing lone backslash escapes nothing, so it stands for itself - "
		   "which is exactly what match_here does with it";
	EXPECT_EQ(unescaped(""), "");
	// The whole escaped alphabet, since is_pattern_syntax is wider than the three
	// metacharacters.
	EXPECT_EQ(unescaped("\\*\\?\\[\\]\\-\\!\\^"), "*?[]-!^");
}

TEST(Pattern, AnEscapedMetacharacterIsNotAPatternAndOpensNoDirectory) {
	// `a\*b` names one file. Nothing in it is live, so it is not a pattern at all
	// and the walk is refused before it starts - the same observable #204 uses.
	// The file EXISTS here, which is the harder half: the word must not be walked
	// even though a scan would produce the very same pathname.
	lesh::testing::temp_path scratch;
	{
		std::ofstream touch(scratch.file("a*b"));
		ASSERT_TRUE(touch.good());
	}

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	for (const char* name : {"a\\*b", "a\\?b", "\\[a\\]", "a\\*b\\*"}) {
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_FALSE(expand_pathnames(blocks, scratch.file(name), out)) << name;
		EXPECT_EQ(out.size(), 0u) << name;
	}
}

TEST(Pattern, TheWalkReadsThePatternAndFallsBackToTheQuoteRemovedForm) {
	// The two forms POSIX 2.6 hands to pathname expansion and to quote removal.
	// A live `*` beside an escaped one makes the word a pattern; only the live one
	// wildcards, so `a\*b*` selects the file literally called `a*b` and not `aXb`.
	lesh::testing::temp_path scratch;
	for (const char* name : {"a*b", "aXb"}) {
		std::ofstream touch(scratch.file(name));
		ASSERT_TRUE(touch.good()) << name;
	}

	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	{
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("a\\*b*"),
		                             scratch.file("a*b*"), out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], scratch.file("a*b"));
	}
	{
		// Nothing matched, so the word expands to itself - and then quote removal
		// runs on it, which is the second form and not the first. Passing the
		// pattern here instead would print the backslash the user typed.
		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, scratch.file("a\\*q*"),
		                             scratch.file("a*q*"), out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], scratch.file("a*q*"));
	}
	{
		// A LITERAL component of a globbed word is extended by name, and the name is
		// the unescaped one: the directory really is called `a*b`.
		lesh::testing::temp_path tree;
		ASSERT_EQ(::mkdir(tree.file("a*b").c_str(), 0755), 0);
		std::ofstream touch(tree.file("a*b/f"));
		ASSERT_TRUE(touch.good());

		lesh::tl::arena_array<std::string_view> out{pool, 4};
		EXPECT_TRUE(expand_pathnames(blocks, tree.file("a\\*b/*"),
		                             tree.file("a*b/*"), out));
		ASSERT_EQ(out.size(), 1u);
		EXPECT_EQ(out[0], tree.file("a*b/f"));
	}
}

// --- searching, for ${x/pat/rep} (#240) ---------------------------------------
//
// The leftmost position that matches, and the LONGEST match there - which is
// what bash 5.3 and zsh 5.9 both substitute.

namespace {
match_span search(std::string_view pattern, std::string_view text, size_t from = 0) {
	char scratch[64];
	const search_pattern p = prepare_search(pattern, scratch);
	return find_longest(p, text, from, is_ascii_text(text));
}
size_t at(std::string_view pattern, std::string_view text, size_t from) {
	char scratch[64];
	const search_pattern p = prepare_search(pattern, scratch);
	return match_longest_at(p, text, from, is_ascii_text(text));
}
size_t suffix(std::string_view pattern, std::string_view text) {
	char scratch[64];
	const search_pattern p = prepare_search(pattern, scratch);
	return match_longest_suffix(p, text, is_ascii_text(text));
}
} // namespace

TEST(PatternSearch, FindsTheLeftmostLongestMatch) {
	EXPECT_EQ(search("l", "hello").start, 2u);
	EXPECT_EQ(search("l", "hello").length, 1u);
	EXPECT_EQ(search("l", "hello", 3).start, 3u);
	EXPECT_EQ(search("l*", "hello").start, 2u);
	EXPECT_EQ(search("l*", "hello").length, 3u) << "longest, not shortest";
	EXPECT_EQ(search("a*b", "abcabc").length, 5u);
	EXPECT_EQ(search("b?", "abcabc", 2).start, 4u);
	EXPECT_EQ(search("[ab]", "xxbxa").start, 2u);
	EXPECT_EQ(search("z", "hello").start, no_match);
	EXPECT_EQ(search("*", "abc").length, 3u);
	EXPECT_EQ(search("*c", "abc").length, 3u);
}

TEST(PatternSearch, AnEmptyPatternMatchesEmptyWhereTheSearchStarts) {
	EXPECT_EQ(search("", "abc").start, 0u);
	EXPECT_EQ(search("", "abc").length, 0u);
	EXPECT_EQ(search("", "abc", 2).start, 2u);
	EXPECT_EQ(search("", "").start, 0u);
	EXPECT_EQ(search("*", "").length, 0u);
}

TEST(PatternSearch, EscapedMetacharactersAreLiteral) {
	EXPECT_EQ(search("\\*", "a*b").start, 1u);
	EXPECT_EQ(search("\\*", "ab").start, no_match);
	EXPECT_EQ(search("b\\*", "ab*bc").start, 1u);
	EXPECT_EQ(search("\\\\", "a\\b").start, 1u);
	EXPECT_EQ(search("[", "a[c").start, 1u) << "an unclosed bracket is a literal `[`";
	EXPECT_EQ(search("[c", "a[c").length, 2u);
}

TEST(PatternSearch, AnchoredAtAPosition) {
	EXPECT_EQ(at("h", "hello", 0), 1u);
	EXPECT_EQ(at("e", "hello", 0), no_match);
	EXPECT_EQ(at("*l", "hello", 0), 4u);
	EXPECT_EQ(at("??", "hello", 4), no_match) << "past the end";
	EXPECT_EQ(at("", "hello", 5), 0u);
}

// #273 B-19: `${x//a*b/c}` was cubic on a value with no match - every start
// position tried every length longest first, and each try was a match of its
// own. 2,000 a's took 0.9 s in release and 10,000 over a minute; bash answers
// in milliseconds. The search is one pass per start now, and a start whose
// star-free head matched but whose tail found nothing ends the whole search.
TEST(PatternSearch, ANonMatchingStarPatternOnALongValueIsLinear) {
	const std::string many(20'000, 'a');
	EXPECT_EQ(search("a*b", many).start, no_match);
	EXPECT_EQ(search("*b", many).start, no_match);
	EXPECT_EQ(search("a?*[bc]", many).start, no_match);
	EXPECT_EQ(search("a*b*c", many + "b").start, no_match);
	EXPECT_EQ(search("a*", many).length, many.size());
	EXPECT_EQ(search("a*b", many + "b").length, many.size() + 1);
	EXPECT_EQ(at("a*b", many, 0), no_match);
}

// The one-pass search against the definition, on every boundary of every text
// over an alphabet that has a multi-byte character, a bracket and a star in it.
TEST(PatternSearch, TheOnePassSearchAgreesWithMatchingEverySubstring) {
	const std::vector<std::string> patterns = {
		"a*b", "*", "*a", "a*", "a**b", "?*?", "a*b*a", "[ab]*c", "*[!a]",
		"\\**", "*\\*", "a*[", "[*", "\xC3\xA9*a", "*?\xC3\xA9", "b*?*b", "a?*",
	};
	const std::vector<std::string> pieces = {"a", "b", "c", "\xC3\xA9", "*", "["};
	std::vector<std::string> texts = {""};
	std::vector<std::string> level = {""};
	for (int len = 1; len <= 4; ++len) {
		std::vector<std::string> next;
		for (const auto& t : level)
			for (const auto& p : pieces)
				next.push_back(t + p);
		texts.insert(texts.end(), next.begin(), next.end());
		level = std::move(next);
	}
	const auto boundaries = [](const std::string& t) {
		std::vector<size_t> b;
		for (size_t i = 0; i <= t.size(); ++i)
			if (i == t.size() || (static_cast<unsigned char>(t[i]) & 0xC0) != 0x80)
				b.push_back(i);
		return b;
	};
	for (const auto& pat : patterns) {
		for (const auto& t : texts) {
			const auto b = boundaries(t);
			match_span want;
			for (size_t i = 0; i < b.size() && want.start == no_match; ++i)
				for (size_t j = b.size(); j-- > i;)
					if (pattern_match(pat, std::string_view(t).substr(b[i], b[j] - b[i]))) {
						want = {b[i], b[j] - b[i]};
						break;
					}
			const match_span got = search(pat, t);
			EXPECT_EQ(got.start, want.start) << pat << " in " << t;
			if (want.start != no_match)
				EXPECT_EQ(got.length, want.length) << pat << " in " << t;
		}
	}
}

TEST(PatternSearch, TheLongestSuffixStartsEarliest) {
	EXPECT_EQ(suffix("o", "hello"), 1u);
	EXPECT_EQ(suffix("l", "hello"), no_match);
	EXPECT_EQ(suffix("b*", "abab"), 3u);
	EXPECT_EQ(suffix("*", "ab"), 2u);
	EXPECT_EQ(suffix("", "ab"), 0u);
	EXPECT_EQ(suffix("??", "hello"), 2u);
}

TEST(PatternUtf8, SearchingStepsWholeCharacters) {
	// 日本語日本, `本` - zsh and bash.
	const std::string_view j = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE6\x97\xA5\xE6\x9C\xAC";
	EXPECT_EQ(search("\xE6\x9C\xAC", j).start, 3u);
	EXPECT_EQ(search("\xE6\x9C\xAC", j, 6).start, 12u);
	EXPECT_EQ(search("?", j).length, 3u);
	EXPECT_EQ(search("?", j, 3).length, 3u);
	EXPECT_EQ(search("[\xE6\x9C\xAC\xE8\xAA\x9E]", j).start, 3u);
	EXPECT_EQ(search("\xE6\x97\xA5*", j).length, j.size());
	EXPECT_EQ(search("\xE6\x97\xA5?", j).length, 6u);
	EXPECT_EQ(suffix("?", j), 3u);
	EXPECT_EQ(search("?", kEacute).length, 2u);
	EXPECT_EQ(search("[!a]", "a\xC3\xA9" "a").length, 2u);
	// A tail byte is not a character of its own, so a pattern that is one never
	// finds it inside a character.
	EXPECT_EQ(search("\xAC", j).start, no_match);
	EXPECT_EQ(search("\xAC*", j).start, no_match);
	// An invalid byte is one character - zsh and bash both give `...` for
	// ${x//?/.} on a\351b.
	EXPECT_EQ(search("?", "a\xE9" "b", 1).length, 1u);
	EXPECT_EQ(search("a?", "a\xE9" "b").length, 2u);
}

// zsh's groups (A01grammar): `(a|b)` tries each alternative in its place.
TEST(Pattern, AGroupMatchesAnyOfItsAlternatives) {
	EXPECT_TRUE(pattern_match("(no|grumph)", "grumph"));
	EXPECT_TRUE(pattern_match("gr(u|a)mph", "gramph"));
	EXPECT_FALSE(pattern_match("gr(u|a)mph", "grimph"));
	EXPECT_TRUE(pattern_match("(no|(grumph))", "grumph"));
	EXPECT_TRUE(pattern_match("*(x|y)", "abcy"));
	EXPECT_TRUE(pattern_match("(spurble|)", ""));
	EXPECT_TRUE(pattern_match("([ab]|c)d", "bd"));
}

TEST(Pattern, AGroupThatNeverClosesIsLiteral) {
	EXPECT_TRUE(pattern_match("a(b", "a(b"));
	EXPECT_FALSE(pattern_match("a(b", "ab"));
	EXPECT_TRUE(pattern_match("\\(a|b\\)", "(a|b)"));
}

// zsh's globbing past POSIX's (glob.h): `**/` recursion, the qualifiers'
// parser and their tests, and the extendedglob exclusion over whole paths.
namespace {
std::vector<std::string> strip(const std::string& dir,
                               const lesh::tl::arena_array<std::string_view>& out) {
	std::vector<std::string> v;
	for (const auto p : out)
		v.emplace_back(p.substr(dir.size() + 1));
	return v;
}
} // namespace

TEST(GlobZsh, RecursiveStepNamesEveryDirectoryBelow) {
	lesh::testing::temp_path scratch;
	ASSERT_EQ(::mkdir(scratch.file("a").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("a/b").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file(".h").c_str(), 0755), 0);
	for (const char* f : {"f", "a/f", "a/b/f", ".h/f"}) {
		std::ofstream touch(scratch.file(f));
		ASSERT_TRUE(touch.good());
	}
	const std::string dir = scratch.file("");
	const std::string base = dir.substr(0, dir.size() - 1);
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	lesh::tl::arena_array<std::string_view> out{pool, 8};
	const std::string pattern = scratch.file("**/f");
	EXPECT_TRUE(expand_pathnames(blocks, pattern, pattern, out, false, glob_recursive));
	EXPECT_EQ(strip(base, out), (std::vector<std::string>{"a/b/f", "a/f", "f"}));
	lesh::tl::arena_array<std::string_view> plain{pool, 8};
	EXPECT_TRUE(expand_pathnames(blocks, pattern, pattern, plain, false, 0));
	EXPECT_EQ(strip(base, plain), (std::vector<std::string>{"a/f"}));
}

TEST(GlobZsh, QualifiersParseAndReject) {
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	glob_qualifiers q;
	char bad = 0;
	EXPECT_EQ(nullptr, parse_glob_qualifiers(blocks, "^/,@NDoLOn[2,-1]Lk+3m-1:t:r", q, bad));
	EXPECT_EQ(q.count, 4);
	EXPECT_EQ(q.groups, 2);
	EXPECT_TRUE(q.tests[0].negate);
	EXPECT_EQ(q.tests[1].group, 1);
	EXPECT_TRUE(q.null_glob && q.dots);
	EXPECT_EQ(q.sort_count, 2);
	EXPECT_TRUE(q.descending[1]);
	EXPECT_TRUE(q.subscript);
	EXPECT_EQ(q.first, 2);
	EXPECT_EQ(q.last, -1);
	EXPECT_EQ(q.tests[2].unit, 1024);
	EXPECT_EQ(q.tests[2].cmp, 1);
	EXPECT_EQ(q.modifiers, "t:r");
	glob_qualifiers r;
	EXPECT_NE(nullptr, parse_glob_qualifiers(blocks, "Q", r, bad));
	EXPECT_EQ(bad, 'Q');
	glob_qualifiers s;
	EXPECT_NE(nullptr, parse_glob_qualifiers(blocks, "L", s, bad));
}

TEST(GlobZsh, FindsTheTrailingGroup) {
	const auto npos = std::string_view::npos;
	EXPECT_EQ(find_glob_qualifiers("*(.)", true, false, false), 1u);
	EXPECT_EQ(find_glob_qualifiers("*(.)", false, false, false), npos);
	EXPECT_EQ(find_glob_qualifiers("a(b|c)", true, false, false), npos);
	EXPECT_EQ(find_glob_qualifiers("*(#i)", true, false, false), npos);
	EXPECT_EQ(find_glob_qualifiers("*(#q.)", false, true, false), 1u);
	EXPECT_EQ(find_glob_qualifiers("a@(b)", true, false, true), npos);
	EXPECT_EQ(find_glob_qualifiers("*\\(.)", true, false, false), npos);
}

TEST(GlobZsh, QualifiersFilterSortAndExclusionIsOverThePath) {
	lesh::testing::temp_path scratch;
	ASSERT_EQ(::mkdir(scratch.file("d").c_str(), 0755), 0);
	{
		std::ofstream a(scratch.file("a.c"));
		a << "12345";
		std::ofstream b(scratch.file("b.o"));
		b << "1";
	}
	const std::string dir = scratch.file("");
	const std::string base = dir.substr(0, dir.size() - 1);
	lesh::tl::buffer_pool pool{1024 * 32};
	lesh::tl::arena_blocks blocks{pool};
	const std::string star = scratch.file("*");
	glob_qualifiers files;
	char bad = 0;
	ASSERT_EQ(nullptr, parse_glob_qualifiers(blocks, ".oL", files, bad));
	lesh::tl::arena_array<std::string_view> out{pool, 8};
	EXPECT_TRUE(expand_pathnames(blocks, star, star, out, false, 0, pattern_groups, &files));
	EXPECT_EQ(strip(base, out), (std::vector<std::string>{"b.o", "a.c"}));
	glob_qualifiers dirs;
	ASSERT_EQ(nullptr, parse_glob_qualifiers(blocks, "/", dirs, bad));
	lesh::tl::arena_array<std::string_view> only{pool, 8};
	EXPECT_TRUE(expand_pathnames(blocks, star, star, only, false, 0, pattern_groups, &dirs));
	EXPECT_EQ(strip(base, only), (std::vector<std::string>{"d"}));
	const std::string excluded = star + "~*.o";
	lesh::tl::arena_array<std::string_view> kept{pool, 8};
	EXPECT_TRUE(expand_pathnames(blocks, excluded, excluded, kept, false, 0,
	                             pattern_extended | pattern_groups));
	EXPECT_EQ(strip(base, kept), (std::vector<std::string>{"a.c", "d"}));
}

TEST(GlobZsh, BadPatterns) {
	EXPECT_TRUE(glob_pattern_bad("a[", 0));
	EXPECT_FALSE(glob_pattern_bad("[", 0));
	EXPECT_FALSE(glob_pattern_bad("a[b]", 0));
	EXPECT_FALSE(glob_pattern_bad("a(b)", pattern_groups));
	EXPECT_TRUE(glob_pattern_bad("(*/|)b", pattern_groups));
	EXPECT_FALSE(glob_pattern_bad("a/(b)/c", pattern_groups));
	EXPECT_FALSE(glob_pattern_bad("(*/)#b", pattern_groups | pattern_extended));
	EXPECT_FALSE(glob_pattern_bad("a~(*/|)b", pattern_groups | pattern_extended));
	EXPECT_FALSE(glob_pattern_bad("\\(a/b\\)", pattern_groups));
}
