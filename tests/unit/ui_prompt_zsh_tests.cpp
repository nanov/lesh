// zsh's prompt expansion (#370): runtime/prompt_escapes.h's renderer on facts
// a test chose, so every escape has an exact answer that does not depend on
// the machine, the clock or `$TERM`. tests/spec_zsh_native/prompt.spec holds
// the cases checked against `zsh -f` itself.

#include "runtime/prompt_escapes.h"
#include "runtime/shell_state.h"

#include <gtest/gtest.h>

#include <ctime>
#include <string>
#include <string_view>
#include <vector>

using lesh::runtime::prompt_facts;
using lesh::runtime::prompt_flags;

namespace {

// A machine nobody has: fixed user, host, terminal, clock and directory.
struct fixture {
	std::tm tm{};
	std::vector<std::string> psvar;
	prompt_facts facts;

	fixture() {
		tm.tm_year = 2026 - 1900;
		tm.tm_mon = 2;      // March
		tm.tm_mday = 7;
		tm.tm_hour = 9;
		tm.tm_min = 5;
		tm.tm_sec = 3;
		tm.tm_wday = 6;     // Saturday
		facts.time = &tm;
		facts.nanoseconds = 123456789;
		facts.pwd = "/home/u/src/lesh";
		facts.home = "/home/u";
		facts.user = "u";
		facts.host = "box.example.org";
		facts.tty = "/dev/ttys004";
		facts.script = "lesh";
		facts.file = "lesh";
		facts.euid = 501;
		facts.history = 42;
		facts.shlvl = 2;
		facts.lineno = 7;
		facts.file_line = 7;
		facts.columns = 80;
	}

	void set_psvar(std::vector<std::string> values) {
		psvar = std::move(values);
		facts.psvar_count = static_cast<std::uint32_t>(psvar.size());
		facts.psvar_ctx = &psvar;
		facts.psvar_element = [](const void* ctx, std::uint32_t i) -> std::string_view {
			return (*static_cast<const std::vector<std::string>*>(ctx))[i];
		};
	}

	[[nodiscard]] std::string render(std::string_view text, prompt_flags flags = {}) const {
		lesh::tl::string out;
		lesh::runtime::render_prompt(text, facts, flags, out);
		return std::string{out.view()};
	}
};

} // namespace

TEST(UiPromptZsh, PathsContractHomeAndCountComponents) {
	const fixture f;
	EXPECT_EQ(f.render("%~|%/|%d"), "~/src/lesh|/home/u/src/lesh|/home/u/src/lesh");
	EXPECT_EQ(f.render("%c|%.|%C|%0c"), "lesh|lesh|lesh|lesh");
	EXPECT_EQ(f.render("%2~|%3~|%4~|%9~"), "src/lesh|~/src/lesh|~/src/lesh|~/src/lesh");
	EXPECT_EQ(f.render("%2/|%-1/|%-2/|%-1~|%-2~"), "src/lesh|/home|/home/u|~|~/src");
}

TEST(UiPromptZsh, HomeContractsOnlyAtAComponentBoundary) {
	fixture f;
	f.facts.pwd = "/home/user2";
	EXPECT_EQ(f.render("%~"), "/home/user2");
	f.facts.pwd = "/home/u";
	EXPECT_EQ(f.render("%~|%c|%C"), "~|~|u");
	f.facts.home = "/";
	EXPECT_EQ(f.render("%~"), "/home/u");
	f.facts.pwd = "/";
	EXPECT_EQ(f.render("%~|%/|%c|%2/"), "/|/|/|/");
}

TEST(UiPromptZsh, UserHostTerminalAndPrivilege) {
	fixture f;
	EXPECT_EQ(f.render("%n@%m:%M:%2m:%-1m"), "u@box:box.example.org:box.example:org");
	EXPECT_EQ(f.render("%l|%y"), "s004|ttys004");
	f.facts.tty = "/dev/pts/3";
	EXPECT_EQ(f.render("%l|%y"), "pts/3|pts/3");
	f.facts.tty = "";
	EXPECT_EQ(f.render("%l|%y"), "()|()");
	EXPECT_EQ(f.render("%#"), "%");
	f.facts.euid = 0;
	EXPECT_EQ(f.render("%#"), "#");
}

