// Abbreviations (#383): the table, the builtin `abbr` and `lesh.abbr`. Where one expands
// is asked in ui_pty_tests.cpp, against what fish does.

#include "leshnici/leshnici.h"
#include "leshper/state.h"
#include "leshtl/arena.h"
#include "lua/check.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/abbreviations.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"
#include "ui/completion.h"
#include "ui/shell_state_knowledge.h"

#include "interactive_signal_guard.h"
#include "leshtl_print.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using lesh::runtime::abbreviation;
using lesh::runtime::abbreviation_table;
using lesh::runtime::shell_state;

abbreviation row(std::string_view name, std::string_view text, std::initializer_list<const char*> commands = {},
                 bool anywhere = false) {
	abbreviation one;
	one.name.assign(name);
	one.text.assign(text);
	for (const char* const command : commands)
		one.commands.emplace_back(command);
	one.anywhere = anywhere || commands.size() != 0;
	return one;
}

TEST(AbbreviationTable, TheLastThatFitsIsTaken) {
	abbreviation_table table;
	const auto found = [&](std::string_view word, bool names_command, std::string_view command = {}) {
		const abbreviation* const one = table.match(word, names_command, command);
		return one == nullptr ? std::string{"-"} : std::string{one->text};
	};
	table.add(row("co", "plain"));
	table.add(row("co", "checkout", {"git"}));
	table.add(row("co", "commit", {"hg", "jj"}));
	EXPECT_EQ(found("co", true), "plain");
	EXPECT_EQ(found("co", false, "git"), "checkout");
	EXPECT_EQ(found("co", false, "jj"), "commit");
	EXPECT_EQ(found("co", false, "ls"), "-");
	EXPECT_EQ(found("co", false), "-");
	EXPECT_EQ(found("c", true) + found("coo", true) + found("", true), "---");
	table.add(row("co", "any", {}, true));
	EXPECT_EQ(table.rows().size(), 3u) << "one with the same commands takes the other's place";
	EXPECT_EQ(found("co", false, "git"), "any");
	table.add(row("co", "checkout", {"git"}));
	EXPECT_EQ(found("co", false, "git"), "checkout");
	EXPECT_EQ(found("co", true), "any");
	// An empty command is "no command yet".
	table.add(row("no", "first", {""}));
	EXPECT_EQ(found("no", true) + found("no", false, "ls"), "first-");
	EXPECT_TRUE(table.has("no"));
	EXPECT_TRUE(table.erase_all("co"));
	EXPECT_FALSE(table.erase_all("co"));
	EXPECT_EQ(table.rows().size(), 1u);
}

class Abbreviations : public ::testing::Test {
protected:
	const lesh::testing::interactive_disposition_guard signals;
	const lesh::testing::working_directory_guard back;
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};

	void SetUp() override {
		lua.set_reporting(false);
		shell.set_interactive(true);
		shell.mutable_opts().leshnici = true;
		lesh::leshnici::install_builtins(shell);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }
	std::string error_of(std::string_view code) {
		return run(code) ? "<no error>" : std::string{lua.last_error()};
	}
	// What `code` writes on both, and its status when it is not 0.
	std::string sh(const std::string& code) {
		::testing::internal::CaptureStdout();
		::testing::internal::CaptureStderr();
		const int status = executor.run_input(code);
		std::fflush(stdout);
		std::string out = ::testing::internal::GetCapturedStdout();
		out += ::testing::internal::GetCapturedStderr();
		// Not where in the line it was.
		for (std::size_t at = 0; (at = out.find("lesh:1:", at)) != std::string::npos; ++at)
			out.erase(at + 5, out.find(' ', at) - at - 5);
		return status == 0 ? out : out + "=" + std::to_string(status);
	}
	// All of them, a line each as `abbr` prints them.
	std::string all() { return sh("abbr"); }
	void config(std::string_view code) const {
		std::filesystem::create_directories(dir.file("config/lesh"));
		std::ofstream{dir.file("config/lesh/init.lua")} << code;
	}
	int reload() {
		lesh::tl::small_string error;
		return lua.reload(error, false);
	}
};

// --- the builtin ------------------------------------------------------------------

