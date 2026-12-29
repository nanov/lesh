// The alias packs (#519): the table, `lesh.plugins`, and that whatever shows or
// changes aliases takes a pack's for one that was set. Nothing here runs an alias
// but with programs that print their arguments. Tab and the highlighter on a
// terminal are in ui_pty_tests.cpp.

#include "leshnici/leshnici.h"
#include "leshper/state.h"
#include "leshtl/arena.h"
#include "lua/check.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/alias_packs.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/own_functions.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"
#include "ui/shell_state_knowledge.h"

#include "interactive_signal_guard.h"
#include "leshtl_print.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>

namespace {

namespace packs = lesh::runtime::alias_packs;
using lesh::runtime::shell_state;

// --- the table ----------------------------------------------------------------

TEST(AliasPacks, EveryRowIsFoundByItsNameAndNoOtherWordIs) {
	std::string_view before;
	std::size_t counted[packs::kPacks]{};
	for (std::size_t i = 0; i < packs::rows(); ++i) {
		const packs::row_info one = packs::row(i);
		EXPECT_LT(before, one.name) << "sorted, and no name twice";
		before = one.name;
		EXPECT_EQ(packs::find(one.name), i) << one.name;
		EXPECT_TRUE(packs::may_have(packs::letters_of(static_cast<packs::pack_set>(1u << one.pack)), one.name));
		EXPECT_TRUE(packs::owns(one.text));
		++counted[one.pack];
		for (const std::string& near : {std::string{one.name} + "~", "~" + std::string{one.name},
		                                std::string{one.name.substr(0, one.name.size() - 1)} + "\x01"})
			EXPECT_EQ(packs::find(near), packs::kNone) << near;
	}
	for (std::size_t p = 0; p < packs::kPacks; ++p) {
		EXPECT_EQ(packs::pack(p).aliases, counted[p]);
		EXPECT_EQ(packs::pack_named(packs::pack(p).name), p);
	}
	for (const std::string_view word : {"", "git", "ls", "zz", "a", "gitgitgitgitgitg", "gitgitgitgitgitgitgit"})
		EXPECT_EQ(packs::find(word), packs::kNone) << word;
	EXPECT_EQ(packs::pack_named("gi"), packs::kNone);
	EXPECT_FALSE(packs::may_have(0, "gst"));
	EXPECT_FALSE(packs::may_have(packs::kLetters, ""));
	for (const std::string_view word : {"./x", "/bin/ls", "'gst'", "true", "echo"})
		EXPECT_FALSE(packs::may_have(packs::kLetters, word)) << word;
	EXPECT_FALSE(packs::owns(""));
}

TEST(AliasPacks, EveryTextIsACommandAndNoNameHidesABuiltin) {
	const std::set<std::string_view> functions{"git_current_branch", "git_main_branch", "git_develop_branch"};
	for (std::size_t i = 0; i < packs::rows(); ++i) {
		const packs::row_info one = packs::row(i);
		SCOPED_TRACE(std::string{one.name} + "=" + std::string{one.text});
		lesh::tl::buffer_pool pool{1024 * 64};
		const shell_state zsh;
		EXPECT_FALSE(lesh::syntax::parse(pool, one.text, &zsh).has_errors());
		EXPECT_EQ(lesh::runtime::classify_builtin(one.name), lesh::runtime::builtin_kind::none);
		EXPECT_FALSE(lesh::syntax::is_reserved_word(one.name));
		EXPECT_NE(one.text.back(), ' ') << "the next word would be looked up as an alias";
		// What it calls is there, and only a pack that says so calls anything.
		for (std::size_t at = 0; (at = one.text.find("git_", at)) != std::string_view::npos;) {
			const std::string_view name = one.text.substr(at, one.text.find(')', at) - at);
			EXPECT_TRUE(functions.contains(name)) << name;
			EXPECT_FALSE(lesh::runtime::own_function_text(name).empty()) << name;
			EXPECT_TRUE(packs::pack(one.pack).wants_functions);
			at += name.size();
		}
	}
}

// AN ALIAS THAT DESTROYS WORK is known by name: a new one has to be put here, by
// somebody who has asked what its users expect.
TEST(AliasPacks, WhatDestroysWorkIsNoSurprise) {
	const std::set<std::string_view> known{
		"gbD", "gbgD", "gpf!", "gpf", "gpsupf", "grhh", "groh", "gpristine", "gwipe", "gstc",
		"drm!", "npmF"};
	for (std::size_t i = 0; i < packs::rows(); ++i) {
		const packs::row_info one = packs::row(i);
		const bool destroys = one.text.contains("--force") || one.text.contains("--hard")
		                   || one.text.contains("stash clear") || one.text.contains("--volumes");
		EXPECT_EQ(destroys, known.contains(one.name)) << one.name << "=" << one.text;
	}
	for (const std::string_view asks : {"dipru", "dvprune"})
		EXPECT_FALSE(packs::row(packs::find(asks)).text.contains("force"));
	EXPECT_TRUE(packs::row(packs::find("gpf")).text.contains("--force-with-lease"));
}

TEST(AliasPacks, TheReferenceHasEveryOne) {
	std::ifstream file{LESH_LUA_SOURCE_DIR "/../../docs/lua/reference.md"};
	const std::string reference{std::istreambuf_iterator<char>{file}, {}};
	for (std::size_t i = 0; i < packs::rows(); ++i) {
		const packs::row_info one = packs::row(i);
		std::string text;
		for (const char c : one.text)
			text += c == '|' ? "\\|" : std::string(1, c);
		const std::string head = "### The " + std::string{packs::pack(one.pack).name} + " pack\n";
		const std::size_t from = reference.find(head);
		ASSERT_NE(from, std::string::npos) << head;
		const std::string section = reference.substr(from, reference.find("\n##", from + 3) - from);
		EXPECT_NE(section.find("\n| `" + std::string{one.name} + "` | `" + text + "` |\n"), std::string::npos)
			<< one.name;
	}
}

// --- lesh.plugins ----------------------------------------------------------------

class AliasPacksShell : public ::testing::Test {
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
		std::filesystem::create_directories(dir.file("bin"));
		for (const char* const name : {"git", "docker", "npm", "kubectl", "brew", "g"}) {
			const std::string path = dir.file("bin/" + std::string{name});
			std::ofstream{path} << "#!/bin/sh\nprintf '[%s]' " << name << " \"$@\"; echo\n";
			std::filesystem::permissions(path, std::filesystem::perms::owner_all);
		}
		(void)sh("PATH=" + dir.file("bin") + ":/usr/bin:/bin; unset HOME");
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
		return status == 0 ? out : out + "=" + std::to_string(status);
	}
	[[nodiscard]] std::string alias(std::string_view name) const {
		std::string_view value;
		return shell.lookup_alias(name, value) ? std::string{value} : "<none>";
	}
	void config(std::string_view code) const {
		std::filesystem::create_directories(dir.file("config/lesh"));
		std::ofstream{dir.file("config/lesh/init.lua")} << code;
	}
	int reload() {
		lesh::tl::small_string error;
		return lua.reload(error, false);
	}
};

