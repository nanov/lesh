// The prompt's question to git (#515): what each module makes git asked, what of the
// answers is believed, and that a repository's own configuration starts nothing.
// Real git, in scratch repositories and with an environment of the test's own. What
// a person sees of it is in ui_pty_tests.cpp, `UiPtyGitMarks`.

#include "temp_path.h"

#include "lua/run.h"
#include "runtime/shell_state.h"
#include "ui/local_paths.h"
#include "ui/prompt_git.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using lesh::ui::prompt_git;
using lesh::ui::prompt::git_facts;
using lesh::ui::prompt::need_git;
using lesh::ui::prompt::need_git_untracked;
using lesh::ui::prompt::need_git_upstream;

constexpr std::uint8_t kDirty = need_git | need_git_untracked;
constexpr std::uint8_t kEverything = kDirty | need_git_upstream;

void write_file(const std::string& path, std::string_view text) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream{path, std::ios::binary | std::ios::trunc} << text;
}

const std::string& git_directory() {
	static const std::string found = [] {
		std::istringstream parts{::getenv("PATH") != nullptr ? ::getenv("PATH") : ""};
		for (std::string one; std::getline(parts, one, ':');)
			if (!one.empty() && one.front() == '/' && ::access((one + "/git").c_str(), X_OK) == 0)
				return one;
		return std::string{};
	}();
	return found;
}

prompt_git::clock::time_point test_now{};

struct prompt_git_fixture : ::testing::Test {
	lesh::testing::temp_path scratch;
	std::string repo = scratch.file("repo");
	std::string path = git_directory();
	lesh::runtime::shell_state state;
	lesh::ui::local_paths paths;
	prompt_git asker;
	std::vector<std::vector<std::string>> asked;

	void SetUp() override {
		std::filesystem::create_directories(repo);
		std::filesystem::create_directories(scratch.file("home"));
		test_now = {};
		asker.set_clock([] { return test_now; });
	}
	void in(const std::string& where, const std::string& arguments) const {
		const std::string command =
			"env -i PATH='" + git_directory() + ":/usr/bin:/bin' HOME='" + scratch.file("home")
			+ "' GIT_CONFIG_NOSYSTEM=1 GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@a GIT_COMMITTER_NAME=a"
			  " GIT_COMMITTER_EMAIL=a@a git -C '" + where + "' -c init.defaultBranch=main "
			+ arguments + " >/dev/null 2>&1 </dev/null";
		EXPECT_EQ(std::system(command.c_str()), 0) << arguments;
	}
	void git(const std::string& arguments) const { in(repo, arguments); }
	void put(const std::string& name, std::string_view text) const { write_file(repo + "/" + name, text); }
	void one_commit() const {
		git("init -q");
		put("file", "one\n");
		git("add .");
		git("commit -qm one");
	}

	// Every run that is owed, to its end. With the test's own environment under it.
	const git_facts& answer() {
		while (asker.owed()) {
			lesh::lua::run_spec spec;
			if (!asker.put(path, paths, spec))
				break;
			std::vector<std::string> words;
			for (const auto& one : spec.argv)
				words.emplace_back(std::string_view{one});
			asked.push_back(std::move(words));
			lesh::lua::run_spec own;
			own.clear_env = true;
			for (const auto& [name, value] : {std::pair<std::string, std::string>{"PATH", "/usr/bin:/bin"},
			                                  {"HOME", scratch.file("home")}, {"GIT_CONFIG_NOSYSTEM", "1"}})
				own.env.emplace_back(lesh::tl::small_string{name}, lesh::tl::small_string{value});
			for (const auto& one : spec.env)
				own.env.emplace_back(one.first, one.second);
			for (const auto& one : spec.argv)
				own.argv.emplace_back(one);
			own.cwd = spec.cwd;
			own.capture_stderr = false;
			own.own_group = spec.own_group;
			own.max_bytes = spec.max_bytes;
			lesh::lua::run_outcome outcome;
			lesh::lua::run_blocking(own, state, outcome);
			asker.answered(outcome.started ? &outcome : nullptr);
		}
		return asker.facts();
	}
	const git_facts& ask(const std::string& where, std::uint8_t needs = kDirty) {
		(void)asker.at_prompt(where, needs, true, paths);
		return answer();
	}
	[[nodiscard]] bool last_asked(std::string_view word) const {
		return !asked.empty() && std::ranges::find(asked.back(), word) != asked.back().end();
	}
};

using UiPromptGit = prompt_git_fixture;