TEST_F(Abbreviations, ThereIsNoTableUntilOneIsDefined) {
	EXPECT_EQ(shell.abbreviations(), nullptr);
	EXPECT_EQ(sh("abbr; abbr -l; abbr -s"), "");
	EXPECT_EQ(sh("abbr -q gco") + sh("abbr -e gco") + sh("abbr --rename a b"), "=1=4lesh: abbr: a: no such abbreviation\n=1");
	EXPECT_EQ(shell.abbreviations(), nullptr);
	EXPECT_EQ(sh("abbr -a gco git checkout"), "");
	ASSERT_NE(shell.abbreviations(), nullptr);
	EXPECT_EQ(sh("abbr -e gco"), "");
	EXPECT_EQ(shell.abbreviations(), nullptr);
}

// What each leaves, as fish 4.9.3 has it.
TEST_F(Abbreviations, WhatIsDefinedIsShownInAWayThatCanBeReadBack) {
	EXPECT_EQ(sh("abbr -a gco git checkout\n"
	             "abbr e1 emacs -nw\n"  // an option behind the text is text
	             "abbr -ag e2 'z  y' --command git\n"
	             "abbr L --position anywhere --set-cursor '% | less'\n"
	             "abbr --add -c git --command=hg --set-cursor=X -- -C \"it's X\"\n"
	             "abbr -pcommand x -- -c y\n"
	             "abbr 'a=b;c' $'1\\n2'\n"
	             "abbr e ''\n"), "");
	const std::string shown = "abbr -a -- gco 'git checkout'\n"
	                          "abbr -a -- e1 'emacs -nw'\n"
	                          "abbr -a -- e2 'z  y --command git'\n"
	                          "abbr -a --position anywhere --set-cursor=% -- L '% | less'\n"
	                          "abbr -a --position anywhere --command git --command hg --set-cursor=X -- -C 'it'\\''s X'\n"
	                          "abbr -a -- x '-c y'\n"
	                          "abbr -a -- 'a=b;c' $'1\\n2'\n"
	                          "abbr -a -- e ''\n";
	const std::string all_of_them = all();
	EXPECT_EQ(sh("abbr --list"), "gco\ne1\ne2\nL\n-C\nx\na=b;c\ne\n");
	EXPECT_EQ(sh("x=$(abbr); for n in $(abbr -l); do abbr -e -- $n; done; abbr -e -c git -c hg -- -C; abbr; eval \"$x\"; [ \"$x\" = \"$(abbr -s)\" ]"), "")
		<< all();
	EXPECT_EQ(all(), all_of_them);
	EXPECT_NE(all_of_them.find("abbr -a -- gco 'git checkout'\nabbr -a -- e1 'emacs -nw'\n"), std::string::npos)
		<< all_of_them << "\nnot\n" << shown;
}

TEST_F(Abbreviations, OneIsToldByItsNameAndItsCommands) {
	EXPECT_EQ(sh("abbr co plain; abbr -c git co checkout; abbr co again"), "");
	EXPECT_EQ(sh("abbr -l"), "co\n");
	EXPECT_EQ(sh("abbr -e -c hg co"), "=4");
	EXPECT_EQ(sh("abbr -e co"), "");
	EXPECT_EQ(sh("abbr -q nothere co"), "") << "one of them is enough";
	EXPECT_EQ(sh("abbr -e co"), "=4") << "the one left is git's";
	EXPECT_EQ(sh("abbr --rename -c git co ck; abbr -q co || abbr -q ck"), "");
	EXPECT_EQ(sh("abbr a 1; abbr b 2; abbr --rename a b"), "lesh: abbr: b: there is one of that name\n=2");
	EXPECT_EQ(sh("abbr -e a b; abbr -e -c git ck; abbr"), "");
}