TEST_F(AliasPacksShell, NothingIsThereUntilAPackIsOn) {
	EXPECT_EQ(alias("gst"), "<none>");
	EXPECT_EQ(sh("alias"), "");
	EXPECT_EQ(shell.extension_builtins().size(), 13u);
	EXPECT_FALSE(lesh::runtime::extension_is_own_function(shell, "git_main_branch"));

	ASSERT_TRUE(run("assert(lesh.plugins{ 'docker' } == nil)")) << lua.last_error();
	EXPECT_EQ(alias("dps"), "docker ps");
	EXPECT_EQ(alias("gst"), "<none>") << "a pack that is off";
	EXPECT_FALSE(lesh::runtime::extension_is_own_function(shell, "git_main_branch"));

	ASSERT_TRUE(run("lesh.plugins{ 'git' }")) << lua.last_error();
	EXPECT_EQ(alias("dps"), "docker ps") << "a second call adds";
	EXPECT_EQ(sh("gst -s 'a b'"), "[git][status][-s][a b]\n");
	EXPECT_EQ(sh("echo x | gst; gp && dps"), "[git][status]\n[git][push]\n[docker][ps]\n");
	EXPECT_TRUE(lesh::runtime::extension_is_own_function(shell, "git_main_branch"));
}

TEST_F(AliasPacksShell, TurningOneOnAllocatesNoAliasAndNoFunction) {
	ASSERT_TRUE(run("lesh.plugins{ 'git', 'docker', 'npm', 'kubectl', 'brew' }")) << lua.last_error();
	EXPECT_FALSE(shell.has_aliases()) << "the user's table";
	EXPECT_TRUE(shell.function_names().empty());
	EXPECT_EQ(sh("gst"), "[git][status]\n");
	EXPECT_FALSE(shell.has_aliases()) << "nor does using one";
	EXPECT_EQ(shell.retired_alias_bodies(), 0u);
}