TEST(UiPromptZsh, TheShellsNumbers) {
	fixture f;
	f.facts.status = 3;
	f.facts.jobs = 2;
	EXPECT_EQ(f.render("%?|%j|%L|%h|%!|%i|%I|%N|%x|%e"), "3|2|2|42|42|7|7|lesh|lesh|0");
}

TEST(UiPromptZsh, TheClock) {
	const fixture f;
	EXPECT_EQ(f.render("%T|%*|%t|%@"), "9:05|9:05:03| 9:05AM| 9:05AM");
	EXPECT_EQ(f.render("%w|%W|%D"), "Sat 7|03/07/26|26-03-07");
	EXPECT_EQ(f.render("%D{%Y-%m-%d %H:%M:%S}"), "2026-03-07 09:05:03");
	// `%6.` rounds, as zsh does (#347).
	EXPECT_EQ(f.render("%D{%f|%K|%L|%-H|%-m|%.|%3.|%6.|%N|%%}"),
	          "7|9|9|9|3|123|123|123457|123456789|%");
	EXPECT_EQ(f.render("%D{}"), "");
}

TEST(UiPromptZsh, ColoursAreXtermSgr) {
	const fixture f;
	EXPECT_EQ(f.render("%F{red}a%f"), "\x1b[31ma\x1b[39m");
	EXPECT_EQ(f.render("%K{blue}a%k"), "\x1b[44ma\x1b[49m");
	EXPECT_EQ(f.render("%F{3}%F{9}%F{123}%K{8}"), "\x1b[33m\x1b[91m\x1b[38;5;123m\x1b[100m");
	EXPECT_EQ(f.render("%F{#ff8000}%K{#0f0}"), "\x1b[38;2;255;128;0m\x1b[48;2;0;255;0m");
	EXPECT_EQ(f.render("%2F%5K%F"), "\x1b[32m\x1b[45m\x1b[30m");
	// What zsh does not know is the default colour.
	EXPECT_EQ(f.render("%F{RED}%F{default}%F{256}%F{#12}"), "\x1b[39m\x1b[39m\x1b[39m\x1b[39m");
}

TEST(UiPromptZsh, AttributesAndClearing) {
	const fixture f;
	EXPECT_EQ(f.render("%B%b%U%u%S%s%E"),
	          "\x1b[1m\x1b[0m\x1b[4m\x1b[24m\x1b[7m\x1b[27m\x1b[K");
	// `%b` resets, and sets again what the other escapes have on (#486).
	EXPECT_EQ(f.render("%F{red}%K{4}%S%U%Ba%bb"),
	          "\x1b[31m\x1b[44m\x1b[7m\x1b[4m\x1b[1m\x1b[7m\x1b[4m\x1b[31m\x1b[44ma"
	          "\x1b[0m\x1b[7m\x1b[4m\x1b[31m\x1b[44mb");
	EXPECT_EQ(f.render("%Ba%Ub%uc"), "\x1b[1ma\x1b[4mb\x1b[24m\x1b[1mc");
	EXPECT_EQ(f.render("%F{red}%f%U%u%Ba%bb"), "\x1b[31m\x1b[39m\x1b[4m\x1b[24m\x1b[1ma\x1b[0mb");
}

TEST(UiPromptZsh, LiteralsAndZeroWidthMarkers) {
	const fixture f;
	EXPECT_EQ(f.render("100%%|%)|%{\x1b]0;t\a%}x%G|%Q|a%"), "100%|)|\x1b]0;t\ax||a");
}

TEST(UiPromptZsh, TernaryConditions) {
	fixture f;
	f.facts.status = 1;
	EXPECT_EQ(f.render("%(?.ok.bad)|%(1?.one.no)|%1(?.one.no)"), "bad|one|one");
	EXPECT_EQ(f.render("%(j.a.b)%(1j.a.b)%(L.a.b)%(2L.a.b)%(3L.a.b)"), "abaab");
	EXPECT_EQ(f.render("%(#.a.b)%(501#.a.b)%(!.a.b)"), "bab");
	// /home/u/src/lesh: `~/src/lesh` is three elements, the absolute path four.
	EXPECT_EQ(f.render("%(3~.a.b)%(4~.a.b)%(3c.a.b)%(4/.a.b)%(5/.a.b)%(4C.a.b)"), "abaaba");
	EXPECT_EQ(f.render("%(5t.a.b)%(9T.a.b)%(7d.a.b)%(2D.a.b)%(6w.a.b)%(0w.a.b)"), "aaaaab");
	EXPECT_EQ(f.render("%(_.a.b)%(1_.a.b)%(x.a.b)|"), "ab|");
	// Separators other than `.`, a `)` as text, and nesting.
	EXPECT_EQ(f.render("%(?,a,b)%(1?/x)y/z)%(1?.%(1j.j.nj).z)"), "bx)ynj");
	// An unterminated branch runs to the end.
	f.facts.status = 0;
	EXPECT_EQ(f.render("<%(?.a)>"), "<a)>");
}

