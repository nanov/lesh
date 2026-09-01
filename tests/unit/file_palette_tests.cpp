#include "substrate/file_palette.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

// THE PARSER'S OWN CASES (#228). Until this file existed, the escape grammar,
// the precedence seam, set-vs-unset and the LSCOLORS recovery were asserted
// only through `ls --color=always` in `leshnici_builtins_tests.cpp` - real
// coverage, but coverage that rode on a lister, a stat walk and a pipe. Those
// tests still stand UNCHANGED (that is #228's acceptance: the move changed no
// behaviour a listing can see); what this file adds is the parser answered at
// its own surface, where a broken escape is a `live == false` and not a
// mysteriously plain listing three layers up.
//
// The conventions under test are the header's: `data() == nullptr` is UNSET -
// for an argument and for a slot - and empty-but-non-null is SET-EMPTY, which
// is a DIFFERENT answer everywhere it can be observed.

namespace {

using namespace lesh::file_palette;

constexpr std::string_view kUnset{};  // data() == nullptr: the variable is not set

// A set variable, empty or not. The literal guarantees non-null data even for
// "" - the distinction every one of these tests leans on.
[[nodiscard]] std::string_view set(const char* text) { return std::string_view{text}; }

[[nodiscard]] const palette& lscolors_only(std::string_view value) {
	return resolve(kUnset, value, set("xterm"), kUnset);
}

[[nodiscard]] const palette& ls_colors_only(std::string_view value) {
	return resolve(value, kUnset, set("xterm"), kUnset);
}

// --- precedence and set-vs-unset -------------------------------------------

TEST(FilePalette, LsColorsSetNonEmptyWins) {
	const palette& p = resolve(set("di=35"), set("Fx"), set("xterm"), kUnset);
	EXPECT_EQ(p.from, source::ls_colors);
	EXPECT_TRUE(p.live);
	EXPECT_EQ(p.seq(color_kind::dir), "35");
}

TEST(FilePalette, LsColorsSetEmptyFallsThroughToLscolors) {
	const palette& p = resolve(set(""), set("Fx"), set("xterm"), kUnset);
	EXPECT_EQ(p.from, source::lscolors);
	EXPECT_EQ(p.seq(color_kind::dir), "1;35");  // 'F' = bold magenta, fg only
}

TEST(FilePalette, BothUnsetGiveGatedDefaults) {
	const palette& p = resolve(kUnset, kUnset, set("xterm-256color"), kUnset);
	EXPECT_EQ(p.from, source::defaults);
	EXPECT_TRUE(p.live);
	EXPECT_EQ(p.seq(color_kind::dir), "01;34");
	EXPECT_EQ(p.seq(color_kind::exec), "01;32");
	EXPECT_TRUE(p.exts.empty());
}

TEST(FilePalette, TheGateRefusesADumbTerm) {
	const palette& p = resolve(kUnset, kUnset, set("dumb"), kUnset);
	EXPECT_EQ(p.from, source::defaults);
	EXPECT_FALSE(p.live);
}

TEST(FilePalette, TheGateRefusesAnUnsetTerm) {
	EXPECT_FALSE(resolve(kUnset, kUnset, kUnset, kUnset).live);
	// And set-empty TERM is no more believable than unset, dircolors' own rule.
	EXPECT_FALSE(resolve(kUnset, kUnset, set(""), kUnset).live);
}

TEST(FilePalette, ColortermAnyValueOpensTheGate) {
	// COLORTERM's test is set-non-empty, whatever the bytes - dircolors' "?*".
	EXPECT_TRUE(resolve(kUnset, kUnset, set("dumb"), set("anything")).live);
	EXPECT_FALSE(resolve(kUnset, kUnset, set("dumb"), set("")).live);
}

TEST(FilePalette, ASetVariableBypassesTheGate) {
	// A user who SET the variable said what they want, on a dumb TERM as
	// anywhere - both sources, the same rule.
	EXPECT_EQ(resolve(set("di=34"), kUnset, set("dumb"), kUnset).seq(color_kind::dir), "34");
	EXPECT_EQ(resolve(kUnset, set("Ex"), set("dumb"), kUnset).seq(color_kind::dir), "1;34");
}

// --- LS_COLORS: keys, poisoning, set-vs-unset slots ------------------------

TEST(FilePalette, TwoLetterKeysOverwriteOnlyWhatTheyName) {
	const palette& p = ls_colors_only(set("di=35:ln=target"));
	EXPECT_EQ(p.seq(color_kind::dir), "35");
	EXPECT_TRUE(p.link_as_target);
	// Everything unnamed keeps its built-in default.
	EXPECT_EQ(p.seq(color_kind::exec), "01;32");
	EXPECT_EQ(p.seq(color_kind::left), "\033[");
}

TEST(FilePalette, UnknownKeyPoisonsTheWholeVariable) {
	const palette& p = ls_colors_only(set("zz=35:di=34"));
	EXPECT_FALSE(p.live);
	EXPECT_EQ(p.from, source::ls_colors);
	// Half-written keys must not leak through: the slots are the defaults.
	EXPECT_EQ(p.seq(color_kind::dir), "01;34");
	EXPECT_TRUE(p.exts.empty());
	EXPECT_FALSE(p.link_as_target);
}

TEST(FilePalette, ABrokenEscapePoisonsToo) {
	EXPECT_FALSE(ls_colors_only(set("di=34\\")).live);   // '\' the grammar cannot finish
	EXPECT_FALSE(ls_colors_only(set("di=34:ln=^!")).live);  // '^' with no caret control
	EXPECT_FALSE(ls_colors_only(set("*.tar")).live);     // extension with no '='
}

TEST(FilePalette, SetEmptySlotIsNotUnset) {
	const palette& p = ls_colors_only(set("ec=:mi="));
	// `ec=` is SET-EMPTY: non-null data, zero size - it suppresses the
	// lc+rs+rc fallback where UNSET `ec` (the default) would take it.
	EXPECT_NE(p.seq(color_kind::end).data(), nullptr);
	EXPECT_TRUE(p.seq(color_kind::end).empty());
	EXPECT_NE(p.seq(color_kind::missing).data(), nullptr);
	// And the built-in `ec` really is unset, so the distinction is observable.
	EXPECT_EQ(defaults().seq(color_kind::end).data(), nullptr);
}

TEST(FilePalette, SequenceColorsIsIsColored) {
	EXPECT_FALSE(sequence_colors({}));
	EXPECT_FALSE(sequence_colors(""));
	EXPECT_FALSE(sequence_colors("0"));
	EXPECT_FALSE(sequence_colors("00"));
	EXPECT_TRUE(sequence_colors("01"));   // not all zeros
	EXPECT_TRUE(sequence_colors("000"));  // three bytes is past the reset spelling
	EXPECT_TRUE(sequence_colors("34"));
}

// --- the escape grammar -----------------------------------------------------

TEST(FilePalette, EscapeGrammarOctalHexMnemonicsCaret) {
	const palette& p = ls_colors_only(
		set("di=\\033[35m:ln=\\x1b*:so=\\e\\^:pi=a\\nb:bd=^A:cd=^?:ex=\\_\\?:st=\\141"));
	EXPECT_EQ(p.seq(color_kind::dir), "\033[35m");
	EXPECT_EQ(p.seq(color_kind::link), "\033*");
	EXPECT_EQ(p.seq(color_kind::sock), "\033^");  // `\e` escape, `\^` a literal caret
	EXPECT_EQ(p.seq(color_kind::fifo), "a\nb");
	EXPECT_EQ(p.seq(color_kind::block), "\001");     // ^A
	EXPECT_EQ(p.seq(color_kind::character), "\177"); // ^?
	EXPECT_EQ(p.seq(color_kind::exec), " \177");     // \_ is space, \? is delete
	EXPECT_EQ(p.seq(color_kind::sticky), "a");       // \141 octal
}

TEST(FilePalette, OctalAccumulatorWrapsIntoAByte) {
	// As many octal digits as follow, wrapping in byte arithmetic - ls.c's
	// `char num` shape, kept bit for bit.
	const palette& p = ls_colors_only(set("di=\\400"));  // 0400 & 0xFF == 0
	ASSERT_EQ(p.seq(color_kind::dir).size(), 1u);
	EXPECT_EQ(p.seq(color_kind::dir)[0], '\0');
}

TEST(FilePalette, HexWithNoDigitsStillWritesTheZeroByte) {
	const palette& p = ls_colors_only(set("di=\\xg"));  // no hex digit after \x
	ASSERT_EQ(p.seq(color_kind::dir).size(), 2u);
	EXPECT_EQ(p.seq(color_kind::dir)[0], '\0');
	EXPECT_EQ(p.seq(color_kind::dir)[1], 'g');
}

TEST(FilePalette, EscapedEqualsInsideAnExtensionName) {
	// `\x3d` is '=' - the one way to put an equals sign in an extension name,
	// where a raw '=' would end the token (equals_end mode).
	const palette& p = ls_colors_only(set("*.c\\x3dx=35"));
	ASSERT_EQ(p.exts.size(), 1u);
	EXPECT_EQ(p.exts[0].ext, ".c=x");
	EXPECT_EQ(p.exts[0].seq, "35");
	ASSERT_NE(p.match_extension("file.c=x"), nullptr);
	EXPECT_EQ(p.match_extension("file.c=x")->seq, "35");
}

// --- extension matching rules ----------------------------------------------

TEST(FilePalette, LaterDefinitionsWin) {
	const palette& p = ls_colors_only(set("*.tar=01;31:*.tar=35"));
	ASSERT_NE(p.match_extension("x.tar"), nullptr);
	EXPECT_EQ(p.match_extension("x.tar")->seq, "35");
}

TEST(FilePalette, ExtensionMatchIsAsciiCaseInsensitiveByDefault) {
	const palette& p = ls_colors_only(set("*.jpg=35"));
	ASSERT_NE(p.match_extension("photo.JPG"), nullptr);
	EXPECT_EQ(p.match_extension("photo.JPG")->seq, "35");
	// A multibyte extension folds nothing - ASCII case only.
	EXPECT_EQ(p.match_extension("photo.jpgX"), nullptr);
}

TEST(FilePalette, TwoCasesWithDifferentSequencesMatchExactly) {
	// ls.c's postprocess: same length, case-insensitively equal, DIFFERENT
	// sequences - each matches its own case only, and a third spelling matches
	// neither.
	const palette& p = ls_colors_only(set("*.tar=01;31:*.TAR=01;33"));
	ASSERT_NE(p.match_extension("x.tar"), nullptr);
	EXPECT_EQ(p.match_extension("x.tar")->seq, "01;31");
	ASSERT_NE(p.match_extension("X.TAR"), nullptr);
	EXPECT_EQ(p.match_extension("X.TAR")->seq, "01;33");
	EXPECT_EQ(p.match_extension("x.TaR"), nullptr);
}

TEST(FilePalette, TwoCasesWithTheSameSequenceStayCaseInsensitive) {
	const palette& p = ls_colors_only(set("*.tar=35:*.TAR=35"));
	ASSERT_NE(p.match_extension("x.TaR"), nullptr);
	EXPECT_EQ(p.match_extension("x.TaR")->seq, "35");
}

TEST(FilePalette, TheSuffixNeverOutrunsTheName) {
	const palette& p = ls_colors_only(set("*.tar=35"));
	EXPECT_EQ(p.match_extension("tar"), nullptr);  // shorter than ".tar"
	ASSERT_NE(p.match_extension(".tar"), nullptr); // exactly the suffix
}

// --- LSCOLORS ---------------------------------------------------------------

TEST(FilePalette, LscolorsPairsFillTheSameSlots) {
	// 'E' bold blue fg, 'x' default bg -> "1;34"; position two 'G' bold cyan.
	const palette& p = lscolors_only(set("ExGxcxdxbxegedabagacad"));
	EXPECT_EQ(p.from, source::lscolors);
	EXPECT_TRUE(p.live);
	EXPECT_EQ(p.seq(color_kind::dir), "1;34");
	EXPECT_EQ(p.seq(color_kind::link), "1;36");
	EXPECT_EQ(p.seq(color_kind::sock), "32");            // c = green fg
	EXPECT_EQ(p.seq(color_kind::setuid), "30;41");       // ab: black on red
	EXPECT_EQ(p.seq(color_kind::sticky_other_writable), "30;42");  // ac
	EXPECT_EQ(p.seq(color_kind::other_writable), "30;43");         // ad
}

TEST(FilePalette, LscolorsShortStringFallsBackPerPosition) {
	// parsecolors' recovery: `Ex` recolours directories and the other ten
	// positions keep BSD's own defcolors pairs - here the symlink's `fx`.
	const palette& p = lscolors_only(set("Ex"));
	EXPECT_EQ(p.seq(color_kind::dir), "1;34");
	EXPECT_EQ(p.seq(color_kind::link), "35");  // defcolors position 2: 'f' = magenta
	EXPECT_EQ(p.seq(color_kind::exec), "31");  // defcolors position 5: 'b' = red
}

TEST(FilePalette, LscolorsJunkAndLegacyDigitsRecoverQuietly) {
	// '?' reads as 'x' (terminal default); a legacy digit still names its
	// index; nothing poisons - live stays true.
	const palette& p = lscolors_only(set("?4fxcxdxbxegedabagacad"));
	EXPECT_TRUE(p.live);
	EXPECT_EQ(p.seq(color_kind::dir), "44");  // fg junk dropped, bg '4' = blue
}

TEST(FilePalette, LscolorsFullyDefaultPairLeavesTheSlotUnset) {
	// `xx` writes no sequence at all - UNSET rather than set-empty, which is
	// what keeps an xx setuid slot from eating the exec classification.
	const palette& p = lscolors_only(set("xxfxcxdxbxegedabagacad"));
	EXPECT_EQ(p.seq(color_kind::dir).data(), nullptr);
	EXPECT_FALSE(p.colored(color_kind::dir));
}

TEST(FilePalette, LscolorsDarkensTheGnuOnlySlots) {
	// BSD's grammar has no fi/or/mi/ex-tension entries - the GNU defaults for
	// those go dark rather than leak into a palette written in another grammar,
	// while the machinery slots keep the defaults that write ANY palette.
	const palette& p = lscolors_only(set("Ex"));
	EXPECT_EQ(p.seq(color_kind::orphan).data(), nullptr);
	EXPECT_EQ(p.seq(color_kind::missing).data(), nullptr);
	EXPECT_TRUE(p.exts.empty());
	EXPECT_FALSE(p.link_as_target);
	EXPECT_EQ(p.seq(color_kind::left), "\033[");
	EXPECT_EQ(p.seq(color_kind::right), "m");
	EXPECT_EQ(p.seq(color_kind::reset), "0");
}

// --- the cache --------------------------------------------------------------

TEST(FilePalette, AHitIsTheSameObjectAndDoesNotReparse) {
	const palette& first = resolve(set("di=35:*.tar=31"), kUnset, set("xterm"), kUnset);
	const char* buf_before = first.buf.data();
	const palette& second = resolve(set("di=35:*.tar=31"), kUnset, set("xterm"), kUnset);
	// Same object, same buffer bytes: nothing was re-parsed, nothing moved
	// under the views - the property a Tab press relies on.
	EXPECT_EQ(&first, &second);
	EXPECT_EQ(second.buf.data(), buf_before);
	EXPECT_EQ(second.seq(color_kind::dir), "35");
}

TEST(FilePalette, AChangedArgumentReResolves) {
	const palette& before = resolve(set("di=35"), kUnset, set("xterm"), kUnset);
	EXPECT_EQ(before.seq(color_kind::dir), "35");
	const palette& after = resolve(set("di=36"), kUnset, set("xterm"), kUnset);
	EXPECT_EQ(after.seq(color_kind::dir), "36");
}

TEST(FilePalette, SetEmptyAndUnsetAreDifferentCacheKeys) {
	// The key is bytes AND set-ness: LS_COLORS unset and LS_COLORS='' resolve
	// to the same palette content, but they are different questions and the
	// cache must not answer one with the other's entry when LSCOLORS differs
	// beneath them.
	const palette& with = resolve(set(""), set("Fx"), set("xterm"), kUnset);
	EXPECT_EQ(with.from, source::lscolors);
	const palette& without = resolve(kUnset, kUnset, set("xterm"), kUnset);
	EXPECT_EQ(without.from, source::defaults);
	const palette& again = resolve(set(""), set("Fx"), set("xterm"), kUnset);
	EXPECT_EQ(again.from, source::lscolors);
	EXPECT_EQ(again.seq(color_kind::dir), "1;35");
}

TEST(FilePalette, DefaultsIsALivePaletteWithTheBuiltInTable) {
	const palette& d = defaults();
	EXPECT_TRUE(d.live);
	EXPECT_EQ(d.from, source::defaults);
	EXPECT_EQ(d.seq(color_kind::dir), "01;34");
	EXPECT_EQ(d.seq(color_kind::clear_line), "\033[K");
	EXPECT_TRUE(d.exts.empty());
	// And it is a stable object - the one a caller may point at before any
	// resolution has happened.
	EXPECT_EQ(&defaults(), &d);
}

} // namespace