TEST_F(AliasPacksShell, ExceptLeavesOut) {
	ASSERT_TRUE(run("lesh.plugins{ 'docker', git = { except = { 'g', 'gst' } }, npm = {} }"))
		<< lua.last_error();
	EXPECT_EQ(alias("g"), "<none>");
	EXPECT_EQ(sh("g x"), "[g][x]\n") << "the program of that name";
	EXPECT_EQ(alias("gst"), "<none>");
	EXPECT_EQ(alias("gco"), "git checkout");
	EXPECT_EQ(alias("npmt"), "npm test");
	// The issue's spelling, the pack in the list too; and a later call adds.
	ASSERT_TRUE(run("lesh.plugins{ 'git', git = { except = { 'gco' } } }")) << lua.last_error();
	EXPECT_EQ(alias("gco"), "<none>");
	EXPECT_EQ(alias("gst"), "<none>");
}

TEST_F(AliasPacksShell, TheUsersComeFirstWhicheverLineIsFirst) {
	const std::string users = "lesh.alias.gst = 'git log' lesh.cmd[[gco() { echo mine $1; }]]"
	                          " lesh.cmd[[unalias gp 2>/dev/null]] lesh.alias.gd = false\n"
	                          "lesh.builtin('gl', function() print('built in') end)\n";
	for (const std::string& code : {users + "lesh.plugins{ 'git' }", "lesh.plugins{ 'git' }\n" + users}) {
		SCOPED_TRACE(code);
		ASSERT_TRUE(run(code)) << lua.last_error();
		EXPECT_EQ(alias("gst"), "git log");
		EXPECT_EQ(sh("gco a"), "mine a\n");
		EXPECT_EQ(alias("gp"), "<none>");
		EXPECT_EQ(alias("gd"), "<none>");
		EXPECT_EQ(alias("gl"), "<none>");
		EXPECT_EQ(alias("gb"), "git branch");
		(void)shell.forget_packs();
		shell.clear_aliases();
		(void)sh("unset -f gco");
	}
}

TEST_F(AliasPacksShell, AFunctionIsDefinedUnderTheNameAndGivesItBack) {
	ASSERT_TRUE(run("lesh.plugins{ 'git' }")) << lua.last_error();
	EXPECT_EQ(sh("gst() { echo one; }\ngst"), "one\n");
	EXPECT_EQ(sh("gco () echo two\ngco"), "two\n");
	EXPECT_EQ(sh("function gd { echo three; }\ngd"), "three\n");
	EXPECT_EQ(sh("unset -f gst; unfunction gco gd\ngst; gco; gd"),
	          "[git][status]\n[git][checkout]\n[git][diff]\n");
	// The user's own alias of a name still refuses, as in zsh.
	EXPECT_NE(sh("alias mine=x\nmine() { :; }").find("defining function based on alias"), std::string::npos);
	// `(` alone is no definition.
	EXPECT_EQ(sh("gst (x)").find("defining"), std::string::npos);
}