TEST(UiPromptZsh, TheLineWidthCondition) {
	const fixture f;
	EXPECT_EQ(f.render("abc%(3l.y.n)%(5l.y.n)"), "abcyn");
	EXPECT_EQ(f.render("ab\nc%(1l.y.n)%(3l.y.n)"), "ab\ncyn");
	EXPECT_EQ(f.render("%(-80l.y.n)a%(-80l.y.n)"), "ya" "n");
}

TEST(UiPromptZsh, Psvar) {
	fixture f;
	EXPECT_EQ(f.render("[%v]%(v.a.b)%(1v.a.b)"), "[]ab");
	f.set_psvar({"x", "", "z"});
	EXPECT_EQ(f.render("%v|%2v|%3v|%4v|%-1v"), "x||z||z");
	EXPECT_EQ(f.render("%(3v.a.b)%(4v.a.b)%(1V.a.b)%(2V.a.b)"), "abab");
}

TEST(UiPromptZsh, TruncationGovernsTheRestOfItsLevel) {
	const fixture f;
	EXPECT_EQ(f.render("%5<..<abcdefgh"), "..fgh");
	EXPECT_EQ(f.render("%5>..>abcdefgh"), "abc..");
	EXPECT_EQ(f.render("%10<..<short"), "short");
	EXPECT_EQ(f.render("x%5<..<abcdefgh%<<ijk"), "x..fghijk");
	EXPECT_EQ(f.render("%[5<..]abcdefgh|%5[>..]abcdefgh"), "..gh|abc..");
	// Through a ternary at its level, and a separate one inside a branch.
	EXPECT_EQ(f.render("%4>.>abc%(?.defgh.no)ijk"), "abc.");
	EXPECT_EQ(f.render("%4>.>a%(?.%2>!>bcdef.no)ijk"), "ab!.");
	// A path, the case it exists for.
	EXPECT_EQ(f.render("%8<...<%~"), ".../lesh");
}

TEST(UiPromptZsh, TruncationCountsColumnsAndKeepsEscapes) {
	const fixture f;
	// Two columns each: four columns hold the marker and one character.
	EXPECT_EQ(f.render("%4<><\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"), ">\xe8\xaa\x9e");
	EXPECT_EQ(f.render("%4>.>\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"), "\xe6\x97\xa5.");
	EXPECT_EQ(f.render("%3>.>%F{red}abcd%f"), "\x1b[31mab.\x1b[39m");
}

TEST(UiPromptZsh, PromptPercentOffLeavesTheTextAlone) {
	const fixture f;
	EXPECT_EQ(f.render("%~ %#", prompt_flags{false, false}), "%~ %#");
}

TEST(UiPromptZsh, PromptBangIsTheHistoryNumber) {
	const fixture f;
	EXPECT_EQ(f.render("!|!!|%!", prompt_flags{true, true}), "42|!|42");
	EXPECT_EQ(f.render("! %%", prompt_flags{false, true}), "42 %%");
	EXPECT_EQ(f.render("!", prompt_flags{true, false}), "!");
}

TEST(UiPromptZsh, TheShellsFactsReachTheRenderer) {
	lesh::runtime::shell_state state;
	ASSERT_TRUE(state.set("PWD", "/tmp/x"));
	ASSERT_TRUE(state.set("HOME", "/tmp"));
	ASSERT_TRUE(state.set("USERNAME", "who"));
	ASSERT_TRUE(state.set("SHLVL", "4"));
	state.set_last_status(5);
	state.set_history_event(9);
	lesh::tl::string out;
	lesh::runtime::expand_prompt(state, "%~ %n %L %? %h %j", lesh::runtime::prompt_expansion::full,
	                             out);
	EXPECT_EQ(out.view(), "~/x who 4 5 9 0");
}