TEST_F(Abbreviations, AWrongUseSaysSoAndChangesNothing) {
	for (const auto& [words, says] : std::initializer_list<std::pair<std::string, std::string>>{
			 {"foo", "--add wants a name and a text"},
			 {"-a", "--add wants a name and a text"},
			 {"-a '' x", ": a name cannot be empty"},
			 {"-a 'a b' x", "a b: a name cannot have blanks in it"},
			 {"-a --position=here a b", "--position is command or anywhere, not here"},
			 {"-a -p command -c git a b", "--command and --position command cannot go together"},
			 {"-a --set-cursor= a b", "--set-cursor=MARKER wants a marker"},
			 {"-e --set-cursor a", "--set-cursor goes with --add"},
			 {"-a -e a", "--add and --erase cannot go together"},
			 {"-l a", "--list takes no name"},
			 {"--rename a", "--rename wants the old name and the new one"},
			 {"-c", "--command wants an argument"},
			 {"-Z a b", "unknown option -Z"},
			 {"--nope a b", "unknown option --nope"},
			 {"--regex x a b", "--regex is not there yet"},
			 {"-a a -f fn", "--function is not there yet"}})
		EXPECT_EQ(sh("abbr " + words), "lesh: abbr: " + says + "\n=2") << words;
	EXPECT_EQ(sh("abbr -e; abbr -q"), "=1");
	EXPECT_EQ(shell.abbreviations(), nullptr);
}

TEST_F(Abbreviations, AFunctionOfTheUsersAndAnotherPresetHaveNoneOfIt) {
	EXPECT_EQ(sh("abbr() { echo mine $1; }; abbr x; unfunction abbr; alias abbr='echo his'\nabbr x\nunalias abbr"),
	          "mine x\nhis x\n");
	EXPECT_EQ(sh("abbr k 'v'; (abbr -e k; abbr j w; abbr -l); abbr -l"), "j\nk\n");
	EXPECT_NE(sh("emulate sh; abbr x y").find("not found"), std::string::npos);
}

TEST_F(Abbreviations, TheEditorSeesOneAsAnAlias) {
	ASSERT_EQ(sh("abbr zq 'git checkout'; abbr -p anywhere zq2 $'any\\e where'; abbr -c git zq3 of-git; function zq3() { :; }"), "");
	const lesh::ui::shell_state_knowledge knowledge{shell};
	using lesh::ui::command_kind;
	EXPECT_EQ(knowledge.classify("zq"), command_kind::alias);
	EXPECT_EQ(knowledge.classify("zq2"), command_kind::alias);
	EXPECT_EQ(knowledge.classify("zq3"), command_kind::function);
	// Tab has them with what they stand for, and puts nothing behind one.
	const lesh::ui::shell_completer completer{&knowledge};
	lesh::ui::completion_result result;
	completer.complete(lesh::ui::completion_query{"zq", 2}, result);
	ASSERT_EQ(result.candidates.size(), 3u);
	const auto described = [&](std::size_t i) {
		return std::string{result.descriptions.view().substr(result.candidates[i].description_at(),
		                                                     result.candidates[i].description_length())};
	};
	EXPECT_EQ(result.candidates[0].text, "zq");
	EXPECT_EQ(result.candidates[0].kind, lesh::leshper::pager_kind::plain);
	EXPECT_EQ(described(0), "git checkout");
	EXPECT_EQ(described(1), "any  where") << "no escape sequence";
	EXPECT_EQ(result.candidates[2].kind, lesh::leshper::pager_kind::word) << "the function";
}

// --- lesh.abbr --------------------------------------------------------------------

TEST_F(Abbreviations, LuaDefinesReadsAndRemoves) {
	ASSERT_TRUE(run("lesh.abbr{ gco = 'git checkout' }\n"
	                "lesh.abbr.L = { '% | less', position = 'anywhere', cursor = '%' }\n"
	                "lesh.abbr.co = { 'checkout', command = 'git' }\n"
	                "lesh.abbr.up = { 'update', command = { 'brew', 'npm' } }\n"
	                "lesh.abbr['a;b'] = { 'plain', position = 'command' }")) << lua.last_error();
	EXPECT_EQ(sh("abbr -l"), "gco\nL\nco\nup\na;b\n");
	EXPECT_NE(all().find("--command brew --command npm"), std::string::npos) << all();
	ASSERT_TRUE(run("local a = lesh.abbr\nassert(a.gco == 'git checkout' and a['a;b'] == 'plain' and a.none == nil)\n"
	                "assert(a.L[1] == '% | less' and a.L.position == 'anywhere' and a.L.cursor == '%' and a.L.command == nil)\n"
	                "assert(a.co[1] == 'checkout' and a.co.command == 'git' and a.co.position == nil)\n"
	                "assert(a.up.command[1] == 'brew' and a.up.command[2] == 'npm')\n"
	                "for _, name in ipairs{ 'gco', 'L', 'co', 'up' } do a[name] = a[name] end\n"
	                "a.co = nil; a{ L = false, up = false }")) << lua.last_error();
	EXPECT_EQ(sh("abbr -l"), "a;b\ngco\n");
	ASSERT_TRUE(run("lesh.abbr['a;b'] = false; lesh.abbr.gco = nil"));
	EXPECT_EQ(shell.abbreviations(), nullptr);
}