TEST_F(AliasPacksShell, ErrorsNameTheLineAndWhatThereIs) {
	EXPECT_EQ(error_of("\nlesh.plugins{ 'gti' }"),
	          "t:2: lesh.plugins: no pack 'gti' (did you mean 'git'?)");
	EXPECT_EQ(error_of("lesh.plugins{ nothere = {} }"),
	          "t:1: lesh.plugins: no pack 'nothere'; there are: brew, colored-man-pages, copybuffer, "
	          "dirhistory, docker, docker-compose, git, kubectl, npm, sudo");
	EXPECT_EQ(error_of("lesh.plugins{ npm = { except = { 'npmgg' } } }"),
	          "t:1: lesh.plugins: npm: except: no alias 'npmgg' (did you mean 'npmg'?)");
	// Another pack's alias is none of this one's. No message is longer than a line or two.
	EXPECT_EQ(error_of("lesh.plugins{ git = { except = { 'dcup' } } }"),
	          "t:1: lesh.plugins: git: except: no alias 'dcup' (did you mean 'gcp'?)");
	EXPECT_EQ(error_of("lesh.plugins{ git = { except = { 'nothing' } } }"),
	          "t:1: lesh.plugins: git: except: no alias 'nothing'; `leshper plugins git` lists them");
	for (std::size_t p = 0; p < packs::kPacks; ++p) {
		const std::string error = error_of("lesh.plugins{ ['" + std::string{packs::pack(p).name}
		                                   + "'] = { except = { 'nothing-of-the-sort' } } }");
		EXPECT_LT(error.size(), 200u) << error;
	}
	EXPECT_NE(error_of("lesh.plugins{ git = { exept = {} } }")
	              .find("t:1: lesh.plugins: no field 'exept' (did you mean 'except'?)"), std::string::npos);
	for (const char* const wrong : {"lesh.plugins('git')", "lesh.plugins()", "lesh.plugins{ 1 }",
	                                "lesh.plugins{ {} }", "lesh.plugins{ git = true }",
	                                "lesh.plugins{ git = { 'g' } }", "lesh.plugins{ git = { except = 'g' } }",
	                                "lesh.plugins{ git = { except = { 1 } } }",
	                                "lesh.plugins{ git = { except = { g = true } } }",
	                                "lesh.plugins{ [true] = 'git' }"})
		EXPECT_TRUE(error_of(wrong).starts_with("t:1: lesh.plugins: ")) << wrong << ": " << error_of(wrong);
	// A wrong call changes nothing, whatever in it was right.
	EXPECT_NE(error_of("lesh.plugins{ 'docker', git = { except = { 'gst', 'nosuch' } } }"), "<no error>");
	EXPECT_EQ(alias("dps"), "<none>");
	ASSERT_TRUE(run("lesh.plugins{ 'git' }"));
	EXPECT_EQ(alias("gst"), "git status");
	ASSERT_TRUE(run("lesh.plugins{}")) << lua.last_error();
}

TEST_F(AliasPacksShell, ACheckCountsThem) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	ASSERT_TRUE(run("lesh.plugins{ 'git', 'npm', git = {} }")) << lua.last_error();
	EXPECT_EQ(std::string{counts.summary()}, "2 plugins");
}

// --- whatever shows or changes aliases ---------------------------------------------

TEST_F(AliasPacksShell, IsListedAsIfItWereSet) {
	ASSERT_TRUE(run("lesh.plugins{ 'npm' } lesh.alias{ aa = '1', npmz = '2', npmt = 'mine' }"));
	const std::string all = sh("alias");
	EXPECT_TRUE(all.starts_with("aa=1\nnpmD='npm install --save-dev'\n")) << all;
	EXPECT_NE(all.find("\nnpmt=mine\nnpmz=2\n"), std::string::npos) << all;
	EXPECT_EQ(std::count(all.begin(), all.end(), '\n'), 18 + 2) << "the user's npmt is the pack's no more";
	EXPECT_EQ(sh("alias npmi"), "npmi='npm info'\n");
	EXPECT_EQ(sh("alias -L npmi"), "alias npmi='npm info'\n");
	EXPECT_EQ(sh("alias -r npmi"), "npmi='npm info'\n");
	EXPECT_EQ(sh("alias -g npmi; alias -s npmi"), "=1");
	EXPECT_EQ(sh("alias -m 'npmr*'"), "npmrb='npm run build'\nnpmrd='npm run dev'\n");
	EXPECT_EQ(sh("alias gst"), "=1") << "a pack that is off";
	EXPECT_EQ(sh("which npmi; type npmi; whence npmi; whence -w npmi; command -v npmi"),
	          "npmi: aliased to npm info\nnpmi is an alias for npm info\nnpm info\nnpmi: alias\n"
	          "alias npmi='npm info'\n");
	EXPECT_EQ(sh("print -r -- $aliases[npmi] ${+aliases[npmi]} ${+aliases[gst]} ${#aliases} ${(k)aliases[(I)npmr*]}"),
	          "npm info 1 0 20 npmrb npmrd\n");
	ASSERT_TRUE(run("assert(lesh.alias.npmi == 'npm info' and lesh.alias.gst == nil)")) << lua.last_error();
}

