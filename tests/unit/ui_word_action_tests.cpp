// The words zsh's `insert-last-word` and `copy-prev-shell-word` take (#418).
// Each answer is what zsh 5.9 has in $BUFFER for the same line, but for the two
// marked ones.

#include "ui/directory_trail.h"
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

// The line after the key, `^` for the cursor on both sides.
std::string sudo(std::string text, std::string_view editor = "", std::string_view alias = "") {
	std::size_t cursor = text.rfind('^');
	text.erase(cursor, 1);
	lesh::tl::small_string out;
	lesh::ui::toggle_sudo(text, editor, alias, out, cursor);
	std::string got{out.view()};
	return got.insert(cursor, "^");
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
	// zsh says `ab` here, but `fo` for `ab>fo` and `cd` for `ab|cd`: it counts one
	// character too few, and loses a word of one letter. And it says `b c` for the
	// last one, with the quote lost.
	EXPECT_EQ(before("ab>f^"), "f");
	EXPECT_EQ(before("ab>fo^"), "fo");
	EXPECT_EQ(before("ab|c^"), "c");
	EXPECT_EQ(before("a \"b c^"), "\"b c");
}

TEST(UiWordActions, ACountGoesFurtherBack) {
	EXPECT_EQ(before("ab 'c d' $(e f)^", 2), "'c d'");
	EXPECT_EQ(before("ab cd^", 3), "<none>");
	EXPECT_EQ(before("ab cd^", 0), "<none>");
}

TEST(UiWordActions, SudoGoesBeforeTheLineAndAwayAgain) {
	EXPECT_EQ(sudo("apt install x^"), "sudo apt install x^");
	EXPECT_EQ(sudo("sudo apt install x^"), "apt install x^");
	EXPECT_EQ(sudo("apt ins^tall"), "sudo apt ins^tall");
	EXPECT_EQ(sudo("sudo apt ins^tall"), "apt ins^tall");
	EXPECT_EQ(sudo("^ls"), "sudo ^ls");
	EXPECT_EQ(sudo("su^do ls"), "^ls") << "the cursor was in what went";
	EXPECT_EQ(sudo("  ls^"), "  sudo ls^") << "a blank keeps a line out of the history";
	EXPECT_EQ(sudo("  sudo ls^"), "  ls^");
	EXPECT_EQ(sudo("sudo^"), "^");
	EXPECT_EQ(sudo("sudoku^"), "sudo sudoku^");
	EXPECT_EQ(sudo("a\nb^"), "sudo a\nb^");
}

TEST(UiWordActions, SudoOfAnEditorEditsAsRootAndComesBack) {
	EXPECT_EQ(sudo("vim /etc/hosts^", "vim"), "sudo -e /etc/hosts^");
	EXPECT_EQ(sudo("sudo -e /etc/hosts^", "vim"), "vim /etc/hosts^");
	EXPECT_EQ(sudo("sudo -e /etc/hosts^"), "/etc/hosts^");
	EXPECT_EQ(sudo("vim f^", "/usr/bin/vim -p"), "sudo -e f^");
	EXPECT_EQ(sudo("/opt/vim f^", "/usr/bin/vim"), "sudo /opt/vim f^") << "another vim";
	EXPECT_EQ(sudo("sudo -e f^", "code --wait"), "code --wait f^");
	EXPECT_EQ(sudo("v f^", "vim", "vim -p"), "sudo -e f^") << "an alias of the editor";
	EXPECT_EQ(sudo("$EDITOR f^", "vim"), "sudo -e f^");
	EXPECT_EQ(sudo("vim^", "vim"), "sudo vim^") << "no file to edit";
	EXPECT_EQ(sudo("vi f^", "vim"), "sudo vi f^");
	EXPECT_EQ(sudo("ls f^", "vim", ""), "sudo ls f^");
}

// #539: a step back is a step forward from there, and a move of one's own forgets it.
TEST(UiDirectoryTrail, GoesBackAndForward) {
	using lesh::ui::directory_trail;
	using step = directory_trail::step;
	directory_trail trail;
	EXPECT_FALSE(trail.has(step::back));
	EXPECT_TRUE(trail.take(step::back).empty());
	trail.settle();
	std::string here = "/0";
	const auto go = [&](const std::string& to) {
		trail.moved_from(here);
		here = to;
	};
	const auto press = [&](step way) {
		const std::string to{trail.take(way).view()};
		if (!to.empty())
			go(to);
		trail.settle();
		return here;
	};
	go("/1");
	go("/2");
	EXPECT_EQ(press(step::back), "/1");
	EXPECT_EQ(press(step::back), "/0");
	EXPECT_EQ(press(step::back), "/0") << "nowhere to go";
	EXPECT_EQ(press(step::forward), "/1");
	go("/3");
	EXPECT_FALSE(trail.has(step::forward));
	EXPECT_EQ(press(step::back), "/1");
	// One that is gone: the `cd` fails, and the next press goes past it.
	(void)trail.take(step::back);
	trail.settle();
	EXPECT_FALSE(trail.has(step::back));
	for (int i = 0; i < 100; ++i)
		go("/" + std::to_string(i));
	int back = 0;
	for (; trail.has(step::back); ++back)
		(void)press(step::back);
	EXPECT_EQ(back, 30);
}