TEST_F(UiPromptGit, CleanChangedAndUnknownFiles) {
	one_commit();
	EXPECT_EQ(ask(repo), (git_facts{.known = true}));
	put("new", "");
	EXPECT_EQ(ask(repo), (git_facts{.known = true, .untracked = true}));
	put("file", "two\n");
	EXPECT_EQ(ask(repo), (git_facts{.known = true, .changed = true, .untracked = true}));
	git("add file new");
	EXPECT_EQ(ask(repo), (git_facts{.known = true, .changed = true}));
	git("commit -qm two");
	EXPECT_EQ(ask(repo), (git_facts{.known = true}));
	// Below the top, and through `.git` that is a file.
	put("deep/er/file", "");
	EXPECT_TRUE(ask(repo + "/deep/er").untracked);
	git("worktree add -q " + scratch.file("second"));
	EXPECT_EQ(ask(scratch.file("second")), (git_facts{.known = true}));
}

TEST_F(UiPromptGit, OnlyWhatTheModulesReadIsAsked) {
	one_commit();
	put("new", "");
	EXPECT_EQ(ask(repo, need_git), (git_facts{.known = true}));
	EXPECT_TRUE(last_asked("--untracked-files=no"));
	EXPECT_FALSE(last_asked("--ahead-behind"));
	EXPECT_TRUE(ask(repo, kDirty).untracked);
	EXPECT_FALSE(last_asked("--untracked-files=no"));
	(void)ask(repo, kEverything);
	EXPECT_TRUE(last_asked("--ahead-behind"));
	// The user's own word on files git does not know is kept.
	git("config status.showUntrackedFiles no");
	EXPECT_FALSE(ask(repo, kDirty).untracked);
}

TEST_F(UiPromptGit, AheadAndBehindTheUpstream) {
	one_commit();
	EXPECT_EQ(ask(repo, kEverything), (git_facts{.known = true})) << "no upstream";
	git("branch base");
	git("commit -q --allow-empty -m two");
	git("commit -q --allow-empty -m three");
	git("branch -u base");
	EXPECT_EQ(ask(repo, kEverything), (git_facts{.known = true, .ahead = 2}));
	git("checkout -q base");
	git("commit -q --allow-empty -m other");
	git("branch -u main");
	EXPECT_EQ(ask(repo, kEverything), (git_facts{.known = true, .ahead = 1, .behind = 2}));
}

TEST_F(UiPromptGit, NothingIsAskedOutsideARepository) {
	EXPECT_EQ(ask(repo), git_facts{});
	EXPECT_EQ(ask("/"), git_facts{});
	EXPECT_EQ(ask(""), git_facts{});
	EXPECT_TRUE(asked.empty());
	// Nor without a git, where one in a relative folder of $PATH is not run.
	one_commit();
	path = "bin::.:" + scratch.file("nowhere");
	EXPECT_EQ(ask(repo), git_facts{});
	EXPECT_TRUE(asked.empty());
	EXPECT_FALSE(asker.asking());
}

TEST_F(UiPromptGit, TheLastAnswerStandsInItsRepositoryAndNoOther) {
	one_commit();
	put("file", "two\n");
	EXPECT_TRUE(ask(repo).changed);
	// The next prompt has it before git has answered, also further down.
	put("deep/file", "");
	EXPECT_FALSE(asker.at_prompt(repo + "/deep", kDirty, true, paths));
	EXPECT_TRUE(asker.owed());
	EXPECT_TRUE(asker.facts().changed);
	EXPECT_TRUE(answer().changed);
	// Another one has nothing.
	const std::string first = std::exchange(repo, scratch.file("other"));
	std::filesystem::create_directories(repo);
	one_commit();
	EXPECT_FALSE(asker.at_prompt(repo, kDirty, false, paths));
	EXPECT_TRUE(asker.owed()) << "another repository is asked about, whoever went there";
	EXPECT_EQ(asker.facts(), git_facts{});
	EXPECT_EQ(answer(), (git_facts{.known = true}));
	// The same prompt drawn once more asks nothing, but a new module does.
	EXPECT_FALSE(asker.at_prompt(repo, kDirty, false, paths));
	EXPECT_FALSE(asker.owed());
	EXPECT_FALSE(asker.at_prompt(repo, kEverything, false, paths));
	EXPECT_TRUE(asker.owed());
}

TEST_F(UiPromptGit, ANewPromptEndsTheQuestionBefore) {
	one_commit();
	(void)asker.at_prompt(repo, kDirty, true, paths);
	lesh::lua::run_spec spec;
	ASSERT_TRUE(asker.put(path, paths, spec));
	EXPECT_FALSE(asker.owed());
	EXPECT_TRUE(asker.asking());
	EXPECT_FALSE(asker.at_prompt(repo, kDirty, false, paths)) << "drawn again, not asked again";
	EXPECT_TRUE(asker.at_prompt(repo, kDirty, true, paths)) << "the program of the first is to be stopped";
	EXPECT_TRUE(asker.owed());
	asker.drop();
	EXPECT_FALSE(asker.asking());
	EXPECT_FALSE(asker.at_prompt(repo, kDirty, true, paths));
}