TEST_F(AliasPacksShell, IsTakenAwayAsIfItWereSet) {
	ASSERT_TRUE(run("lesh.plugins{ 'git', 'npm' }"));
	EXPECT_EQ(sh("unalias gst"), "");
	EXPECT_EQ(sh("unalias gst"), "lesh:unalias:1: no such hash table element: gst\n=1");
	EXPECT_EQ(sh("alias gst; gst 2>/dev/null"), "=127");
	EXPECT_EQ(sh("unset 'aliases[gco]'\necho ${+aliases[gco]}"), "0\n");
	EXPECT_EQ(sh("unalias -m 'gcp*'\nalias -m 'gcp*'"), "");
	EXPECT_EQ(sh("unhash -a gd\nalias gd"), "=1");
	ASSERT_TRUE(run("lesh.alias.gb = nil assert(lesh.alias.gb == nil)")) << lua.last_error();
	// One set over a pack's goes with it, as the one table would have it.
	EXPECT_EQ(sh("alias gp=mine\nalias gp\nunalias gp\nalias gp"), "gp=mine\n=1");
	EXPECT_EQ(sh("alias gst='git again'\ngst"), "[git][again]\n");
	EXPECT_EQ(sh("disable -a gl\nalias gl\nenable -a gl\nalias gl"), "gl='git pull'\n");
	EXPECT_EQ(sh("aliases=(only this)\nalias"), "only=this\n");
	ASSERT_TRUE(run("lesh.plugins{ 'docker' }"));
	EXPECT_EQ(sh("unalias -a\nalias; dps 2>/dev/null"), "=127");
	EXPECT_FALSE(shell.pack_is_on(packs::pack_named("docker")));
	EXPECT_FALSE(lesh::runtime::extension_is_own_function(shell, "git_main_branch"));
}

TEST_F(AliasPacksShell, ASubshellKeepsItsChangesToItself) {
	ASSERT_TRUE(run("lesh.plugins{ 'git' }"));
	EXPECT_EQ(sh("x=$(unalias gst gp; alias gst gp || echo gone; alias gco=inner; gst() { echo f; }; unalias -a;"
	             " alias)\necho \"$x\"; alias gst gp gco"),
	          "gone\ngst='git status'\ngp='git push'\ngco='git checkout'\n");
	EXPECT_EQ(sh("( unalias gst; unalias -a )\nalias gst; echo $(gst)"), "gst='git status'\n[git][status]\n");
	EXPECT_TRUE(lesh::runtime::extension_is_own_function(shell, "git_main_branch"));
}

TEST_F(AliasPacksShell, NoaliasesAndQuotesPassItBy) {
	ASSERT_TRUE(run("lesh.plugins{ 'git' }"));
	EXPECT_EQ(sh("\\g x; 'g' y; command g z"), "[g][x]\n[g][y]\n[g][z]\n");
	EXPECT_EQ(sh("setopt noaliases\ng x\nalias g\nsetopt aliases"), "[g][x]\ng=git\n");
}

TEST_F(AliasPacksShell, TheEditorSeesAnAlias) {
	ASSERT_TRUE(run("lesh.plugins{ git = { except = { 'g' } } }"));
	const lesh::ui::shell_state_knowledge knowledge{shell};
	EXPECT_EQ(knowledge.classify("gst"), lesh::ui::command_kind::alias);
	EXPECT_EQ(knowledge.classify("g"), lesh::ui::command_kind::unknown);
	EXPECT_EQ(knowledge.classify("git_main_branch"), lesh::ui::command_kind::builtin);
	lesh::tl::vector<lesh::tl::small_string> names;
	knowledge.enumerate(lesh::ui::name_domain::alias, names);
	EXPECT_NE(std::find(names.begin(), names.end(), std::string_view{"gst"}), names.end());
	EXPECT_EQ(std::find(names.begin(), names.end(), std::string_view{"g"}), names.end());
}

// --- a config loaded again ------------------------------------------------------------

