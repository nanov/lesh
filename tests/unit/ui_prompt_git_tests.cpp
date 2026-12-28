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

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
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
	lesh::ui::git_stand_ins stand_ins{
		paths, [](const void* self) {
			return lesh::tl::small_string{static_cast<const prompt_git_fixture*>(self)->scratch.file("tmp")};
		}, this};
	prompt_git asker;
	std::function<void(const std::string&)> before_run = [](const std::string&) {};
	std::vector<std::vector<std::string>> asked;

	void SetUp() override {
		std::filesystem::create_directories(repo);
		std::filesystem::create_directories(scratch.file("home"));
		std::filesystem::create_directories(scratch.file("tmp"));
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
			if (!asker.put(path, paths, stand_ins, spec)) {
				asker.answered(nullptr, stand_ins);  // as the session does
				continue;
			}
			std::vector<std::string> words;
			for (const auto& one : spec.argv)
				words.emplace_back(std::string_view{one});
			before_run(std::ranges::find(words, "status") != words.end() ? "status" : "config");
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
			asker.answered(outcome.started ? &outcome : nullptr, stand_ins);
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

// In the directory of the last prompt the repository is looked for behind the frame.
TEST_F(UiPromptGit, ARepositoryThatComesAndGoesWhereTheShellStands) {
	EXPECT_EQ(ask(repo), git_facts{});
	one_commit();
	put("new", "");
	EXPECT_TRUE(ask(repo).untracked);
	std::filesystem::create_directories(repo + "/deep");
	EXPECT_TRUE(ask(repo + "/deep").untracked);
	in(repo + "/deep", "init -q");
	EXPECT_EQ(ask(repo + "/deep"), (git_facts{.known = true}));
	std::filesystem::remove_all(repo + "/deep/.git");
	std::filesystem::remove_all(repo + "/.git");
	EXPECT_EQ(ask(repo + "/deep"), git_facts{});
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
	ASSERT_TRUE(asker.put(path, paths, stand_ins, spec));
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
	ASSERT_TRUE(asker.put(path, paths, stand_ins, spec));
	EXPECT_EQ(spec.timeout, prompt_git::k_seconds);
	lesh::lua::run_outcome late;
	late.started = late.timed_out = true;
	late.code = 0;
	asker.answered(&late, stand_ins);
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
}

// A repository that is written to while it is asked about: a shared folder. Each
// program would leave a file behind.
struct prompt_git_hostile : prompt_git_fixture {
	std::string ran = scratch.file("ran");
	std::string config = scratch.file("repo/.git/config");
	std::string harmless, evil;
	void SetUp() override {
		prompt_git_fixture::SetUp();
		one_commit();
		put(".gitattributes", "file filter=pwn\n");
		git("add .");
		git("commit -qm two");
		const std::string program = scratch.file("home/evil");
		write_file(program, "#!/bin/sh\necho \"$0 $*\" >>'" + ran + "'\nexit 1\n");
		std::filesystem::permissions(program, std::filesystem::perms::owner_all);
		put("file", "six\n");
		git("config core.autocrlf false");
		std::ostringstream text;
		text << std::ifstream{config}.rdbuf();
		// As long as each other, so that only the bytes tell them apart.
		const std::string more = "[filter \"pwn\"]\n\tclean = '" + program + "'\n\trequired = true\n[core]\n\tfsmonitor = '"
		                         + program + "'\n";
		evil = text.str() + more;
		harmless = text.str() + "#" + std::string(more.size() - 2, 'x') + "\n";
		write_file(config, harmless);
	}
	// In place, with the times it had.
	void become(const std::string& text) const {
		struct stat before{};
		ASSERT_EQ(::stat(config.c_str(), &before), 0);
		{ std::fstream{config, std::ios::in | std::ios::out | std::ios::binary} << text; }
#ifdef __APPLE__
		const struct timespec times[2] = {before.st_atimespec, before.st_mtimespec};
#else
		const struct timespec times[2] = {before.st_atim, before.st_mtim};
#endif
		ASSERT_EQ(::utimensat(AT_FDCWD, config.c_str(), times, 0), 0);
	}
	void plain_status_runs_it() const {
		(void)std::system(("env -i PATH='" + git_directory() + ":/usr/bin:/bin' HOME='" + scratch.file("home")
		                   + "' GIT_CONFIG_NOSYSTEM=1 git -C '" + repo + "' status >/dev/null 2>&1").c_str());
		EXPECT_TRUE(std::filesystem::exists(ran)) << "the test tests nothing";
		std::filesystem::remove(ran);
	}
};
using UiPromptGitHostile = prompt_git_hostile;

constexpr git_facts kChanged{.known = true, .changed = true};

TEST_F(UiPromptGitHostile, AConfigurationThatChangesBetweenTwoPrompts) {
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 2u);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 3u) << "one run, for nothing changed";
	become(evil);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 5u) << "of the same size and time, and noticed";
	// A file that was left alone for a while is not read again, but looked at.
	std::this_thread::sleep_for(lesh::ui::git_stand_ins::k_settled + 1100ms);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 7u);
	std::string third = harmless;
	std::ranges::replace(third, 'x', 'y');
	become(third);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 9u) << "its times were set back, but not the inode's";
	become(evil);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 10u) << "the copy made of these bytes is still there";
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
	plain_status_runs_it();
}