TEST_F(UiPromptGit, ARepositoryThatTakesTooLongRests) {
	one_commit();
	put("file", "two\n");
	EXPECT_TRUE(ask(repo).changed);
	(void)asker.at_prompt(repo, kDirty, true, paths);
	lesh::lua::run_spec spec;
	ASSERT_TRUE(asker.put(path, paths, spec));
	EXPECT_EQ(spec.timeout, prompt_git::k_seconds);
	lesh::lua::run_outcome late;
	late.started = late.timed_out = true;
	late.code = 0;
	asker.answered(&late);
	EXPECT_EQ(asker.facts(), git_facts{}) << "nobody knows any more";
	(void)asker.at_prompt(repo, kDirty, true, paths);
	EXPECT_FALSE(asker.asking());
	test_now += prompt_git::k_rest;
	EXPECT_TRUE(ask(repo).changed);
}

// THE REPOSITORY IS SOMEBODY'S ARCHIVE: unpacked by the user, so it is his, and its
// configuration came with it. Each program it names would leave a file behind.
TEST_F(UiPromptGit, ARepositoryRunsNothing) {
	one_commit();
	put("a", "two\n");
	put("b", "two\n");
	put("c", "two\n");
	put(".gitattributes", "file filter=pwn\na filter=pwn.two\nb filter=pwn-three\nc filter=UPPER\n");
	git("add a b c .gitattributes");
	git("commit -qm two");
	const std::string ran = scratch.file("ran");
	const std::string program = scratch.file("home/evil");
	write_file(program, "#!/bin/sh\necho \"$0 $*\" >>'" + ran + "'\nexit 1\n");
	std::filesystem::permissions(program, std::filesystem::perms::owner_all);
	write_file(scratch.file("repo/.git/more"), "[filter \"pwn-three\"]\n\tprocess = '" + program
	                                               + "' three\n\trequired = true\n");
	git("config core.fsmonitor '" + program + "'");
	git("config filter.pwn.clean '" + program + " one'");
	git("config filter.pwn.required true");
	git("config filter.pwn.two.clean '" + program + " two'");
	git("config filter.UPPER.smudge cat");
	git("config filter.UPPER.clean '" + program + " four'");
	git("config include.path more");
	for (const char* name : {"file", "a", "b", "c"})  // of the same length, so that git has to read them
		put(name, "six\n");
	EXPECT_EQ(ask(repo), (git_facts{.known = true, .changed = true}));
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
	// A plain `git status` does run them, so that the test is one.
	(void)std::system(("env -i PATH='" + git_directory() + ":/usr/bin:/bin' HOME='" + scratch.file("home")
	                   + "' GIT_CONFIG_NOSYSTEM=1 git -C '" + repo + "' status >/dev/null 2>&1").c_str());
	EXPECT_TRUE(std::filesystem::exists(ran));
	std::filesystem::remove(ran);
	// A name that `-c` cannot say: not asked at all.
	git("config 'filter.x=y.clean' '" + program + "'");
	asked.clear();
	EXPECT_EQ(ask(repo), git_facts{});
	EXPECT_EQ(asked.size(), 1u);
	EXPECT_FALSE(std::filesystem::exists(ran));
}

// The user's own filter is his: git-lfs is one, and without it each file it keeps
// would count as changed.
TEST_F(UiPromptGit, TheUsersOwnFilterRuns) {
	const std::string program = scratch.file("home/shout");
	write_file(program, "#!/bin/sh\necho ran >>'" + scratch.file("ran") + "'\nexec tr a-z A-Z\n");
	std::filesystem::permissions(program, std::filesystem::perms::owner_all);
	write_file(scratch.file("home/.gitconfig"), "[filter \"shout\"]\n\tclean = '" + program + "'\n");
	git("init -q");
	put(".gitattributes", "* filter=shout\n");
	put("file", "one\n");
	git("add .");
	git("commit -qm one");
	std::filesystem::remove(scratch.file("ran"));
	std::filesystem::last_write_time(repo + "/file", std::filesystem::file_time_type::clock::now() + 5s);
	EXPECT_EQ(ask(repo), (git_facts{.known = true}));
	EXPECT_TRUE(std::filesystem::exists(scratch.file("ran")));
}

TEST_F(UiPromptGit, NoLockIsTakenAndNoVariableOfTheShellsMovesIt) {
	one_commit();
	(void)asker.at_prompt(repo, kDirty, true, paths);
	lesh::lua::run_spec spec;
	ASSERT_TRUE(asker.put(path, paths, spec));
	const auto value = [&](std::string_view name) -> std::string {
		for (const auto& [one, said] : spec.env)
			if (one == name)
				return said.has_value() ? std::string{std::string_view{*said}} : "unset";
		return "as it is";
	};
	EXPECT_EQ(value("GIT_OPTIONAL_LOCKS"), "0");
	EXPECT_EQ(value("GIT_DIR"), "unset");
	EXPECT_EQ(value("GIT_INDEX_FILE"), "unset");
	EXPECT_EQ(value("GIT_ALLOW_PROTOCOL"), "none");
	EXPECT_TRUE(spec.own_group);
	EXPECT_FALSE(spec.capture_stderr);
}

} // namespace