TEST_F(AliasPacksShell, AReloadHasThePacksTheNewConfigNames) {
	(void)sh("unalias gl 2>/dev/null; :");  // the rc file's, which a reload does not read
	config("lesh.plugins{ 'docker', git = { except = { 'g' } } }");
	ASSERT_TRUE(lua.run_init());
	EXPECT_EQ(alias("g") + alias("gl") + alias("gst") + alias("dps"), "<none><none>git statusdocker ps");
	(void)sh("unalias gst");
	config("lesh.plugins{ 'git' }");
	EXPECT_EQ(reload(), 0);
	EXPECT_EQ(alias("dps"), "<none>") << "taken out of the config";
	EXPECT_EQ(alias("g"), "git") << "no longer left out";
	EXPECT_EQ(alias("gst"), "git status") << "as a reload puts back what lesh.alias sets";
	EXPECT_EQ(alias("gl"), "<none>") << "the rc file's unalias stands";
	config("");
	EXPECT_EQ(reload(), 0);
	EXPECT_EQ(sh("alias"), "");
}

TEST_F(AliasPacksShell, AReloadThatFailsChangesNothing) {
	config("lesh.plugins{ 'docker', git = { except = { 'g' } } }");
	ASSERT_TRUE(lua.run_init());
	(void)sh("unalias gst");
	config("lesh.plugins{ 'npm', 'git', git = { except = { 'gp' } } } lesh.alias.gco = 'x' lesh.alias.gd = false\n"
	       "error('no')");
	EXPECT_EQ(reload(), 2);
	EXPECT_EQ(alias("dps") + alias("g") + alias("gst") + alias("npmt"), "docker ps<none><none><none>");
	EXPECT_EQ(alias("gp") + alias("gco") + alias("gd"), "git pushgit checkoutgit diff");
	EXPECT_FALSE(shell.has_aliases()) << "the pack's text did not become the user's alias";
}

// #539: the names without aliases tell their host once, and `unalias -a` is not theirs.
TEST_F(AliasPacksShell, TheHostHearsOfTheNamesWithoutAliases) {
	struct heard {
		int times = 0;
		std::uint16_t was = 0;
	} host;
	shell_state::pack_host calls{&host,
	                             [](void* self, std::uint16_t was) {
		                             ++static_cast<heard*>(self)->times;
		                             static_cast<heard*>(self)->was = was;
	                             },
	                             [](void*, lesh::tl::vector<lesh::tl::string>& into) {
		                             into.emplace_back(std::string_view{"LESS_TERMCAP_md=ours"});
		                             into.emplace_back(std::string_view{"LESS_TERMCAP_us=ours"});
	                             }};
	shell.set_pack_host(&calls);
	ASSERT_TRUE(run("lesh.plugins{ 'git' }")) << lua.last_error();
	EXPECT_EQ(host.times, 0);
	ASSERT_TRUE(run("lesh.plugins{ 'sudo', 'colored-man-pages' }")) << lua.last_error();
	ASSERT_TRUE(run("lesh.plugins{ 'sudo' }")) << lua.last_error();
	EXPECT_EQ(host.times, 1);
	EXPECT_EQ(host.was, 1u << packs::pack_named("git"));
	(void)sh("unalias -a");
	EXPECT_EQ(alias("gst"), "<none>");
	EXPECT_TRUE(shell.pack_is_on(packs::kSudo));
	EXPECT_EQ(host.times, 1);

	// `man`'s environment, in both lanes, and nobody else's.
	for (const char* const name : {"man", "other"}) {
		const std::string path = dir.file("bin/" + std::string{name});
		std::ofstream{path} << "#!/bin/sh\necho \"${LESS_TERMCAP_md-none} ${LESS_TERMCAP_us-none}\"\n";
		std::filesystem::permissions(path, std::filesystem::perms::owner_all);
	}
	for (const bool spawns : {true, false}) {
		shell.set_spawns_without_fork(spawns);
		EXPECT_EQ(sh("man; other; man | cat; echo $(man); (man)"),
		          "ours ours\nnone none\nours ours\nours ours\nours ours\n");
		EXPECT_EQ(sh("LESS_TERMCAP_md=mine man; echo ${LESS_TERMCAP_md-unset}"), "mine ours\nunset\n");
		EXPECT_EQ(sh("man() { echo fn; }; man; unfunction man"), "fn\n");
	}
	(void)shell.forget_packs();
	EXPECT_EQ(host.times, 2);
	EXPECT_EQ(sh("man"), "none none\n");
	shell.set_pack_host(nullptr);
}

// --- leshper plugins ---------------------------------------------------------------------