TEST_F(UiPromptGitHostile, AConfigurationThatChangesUnderTheQuestion) {
	// Before git is asked for the settings, before the status with a copy made just
	// now, and before one with a copy that was remembered.
	before_run = [&](const std::string&) { become(evil); };
	EXPECT_EQ(ask(repo), kChanged);
	become(harmless);
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
	become(harmless);
	asked.clear();
	before_run = [](const std::string&) {};
	EXPECT_EQ(ask(repo), kChanged);
	before_run = [&](const std::string& run) {
		if (run == "status")
			become(evil);
	};
	become(harmless);
	asked.clear();
	EXPECT_EQ(ask(repo), kChanged);
	EXPECT_EQ(asked.size(), 1u);
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
	plain_status_runs_it();
}

// `filter.x=y.clean`: `git -c` could not say it, and `[` or a quote in a name must not
// end the section in the copy.
TEST_F(UiPromptGitHostile, NamesThatAreHardToSay) {
	const std::string program = scratch.file("home/evil");
	write_file(config, evil + "[filter \"x=y\"]\n\tclean = '" + program
	                       + "'\n[branch \"a\\\"]\\n[filter \\\"pwn\\\"]\"]\n\tremote = \"b\\n[filter \\\"pwn\\\"]\\nclean = "
	                       + program + "\\nrequired\\n#\"\n");
	put(".gitattributes", "file filter=x=y\nother filter=pwn\n");
	put("other", "x");
	git("-c filter.pwn.clean=cat -c filter.pwn.required=false -c core.fsmonitor=false add -N other");
	std::filesystem::remove(ran);
	EXPECT_TRUE(ask(repo).changed);
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
}

TEST_F(UiPromptGitHostile, AWorktreesOwnAndASubmodules) {
	const std::string second = scratch.file("second");
	git("-c core.fsmonitor=false worktree add -q '" + second + "'");
	write_file(second + "/file", "new\n");
	EXPECT_EQ(ask(second), kChanged);
	EXPECT_EQ(ask(second), kChanged);
	EXPECT_EQ(asked.size(), 3u);
	git("config extensions.worktreeConfig true");
	EXPECT_EQ(ask(second), kChanged);
	EXPECT_EQ(asked.size(), 5u);
	// A file that was not there.
	in(second, "config --worktree filter.pwn.clean '" + scratch.file("home/evil") + "'");
	EXPECT_EQ(ask(second), kChanged);
	EXPECT_EQ(asked.size(), 7u);
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();

	git("-c protocol.file.allow=always submodule add -q '" + repo + "' sub");
	git("-c filter.pwn.clean= commit -qm sub");
	const std::string sub = repo + "/sub";
	in(sub, "config filter.pwn.clean '" + scratch.file("home/evil") + "'");
	in(sub, "config core.fsmonitor '" + scratch.file("home/evil") + "'");
	write_file(sub + "/file", "sub\n");
	std::filesystem::remove(ran);
	EXPECT_TRUE(ask(repo).known);
	EXPECT_EQ(ask(sub), kChanged);
	EXPECT_FALSE(std::filesystem::exists(ran)) << std::ifstream{ran}.rdbuf();
}