TEST_F(Abbreviations, LuaChecksAllOfATableFirst) {
	for (const auto& [code, says] : std::initializer_list<std::pair<std::string, std::string>>{
			 {"lesh.abbr{ 'gco' }", "an abbreviation is named by a string, not a number, as in lesh.abbr{"},
			 {"lesh.abbr('gco')", "expected a table, not string"},
			 {"lesh.abbr.gco = 3", "gco must be a string, a table or false, not number"},
			 {"lesh.abbr['a b'] = 'x'", "'a b': a name cannot have blanks in it"},
			 {"lesh.abbr[''] = 'x'", "'': a name cannot be empty"},
			 {"lesh.abbr.x = {}", "x: the text, its first entry, must be a string, not nil"},
			 {"lesh.abbr.x = 'a\\0b'", "x: the text has a NUL byte in it"},
			 {"lesh.abbr.x = { 'a', 'b' }", "x takes 'position', 'command' and 'cursor' besides the text, not a second one"},
			 {"lesh.abbr.x = { 'a', where = 1 }", "besides the text, not where"},
			 {"lesh.abbr.x = { 'a', position = 'here' }", "x: position is 'command' or 'anywhere', not 'here'"},
			 {"lesh.abbr.x = { 'a', position = 'command', command = 'git' }", "x: position = 'command' and a command"},
			 {"lesh.abbr.x = { 'a', cursor = '' }", "x: cursor is a marker in the text"},
			 {"lesh.abbr.x = { 'a', command = { 1 } }", "x: a command must be a string, not number"},
			 {"lesh.abbr.x = { 'a', command = {} }", "x: command must be a list of strings, not an empty one"},
			 {"lesh.abbr.x = { 'a', command = { nil, 'git' } }", "x: a command must be a string, not nil"},
			 {"lesh.abbr.x = { 'a', command = { [3] = 'git' } }", "x: command must be a list of strings, without holes"},
			 {"lesh.abbr.x = { 'a', command = { 'git', also = 'hg' } }", "x: command must be a list of strings, without holes"},
			 {"lesh.abbr.x = { 'a', command = { 'git', '' } }", "x: a command cannot be empty"},
			 {"lesh.abbr.x = { 'a', command = '' }", "x: command cannot be empty"}}) {
		EXPECT_NE(error_of("\n" + code).find("t:2: lesh.abbr: "), std::string::npos) << lua.last_error();
		EXPECT_NE(std::string{lua.last_error()}.find(says), std::string::npos) << lua.last_error();
	}
	EXPECT_FALSE(run("lesh.abbr{ good = 'x', bad = 1 }"));
	EXPECT_EQ(shell.abbreviations(), nullptr);
}

TEST_F(Abbreviations, AReloadThatFailsPutsThemBack) {
	config("lesh.abbr{ a = '1', b = { '2', command = 'git' } }");
	ASSERT_TRUE(lua.run_init());
	(void)sh("abbr mine 3");
	const std::string before = sh("abbr | sort");
	config("lesh.abbr{ a = 'new', b = false, c = 'more' }\nerror('no')");
	EXPECT_NE(reload(), 0);
	EXPECT_EQ(sh("abbr | sort"), before);
	config("lesh.abbr{ a = 'new', b = false }");
	EXPECT_EQ(reload(), 0);
	EXPECT_EQ(sh("abbr | sort"), "abbr -a -- a new\nabbr -a -- mine 3\n");
}

TEST_F(Abbreviations, ACheckCountsThem) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	ASSERT_TRUE(run("lesh.abbr{ a = '1', b = '2' }\nlesh.abbr.c = '3'"));
	EXPECT_EQ(counts.summary(), "3 abbreviations");
}

} // namespace