TEST_F(AliasPacksShell, LeshperListsThem) {
	EXPECT_EQ(sh("leshper plugins").find('*'), std::string::npos);
	ASSERT_TRUE(run("lesh.plugins{ npm = { except = { 'npmt' } } } lesh.alias.npmi = 'mine'"));
	const std::string list = sh("leshper plugins");
	EXPECT_EQ(std::count(list.begin(), list.end(), '\n'), static_cast<long>(packs::kPacks));
	EXPECT_NE(list.find("\n  kubectl            109 aliases  k, and"), std::string::npos) << list;
	EXPECT_NE(list.find("\n* npm                18 aliases   npm: npmR"), std::string::npos) << list;
	const std::string npm = sh("leshper plugins npm");
	EXPECT_EQ(std::count(npm.begin(), npm.end(), '\n'), 18);
	EXPECT_NE(npm.find("\nnpmt   npm test  (left out)\n"), std::string::npos) << npm;
	EXPECT_NE(npm.find("\nnpmi   npm info  (yours of this name wins)\n"), std::string::npos) << npm;
	EXPECT_NE(npm.find("\nnpmg   npm install --global\n"), std::string::npos) << npm;
	EXPECT_NE(sh("leshper plugins git").find("gst        git status\n"), std::string::npos);
	EXPECT_NE(list.find("\n  sudo                            Esc Esc puts"), std::string::npos) << list;
	EXPECT_TRUE(sh("leshper plugins sudo").starts_with("Esc Esc puts sudo")) << sh("leshper plugins sudo");
	EXPECT_EQ(sh("leshper plugins nosuch"),
	          "lesh:1:1: leshper: plugins: no pack 'nosuch'; `leshper plugins` lists them\n=1");
	EXPECT_EQ(sh("leshper plugins git npm"), "lesh:1:1: leshper: plugins: too many operands\n=2");
}

// --- what the git pack calls -----------------------------------------------------------------

TEST_F(AliasPacksShell, TheBranchesAreAskedOfGit) {
	const std::string repo = dir.file("repo");
	const std::string git = "env -i PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin HOME=" + repo
	                        + " git -C " + repo + " -c user.name=a -c user.email=a@b ";
	std::filesystem::create_directories(repo);
	if (std::system(("(" + git + "init -q && " + git + "symbolic-ref HEAD refs/heads/trunk && " + git
	                 + "commit -q --allow-empty -m x) >/dev/null 2>&1").c_str()) != 0)
		GTEST_SKIP() << "no git";
	const auto make = [&](const std::string& what) { return std::system((git + what + " >/dev/null 2>&1").c_str()); };
	ASSERT_TRUE(run("lesh.plugins{ 'git' }"));
	// The real git, and `git` in an alias's place says what it was given.
	(void)sh("HOME=" + repo + " PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin GIT_CEILING_DIRECTORIES="
	         + dir.file("") + "; export HOME PATH GIT_CEILING_DIRECTORIES");
	EXPECT_EQ(sh("(cd " + repo + "; git_current_branch; git_main_branch; git_develop_branch)"),
	          "trunk\ntrunk\ndevelop\n=1");
	ASSERT_EQ(make("branch main"), 0);
	ASSERT_EQ(make("branch development"), 0);
	ASSERT_EQ(make("branch feature/one"), 0);
	EXPECT_EQ(sh("(cd " + repo + "; git_main_branch; git_develop_branch)"), "main\ndevelopment\n");
	EXPECT_EQ(sh("git() { echo \"$@\"; }\ncd " + repo + "\ngcm; ggpush; gswd; gmom; unset -f git"),
	          "checkout main\npush origin trunk\nswitch development\nmerge origin/main\n");
	ASSERT_EQ(make("checkout -q feature/one"), 0);
	EXPECT_EQ(sh("git_current_branch"), "feature/one\n");
	ASSERT_EQ(make("checkout -q --detach"), 0);
	EXPECT_EQ(sh("[[ $(git_current_branch) == $(command git rev-parse --short HEAD) ]] && echo commit"), "commit\n");
	// The user's own of the name.
	EXPECT_EQ(sh("git_main_branch() { echo mine; }\ngit_main_branch"), "mine\n");
	EXPECT_EQ(sh("unset -f git_current_branch; cd " + dir.file("") + "; git_current_branch"), "=128");
}

} // namespace