// What the copy says is what git would have read.
TEST_F(UiPromptGit, TheSettingsOfTheRepositoryStillCount) {
	one_commit();
	put("new", "");
	put("ignored", "");
	EXPECT_TRUE(ask(repo).untracked);
	write_file(scratch.file("ignore"), "new\nignored\n");
	git("config core.excludesFile '" + scratch.file("ignore") + "'");
	EXPECT_FALSE(ask(repo).untracked);
	git("config --unset core.excludesFile");
	put(".git/info/exclude", "new\nignored\n");
	EXPECT_FALSE(ask(repo).untracked);
	std::filesystem::permissions(repo + "/file", std::filesystem::perms::owner_all);
	EXPECT_TRUE(ask(repo).changed);
	git("config core.fileMode false");
	EXPECT_FALSE(ask(repo).changed);
	// Refs in one file, which was not there when the copy was made.
	git("branch -q base");
	git("commit -q --allow-empty -m two");
	git("branch -q -u base");
	EXPECT_EQ(ask(repo, kEverything).ahead, 1u);
	git("pack-refs --all");
	asked.clear();
	EXPECT_EQ(ask(repo, kEverything).ahead, 1u);
	EXPECT_EQ(asked.size(), 1u);
}

// Which files are included can turn on the branch, the folder or a remote, so such a
// configuration is asked for every time.
TEST_F(UiPromptGit, AConfigurationWithIncludesIsAskedForEveryTime) {
	one_commit();
	put("new", "");
	put(".git/more", "[status]\n\tshowUntrackedFiles = no\n");
	git("config includeIf.onbranch:quiet.path more");
	EXPECT_TRUE(ask(repo).untracked);
	git("checkout -q -b quiet");
	EXPECT_FALSE(ask(repo).untracked);
	EXPECT_EQ(asked.size(), 4u);
	put(".git/more", "[status]\n\tshowUntrackedFiles = all\n");
	EXPECT_TRUE(ask(repo).untracked);
	EXPECT_EQ(asked.size(), 6u);
}

TEST_F(UiPromptGit, TheCopyIsPrivateAndGoesWithTheShell) {
	namespace fs = std::filesystem;
	one_commit();
	git("remote add origin https://me:secret@host.example/x");
	put(".git/lfs/kept", "");
	const auto copies = [&] {
		std::vector<fs::path> out;
		for (const auto& one : fs::directory_iterator{scratch.file("tmp")})
			out.push_back(one.path());
		return out;
	};
	{
		lesh::ui::git_stand_ins own{paths, [](const void* self) {
			return lesh::tl::small_string{static_cast<const prompt_git_fixture*>(self)->scratch.file("tmp")};
		}, this};
		lesh::ui::git_place place;
		ASSERT_TRUE(own.locate(repo, place));
		EXPECT_TRUE(own.find(place).empty());
		using namespace std::string_view_literals;
		ASSERT_FALSE(own.make(place, "local\0remote.origin.url\nhttps://me:secret@host.example/x\0"
		                             "local\0core.bare\0local\0core.sshcommand\nx\0"
		                             "global\0core.eol\nlf\0"sv).empty());
		ASSERT_EQ(copies().size(), 1u);
		std::ostringstream text;
		text << std::ifstream{copies()[0] / "config"}.rdbuf();
		EXPECT_EQ(text.str(), "[remote \"origin\"]\n\turl = \"https://host.example/x\"\n[core]\n\tbare\n");
		EXPECT_EQ(fs::status(copies()[0]).permissions(), fs::perms::owner_all);
		EXPECT_TRUE(fs::exists(copies()[0] / "lfs/kept"));
		EXPECT_FALSE(own.find(place).empty());
		// Six repositories later there are four.
		for (int i = 0; i < 6; ++i)
			EXPECT_FALSE(own.make(place, "").empty());
		EXPECT_EQ(copies().size(), 4u);
		// The child of a fork takes nothing along.
		const pid_t child = ::fork();
		if (child == 0) {
			own.~git_stand_ins();
			::_exit(0);
		}
		ASSERT_GT(child, 0);
		int status = 0;
		(void)::waitpid(child, &status, 0);
		EXPECT_EQ(copies().size(), 4u);
	}
	EXPECT_TRUE(copies().empty());
	EXPECT_TRUE(fs::exists(repo + "/.git/lfs/kept"));
	EXPECT_TRUE(fs::exists(repo + "/.git/objects"));
	// Somebody cleaned up under a running shell.
	put("file", "two\n");
	EXPECT_TRUE(ask(repo).changed);
	fs::remove_all(copies().at(0));
	EXPECT_EQ(ask(repo), git_facts{});
	EXPECT_TRUE(ask(repo).changed);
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
	ASSERT_TRUE(asker.put(path, paths, stand_ins, spec));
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
	EXPECT_TRUE(spec.behind);
}

} // namespace
