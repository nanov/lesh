// The words zsh's `insert-last-word` and `copy-prev-shell-word` take (#418).
// Each answer is what zsh 5.9 has in $BUFFER for the same line, but for the two
// marked ones.

#include "ui/word_actions.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace {

std::string of_history(std::string_view entry, std::int64_t count = 1) {
	lesh::tl::small_string out{"-"};
	return lesh::ui::history_word(entry, count, out) ? std::string{out.view()} : "<none>";
}

// `^` in the text is the cursor.
std::string before(std::string text, std::int64_t count = 1) {
	const std::size_t cursor = text.rfind('^');
	text.erase(cursor, 1);
	lesh::tl::small_string out;
	return lesh::ui::previous_shell_word(text, cursor, count, out) ? std::string{out.view()}
	                                                               : "<none>";
}

} // namespace

TEST(UiWordActions, TheLastWordOfACommandIsTheShellsWord) {
	EXPECT_EQ(of_history("true one two"), "two");
	EXPECT_EQ(of_history("true \"a b\" $x"), "$x");
	EXPECT_EQ(of_history("true x 'c d'"), "'c d'");
	EXPECT_EQ(of_history("true $(date +%s)"), "$(date +%s)");
	EXPECT_EQ(of_history("true x; true y"), "y");
	EXPECT_EQ(of_history("true hi &"), "&") << "an operator is a word";
	EXPECT_EQ(of_history("true a|cat"), "cat");
	EXPECT_EQ(of_history("true > f"), "f");
	EXPECT_EQ(of_history("true a  "), "a");
	EXPECT_EQ(of_history("true \"x\ny\" z"), "z");
	EXPECT_EQ(of_history(""), "<none>");
}

TEST(UiWordActions, ACountTakesAnotherWord) {
	constexpr std::string_view line = "true \"x\ny\" z";
	EXPECT_EQ(of_history(line, 2), "\"x\ny\"");
	EXPECT_EQ(of_history(line, 3), "true");
	EXPECT_EQ(of_history(line, 4), "<none>");
	EXPECT_EQ(of_history(line, 0), "true");
	EXPECT_EQ(of_history(line, -1), "\"x\ny\"");
	EXPECT_EQ(of_history(line, -3), "<none>");
	EXPECT_EQ(of_history(line, INT64_MIN), "<none>");
	EXPECT_EQ(of_history(line, INT64_MAX), "<none>");
}

TEST(UiWordActions, ThePreviousShellWordIsTheOneBeforeTheCursor) {
	EXPECT_EQ(before("echo \"a b\" c^"), "c");
	EXPECT_EQ(before("echo \"a b\"^"), "\"a b\"");
	EXPECT_EQ(before("echo ab ^"), "ab");
	EXPECT_EQ(before("ab^  cd"), "ab");
	EXPECT_EQ(before("ab ^cd"), "ab");
	EXPECT_EQ(before("ab c^d"), "ab") << "inside a word, the one before it";
	EXPECT_EQ(before("ab cd ^ef"), "cd");
	EXPECT_EQ(before("a^b"), "ab") << "inside the first, that one";
	EXPECT_EQ(before("^a b"), "a");
	EXPECT_EQ(before("a $(x y)^"), "$(x y)");
	EXPECT_EQ(before("a; b^"), "b");
	EXPECT_EQ(before("ab;^"), "ab");
	EXPECT_EQ(before("ab |^"), "ab");
	EXPECT_EQ(before("^"), "<none>");
	EXPECT_EQ(before("  ^"), "<none>");
	// zsh says `ab` here, and `b c` with the quote lost.
	EXPECT_EQ(before("ab>f^"), "f");
	EXPECT_EQ(before("a \"b c^"), "\"b c");
}

TEST(UiWordActions, ACountGoesFurtherBack) {
	EXPECT_EQ(before("ab 'c d' $(e f)^", 2), "'c d'");
	EXPECT_EQ(before("ab cd^", 3), "<none>");
	EXPECT_EQ(before("ab cd^", 0), "<none>");
}
