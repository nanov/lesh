#include "substrate/shell_name.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

using namespace std::literals;
namespace name = lesh::shell_name;

// #499. Where a name starts and ends, as zsh's itype_end answers it under a
// UTF-8 locale, and what posixidentifiers leaves of it.

namespace {

// posixidentifiers on, for one test.
struct posix_names {
	std::uint64_t options = 1;
	name::ascii_switch before = name::ascii_only;
	posix_names() { name::ascii_only = {&options, 1}; }
	~posix_names() { name::ascii_only = before; }
};

// The text in a buffer of its own size, so ASan sees a read past its end.
std::size_t end_of(std::string_view text, std::size_t at = 0) {
	const std::string exact{text};
	const auto buffer = std::make_unique<char[]>(exact.size());
	exact.copy(buffer.get(), exact.size());
	return name::end({buffer.get(), exact.size()}, at);
}

} // namespace

TEST(ShellName, AsciiNamesAreAsPosixHasThem) {
	EXPECT_TRUE(name::is("a"));
	EXPECT_TRUE(name::is("_"));
	EXPECT_TRUE(name::is("_a9Z"));
	EXPECT_FALSE(name::is(""));
	EXPECT_FALSE(name::is("9a"));
	EXPECT_FALSE(name::is("a-b"));
	EXPECT_TRUE(name::is_run("9a"));
	EXPECT_TRUE(name::is_run(""));
	EXPECT_EQ(end_of("abc=1"), 3u);
	EXPECT_EQ(end_of("abc"), 3u);
	EXPECT_EQ(end_of("=abc", 1), 4u);
	EXPECT_EQ(end_of("abc", 3), 3u);
	EXPECT_EQ(end_of(""), 0u);
	EXPECT_FALSE(name::starts("abc", 3));
	EXPECT_EQ(name::take("$ab1-", 1), 4u);
	EXPECT_EQ(name::take("1a"), 0u);
	EXPECT_EQ(name::take("a", 1), 1u);
	EXPECT_TRUE(name::is_ascii("_a9"));
	EXPECT_FALSE(name::is_ascii("9a"));
	EXPECT_FALSE(name::is_ascii("ä"));
	EXPECT_FALSE(name::is_ascii(""));
	EXPECT_FALSE(name::goes_on("abc", 3));
}

TEST(ShellName, LettersAndDigitsOfEveryScriptCountAndMayComeFirst) {
	for (const std::string_view one : {"größe"sv, "ä"sv, "ß"sv, "名"sv, "あ"sv, "한글"sv, "٣"sv, "a٣"sv,
	                                   "ª"sv, "µ"sv, "ʰ"sv, "𝐀"sv, "_ä"sv, "Ａ０"sv, "ä1_b"sv}) {
		EXPECT_TRUE(name::is(one)) << one;
		EXPECT_EQ(end_of(one), one.size()) << one;
		EXPECT_EQ(name::take(one), one.size()) << one;
		EXPECT_EQ(name::begin(one, one.size()), 0u) << one;
	}
}

TEST(ShellName, MarksNumbersAndSymbolsDoNot) {
	// U+0301, `²`, `Ⅷ`, `½`, `①`, `€`, `‿`, an emoji.
	for (const std::string_view one : {"\u0301"sv, "²"sv, "Ⅷ"sv, "½"sv, "①"sv, "€"sv, "‿"sv, "😀"sv}) {
		EXPECT_FALSE(name::starts(one)) << one;
		EXPECT_EQ(end_of(one), 0u) << one;
		const std::string after = "aä" + std::string{one};
		EXPECT_EQ(end_of(after), 3u) << one;
		EXPECT_FALSE(name::goes_on(after, 3)) << one;
		EXPECT_EQ(name::begin(after, after.size()), after.size()) << one;
	}
	EXPECT_EQ(end_of("e\u0301"), 1u);  // `é` in two characters
}

TEST(ShellName, BytesThatAreNoCharacterEndAName) {
	// A stray lead, a stray continuation, a cut sequence, overlongs of `/` and
	// `A`, a surrogate, past U+10FFFF.
	for (const std::string_view bad : {"\xe4"sv, "\x9f"sv, "\xe5\x90"sv, "\xf0\x9d\x90"sv, "\xc0\xaf"sv,
	                                   "\xc1\x81"sv, "\xe0\x81\x81"sv, "\xed\xa0\x80"sv, "\xf4\x90\x80\x80"sv,
	                                   "\xff"sv}) {
		EXPECT_FALSE(name::starts(bad));
		EXPECT_FALSE(name::is("a" + std::string{bad}));
		EXPECT_EQ(name::take(bad), 0u);
		EXPECT_EQ(end_of(bad), 0u);
		EXPECT_EQ(end_of("a" + std::string{bad}), 1u);
		EXPECT_EQ(end_of("ä" + std::string{bad} + "b"), 2u);
		const std::string text = "ab" + std::string{bad};
		EXPECT_EQ(name::begin(text, text.size()), text.size());
	}
	EXPECT_EQ(end_of("\xc3"), 0u);       // `ä` cut after its first byte
	EXPECT_EQ(end_of("a\xc3=1"), 1u);
	EXPECT_EQ(end_of("名\xe5\x90"), 3u);
}

TEST(ShellName, ARunIsFoundFromItsEnd) {
	EXPECT_EQ(name::begin("$größe", 8), 1u);
	EXPECT_EQ(name::begin("$aä1", 5), 1u);
	EXPECT_EQ(name::begin("€ä", 5), 3u);
	EXPECT_EQ(name::begin("ä", 0), 0u);
	EXPECT_EQ(name::begin("\x9f\x9f\x9f\x9f\x9f", 5), 5u);
	EXPECT_EQ(name::begin("名\x9f", 4), 4u);
}

TEST(ShellName, PosixidentifiersKeepsNamesAscii) {
	EXPECT_TRUE(name::holds_beyond(U'ä'));
	{
		const posix_names on;
		EXPECT_FALSE(name::holds_beyond(U'ä'));
		EXPECT_FALSE(name::is("ä"));
		EXPECT_EQ(end_of("aä"), 1u);
		EXPECT_EQ(name::begin("aä", 3), 3u);
		EXPECT_TRUE(name::is("a1"));
	}
	EXPECT_TRUE(name::is("ä"));
}
