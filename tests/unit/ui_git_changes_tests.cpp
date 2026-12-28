// The files that changed (#475): what `git add ` and its kind are offered, how
// long an answer is good, what git may do for it, and a git that is slow.
//
// REAL GIT, IN SCRATCH REPOSITORIES, for what git says; a stand-in that waits for
// a fifo where the order of things is what a test is about. Both run with an
// environment of the test's own, `env -i`, and a home of its own.

#include "temp_path.h"
#include "ui_fakes.h"

#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "lua/run.h"
#include "runtime/shell_state.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/git_completion.h"
#include "ui/loop.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace lesh::ui;
using namespace std::chrono_literals;
using lesh::leshper::pager_kind;
using strings = std::vector<std::string>;
using patience = source_patience;

void write_file(const std::string& path, std::string_view text) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream{path, std::ios::binary | std::ios::trunc} << text;
}
std::string contents(const std::string& path) {
	std::ifstream in{path, std::ios::binary};
	std::ostringstream out;
	out << in.rdbuf();
	return out.str();
}

// The directory of the machine's git, which is found once.
const std::string& git_directory() {
	static const std::string found = [] {
		std::string path = ::getenv("PATH") != nullptr ? ::getenv("PATH") : "";
		std::istringstream parts{path};
		for (std::string one; std::getline(parts, one, ':');)
			if (!one.empty() && one.front() == '/' && ::access((one + "/git").c_str(), X_OK) == 0)
				return one;
		return std::string{};
	}();
	return found;
}

lesh::ui::git_changes::clock::time_point test_now{};

// The shell's side: a directory, variables, and one alias.
class shell_in final : public shell_knowledge {
public:
	class table final : public lesh::syntax::alias_source {
	public:
		bool lookup_alias(std::string_view name, std::string_view& value) const override {
			if (name != "ga")
				return false;
			value = "git add";
			return true;
		}
	};
	[[nodiscard]] command_kind classify(std::string_view) const override {
		return command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view& out) const override { return variable("PATH", out); }
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = variables.find(std::string{name});
		if (found == variables.end())
			return false;
		out = found->second;
		return true;
	}
	[[nodiscard]] const lesh::syntax::alias_source* aliases() const override { return &named; }

	std::map<std::string, std::string> variables;
	table named;
};

struct changes_fixture {
	lesh::testing::temp_path scratch;
	std::string repo = scratch.file("repo");
	shell_in shell;
	lesh::runtime::shell_state state;
	provider_registry providers;
	shell_completer completer{&shell};
	strings runs;  // the subcommands asked aside
	int settings_asked = 0;  // and the one for git_stand_in.h
	int ready = 0;
	lesh::ui::local_paths paths;
	lesh::ui::git_stand_ins stand_ins{
		paths, [](const void* self) {
			return lesh::tl::small_string{static_cast<const changes_fixture*>(self)->scratch.file("home")};
		}, this};

	struct pending {
		git_completion::done_fn done = nullptr;
		void* userdata = nullptr;
		lesh::lua::run_outcome outcome;
	};
	pending running;

	changes_fixture() {
		std::filesystem::create_directories(repo);
		std::filesystem::create_directories(scratch.file("home"));
		shell.variables = {{"PATH", git_directory()}, {"HOME", scratch.file("home")}, {"PWD", repo}};
		providers.set_fish(nullptr);
		providers.git().set_runner(
			[](void* self, const lesh::lua::run_spec& spec, git_completion::done_fn done, void* userdata) {
				changes_fixture& me = *static_cast<changes_fixture*>(self);
				const lesh::lua::run_spec own = me.with_own_environment(spec);
				for (const char* word : {"rev-parse", "status"})
					for (const auto& one : own.argv)
						if (one == word)
							me.runs.emplace_back(word);
				for (const auto& one : own.argv)
					me.settings_asked += one == "--show-scope";
				lesh::lua::run_blocking(own, me.state, me.running.outcome);
				me.running.done = done;
				me.running.userdata = userdata;
				return me.running.outcome.started;
			},
			this);
		providers.git().set_stand_ins(&stand_ins);
		providers.git().on_changes([](void* self) noexcept { ++static_cast<changes_fixture*>(self)->ready; },
		                           this);
		test_now = {};
		providers.git().set_clock([] { return test_now; });
		completer.set_providers(&providers);
	}

	[[nodiscard]] lesh::lua::run_spec with_own_environment(const lesh::lua::run_spec& spec) const {
		lesh::lua::run_spec own;
		own.clear_env = true;
		const auto set = [&](std::string_view name, std::string_view value) {
			own.env.emplace_back(lesh::tl::small_string{name}, lesh::tl::small_string{value});
		};
		set("PATH", "/usr/bin:/bin");
		set("HOME", scratch.file("home"));
		set("GIT_CONFIG_GLOBAL", "/dev/null");
		set("GIT_CONFIG_NOSYSTEM", "1");
		for (const auto& [name, value] : spec.env)
			own.env.emplace_back(name, value);
		for (const auto& word : spec.argv)
			own.argv.emplace_back(word);
		own.cwd = spec.cwd;
		own.capture_stderr = spec.capture_stderr;
		own.own_group = spec.own_group;
		own.timeout = 0;  // a slow machine is not a slow git
		own.max_bytes = spec.max_bytes;
		return own;
	}

	int git(const std::string& arguments) const { return git_in(repo, arguments); }
	[[nodiscard]] int git_in(const std::string& where, const std::string& arguments) const {
		const std::string command =
			"env -i PATH='" + git_directory() + ":/usr/bin:/bin' HOME='" + scratch.file("home")
			+ "' GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@a"
			  " GIT_COMMITTER_NAME=a GIT_COMMITTER_EMAIL=a@a GIT_AUTHOR_DATE='2020-01-01T00:00:00Z'"
			  " GIT_COMMITTER_DATE='2020-01-01T00:00:00Z' git -C '"
			+ where + "' -c init.defaultBranch=main -c protocol.file.allow=always " + arguments
			+ " >/dev/null 2>&1 </dev/null";
		return std::system(command.c_str());
	}
	void put(const std::string& name, std::string_view text) const { write_file(repo + "/" + name, text); }
	void cd(const std::string& where) { shell.variables["PWD"] = where; }

	// Idle work, and what it started, to its end.
	void idle() {
		while (providers.idle_step() || running.done != nullptr)
			if (const auto done = std::exchange(running.done, nullptr); done != nullptr)
				done(running.userdata, running.outcome);
	}
	completion_result ask(std::string_view line, patience waits = patience::may_wait, bool open = false) {
		completion_result result;
		completion_query query{line, line.size()};
		query.waits = waits;
		query.open = open;
		completer.complete(query, result);
		return result;
	}
	// A Tab, and the one after git has answered.
	strings offered(std::string_view line) {
		if (ask(line).waiting)
			idle();
		return texts(ask(line, patience::waited));
	}
	static strings texts(const completion_result& result) {
		strings out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	}
	std::map<std::string, std::string> told(std::string_view line) {
		(void)offered(line);
		std::map<std::string, std::string> out;
		const completion_result result = ask(line, patience::waited);
		for (const candidate& one : result.candidates)
			out[std::string{std::string_view{one.text}}] = std::string{std::string_view{result.descriptions}.substr(
				one.description_at(), one.description_length())};
		return out;
	}

	// One of everything: committed, then changed.
	void change_everything() {
		ASSERT_EQ(git("init -q"), 0);
		for (const char* name : {"both", "deleted", "kept", "modified", "removed", "staged", "sub/inner"})
			put(name, "one\n");
		ASSERT_EQ(git("add ."), 0);
		ASSERT_EQ(git("commit -qm one"), 0);
		put("staged", "two, staged\n");
		put("both", "two, staged\n");
		put("added", "new\n");
		ASSERT_EQ(git("add staged both added"), 0);
		ASSERT_EQ(git("rm -q removed"), 0);
		put("both", "three, and then some\n");
		put("modified", "two, not staged\n");
		put("sub/inner", "two, not staged\n");
		put("untracked", "new\n");
		put("fresh/a", "new\n");
		std::filesystem::remove(repo + "/deleted");
	}
};

class UiGitChanges : public ::testing::Test {
protected:
	void SetUp() override {
		if (git_directory().empty())
			GTEST_SKIP() << "no git on the PATH";
	}
	changes_fixture f;
};

TEST_F(UiGitChanges, AddOffersTheDotAndThenWhatChanged) {
	f.change_everything();
	// A file whose time alone is another: an ordinary `git status` writes that down.
	std::filesystem::last_write_time(f.repo + "/kept", std::filesystem::file_time_type{} - 24h);
	const std::string index = contents(f.repo + "/.git/index");
	EXPECT_EQ(f.offered("git add "), (strings{".", "both", "deleted", "fresh", "modified", "sub/inner",
	                                          "untracked"}));
	EXPECT_EQ(contents(f.repo + "/.git/index"), index) << "asking wrote the index";
	auto told = f.told("git add ");
	EXPECT_EQ(told["."], "everything changed here");
	EXPECT_EQ(told["both"], "modified");
	EXPECT_EQ(told["deleted"], "deleted");
	EXPECT_EQ(told["fresh"], "new");
	EXPECT_EQ(f.ask("git add fre", patience::waited).candidates[0].kind, pager_kind::directory);

	// The alias, and what the line names already.
	EXPECT_EQ(f.offered("ga mod"), (strings{"modified"}));
	EXPECT_EQ(f.offered("git add both ./sub/ fresh/a "),
	          (strings{".", "deleted", "fresh", "modified", "untracked"}));
	EXPECT_EQ(f.offered("git add . "), strings{});
	EXPECT_EQ(f.offered("git add -u "), (strings{".", "both", "deleted", "modified", "sub/inner"}));
	EXPECT_EQ(f.offered("git add ./mod"), (strings{"modified"}));
}

TEST_F(UiGitChanges, EachSubcommandGetsWhatItTakes) {
	f.change_everything();
	EXPECT_EQ(f.offered("git restore "), (strings{".", "both", "deleted", "modified", "sub/inner"}));
	EXPECT_EQ(f.offered("git restore --staged "), (strings{".", "added", "both", "removed", "staged"}));
	EXPECT_EQ(f.told("git restore -S ")["."], "everything staged here");
	EXPECT_EQ(f.offered("git checkout -- "), (strings{"both", "deleted", "modified", "sub/inner"}));
	EXPECT_EQ(f.offered("git diff -- "), (strings{"both", "deleted", "modified", "sub/inner"}));
	// A branch may stand there too, behind the files (#407), and a file that is
	// gone may not.
	EXPECT_EQ(f.offered("git diff "), (strings{"both", "modified", "sub/inner", "main"}));
	EXPECT_EQ(f.offered("git diff --cached -- "), (strings{"added", "both", "removed", "staged"}));
	EXPECT_EQ(f.offered("git stash push -- "),
	          (strings{"added", "both", "deleted", "modified", "staged", "sub/inner"}));
	EXPECT_EQ(f.offered("git commit -- "),
	          (strings{"added", "both", "deleted", "modified", "removed", "staged", "sub/inner"}));
	EXPECT_EQ(f.told("git rm del")["deleted"], "deleted");

	// Against another commit it is not what changed since the last one, and with
	// `-f` not only that. These questions are not even put.
	f.runs.clear();
	f.providers.command_boundary();
	for (const char* line : {"git restore --source=main ", "git checkout main -- ", "git add -f ",
	                         "git --git-dir=x add ", "git -C \"$there\" add ", "git add --pathspec-from-file=x "})
		EXPECT_FALSE(f.ask(line).waiting) << line;
	EXPECT_TRUE(f.runs.empty());

	// Added with `-N`: `restore` would empty it.
	f.put("noted", "text\n");
	ASSERT_EQ(f.git("add -N noted"), 0);
	EXPECT_EQ(f.told("git add no")["noted"], "new");
	const strings restored = f.offered("git restore ");
	EXPECT_EQ(std::count(restored.begin(), restored.end(), "noted"), 0);
}

TEST_F(UiGitChanges, ResetOffersWhatIsStaged) {
	f.change_everything();
	ASSERT_EQ(f.git("branch topic"), 0);
	// The first word may be a commit, and git takes a file that is gone only
	// behind a `--` or another word.
	EXPECT_EQ(f.offered("git reset "), (strings{"added", "both", "staged", "main", "topic"}));
	const strings staged{"added", "both", "removed", "staged"};
	EXPECT_EQ(f.offered("git reset -- "), staged);
	EXPECT_EQ(f.offered("git reset HEAD "), staged);
	EXPECT_EQ(f.offered("git reset HEAD -- "), staged);
	EXPECT_EQ(f.offered("git reset -q @ "), staged);
	EXPECT_EQ(f.offered("git reset both "), (strings{"added", "removed", "staged"}));
	EXPECT_EQ(f.offered("git reset HEAD re"), (strings{"removed"}));
	EXPECT_EQ(f.offered("git reset -p "), (strings{"added", "both", "staged", "main", "topic"}));
	auto told = f.told("git reset HEAD ");
	EXPECT_EQ(told["added"], "new");
	EXPECT_EQ(told["both"], "modified");
	EXPECT_EQ(told["removed"], "deleted");
	EXPECT_EQ(f.told("git reset ")["topic"], "branch");

	for (const char* mode : {"--hard", "--soft", "--mixed", "--merge", "--keep"}) {
		EXPECT_EQ(f.offered("git reset " + std::string{mode} + " "), (strings{"main", "topic"})) << mode;
		EXPECT_EQ(f.offered("git reset " + std::string{mode} + " HEAD "), strings{}) << mode;
	}
	// What differs from another commit nobody asked: the ordinary files.
	const strings any = f.offered("git reset topic ");
	for (const char* name : {"added", "main"})
		EXPECT_EQ(std::count(any.begin(), any.end(), name), 0) << name;

	f.cd(f.repo + "/sub");
	EXPECT_EQ(f.offered("git reset HEAD "), (strings{"../added", "../both", "../removed", "../staged"}));
}

TEST_F(UiGitChanges, ResetWithFilesThatAreNotWhereTheIndexHasThem) {
	f.change_everything();
	// Renamed: one deleted and one new. Staged and then removed: gone too.
	ASSERT_EQ(f.git("mv kept named"), 0);
	std::filesystem::remove(f.repo + "/staged");
	// Out of the index only, alone and with its directory: still files.
	ASSERT_EQ(f.git("rm -q --cached modified sub/inner"), 0);
	EXPECT_EQ(f.offered("git reset "), (strings{"added", "both", "modified", "named", "sub/inner", "main"}));
	EXPECT_EQ(f.offered("git reset -- "), (strings{"added", "both", "kept", "modified", "named", "removed",
	                                               "staged", "sub/inner"}));
	// Each of them is one git takes.
	ASSERT_EQ(f.git("reset added both modified named sub/inner"), 0);
	ASSERT_EQ(f.git("reset -- kept removed staged"), 0);
	f.providers.command_boundary();
	EXPECT_EQ(f.offered("git reset -- "), strings{});
}

TEST_F(UiGitChanges, BeforeTheFirstCommitThereIsNothingToPutBackTo) {
	ASSERT_EQ(f.git("init -q"), 0);
	for (const char* name : {"two words", "-dash", "plain"})
		f.put(name, "x\n");
	ASSERT_EQ(f.git("add -- plain 'two words' -dash"), 0);
	strings expected{"./-dash", "plain", "two\\ words"};
	strings got = f.offered("git reset ");
	std::sort(got.begin(), got.end());
	EXPECT_EQ(got, expected);
	EXPECT_EQ(f.offered("git reset HEAD "), strings{});
	EXPECT_EQ(f.offered("git restore --staged "), strings{});
	EXPECT_EQ(f.offered("git stash push -- "), strings{});
	ASSERT_EQ(f.git("reset 'two words'"), 0);
	ASSERT_EQ(f.git("commit -qm one"), 0);
	ASSERT_EQ(f.git("add 'two words'"), 0);
	f.providers.command_boundary();
	EXPECT_EQ(f.offered("git reset HEAD "), (strings{"two\\ words"}));
	EXPECT_EQ(f.offered("git restore --staged "), (strings{".", "two\\ words"}));
}

TEST_F(UiGitChanges, PathsAreFromWhereTheShellStands) {
	f.change_everything();
	f.cd(f.repo + "/sub");
	EXPECT_EQ(f.offered("git add "), (strings{".", "../both", "../deleted", "../fresh", "../modified",
	                                          "../untracked", "inner"}));
	EXPECT_EQ(f.offered("git add ../mod"), (strings{"modified"})) << "the word's directory stays";
	EXPECT_EQ(f.offered("git add .. "), strings{});
	EXPECT_EQ(f.offered("git add . "), (strings{"../both", "../deleted", "../fresh", "../modified",
	                                            "../untracked"}));
	EXPECT_EQ(f.offered("git -C .. add mod"), (strings{"modified"}));
	f.cd(f.scratch.dir());
	EXPECT_EQ(f.offered("git -C repo -C sub add in"), (strings{"inner"}));
	f.shell.variables["HOME"] = f.scratch.dir();
	EXPECT_EQ(f.offered("git -C ~/repo add mod"), (strings{"modified"}));

	// Nothing changed below here: `.` would do nothing.
	ASSERT_EQ(f.git("add sub"), 0);
	f.cd(f.repo + "/sub");
	f.providers.command_boundary();
	EXPECT_EQ(f.offered("git add ").at(0), "../both");
	// The directory itself is new.
	f.cd(f.repo + "/fresh");
	EXPECT_EQ(f.offered("git add ").at(0), ".");
}

TEST_F(UiGitChanges, NamesAreGivenBackAsTheyAre) {
	ASSERT_EQ(f.git("init -q"), 0);
	for (const char* name : {"two words", "line\nfeed", "-dash", ":colon", "\xc3\xbc\xe4\xb8\xad"})
		f.put(name, "x\n");
	strings expected{".", "./-dash", "./:colon", "line$'\\n'feed", "two\\ words", "\xc3\xbc\xe4\xb8\xad"};
	strings got = f.offered("git add ");
	EXPECT_EQ(got.at(0), ".");
	std::sort(got.begin(), got.end());
	std::sort(expected.begin(), expected.end());
	EXPECT_EQ(got, expected);
	EXPECT_EQ(f.offered("git add two\\ words 'line\nfeed' ./-dash -- "),
	          (strings{".", "./:colon", "\xc3\xbc\xe4\xb8\xad"}));
}

TEST_F(UiGitChanges, AConflictIsForAddAndNotForCommit) {
	ASSERT_EQ(f.git("init -q"), 0);
	f.put("f", "base\n");
	ASSERT_EQ(f.git("add f"), 0);
	ASSERT_EQ(f.git("commit -qm base"), 0);
	ASSERT_EQ(f.git("checkout -qb other"), 0);
	f.put("f", "theirs, longer\n");
	ASSERT_EQ(f.git("commit -qam theirs"), 0);
	ASSERT_EQ(f.git("checkout -q main"), 0);
	f.put("f", "ours\n");
	ASSERT_EQ(f.git("commit -qam ours"), 0);
	ASSERT_NE(f.git("merge other"), 0);
	EXPECT_EQ(f.told("git add ")["f"], "conflict");
	EXPECT_EQ(f.offered("git restore "), strings{}) << "git refuses it";
	EXPECT_EQ(f.offered("git restore --ours "), (strings{".", "f"}));
	EXPECT_EQ(f.offered("git commit -- "), strings{});
	EXPECT_EQ(f.told("git reset HEAD ")["f"], "conflict");
}

TEST_F(UiGitChanges, WorktreesSubmodulesAndNoWorkingTree) {
	f.change_everything();
	ASSERT_EQ(f.git("worktree add -q ../second"), 0);
	write_file(f.scratch.file("second/kept"), "changed there\n");
	f.cd(f.scratch.file("second"));
	EXPECT_EQ(f.offered("git add "), (strings{".", "kept"}));

	// A submodule: its new commit is a change here, a file changed in it is not.
	const std::string outer = f.scratch.file("outer");
	std::filesystem::create_directories(outer);
	ASSERT_EQ(f.git_in(outer, "init -q"), 0);
	ASSERT_EQ(f.git_in(outer, "submodule add -q ../repo inner"), 0);
	ASSERT_EQ(f.git_in(outer, "commit -qm one"), 0);
	write_file(outer + "/inner/kept", "changed inside\n");
	f.cd(outer);
	EXPECT_EQ(f.offered("git add "), strings{});
	ASSERT_EQ(f.git_in(outer + "/inner", "commit -qam two"), 0);
	f.providers.command_boundary();
	EXPECT_EQ(f.told("git add ")["inner"], "new commits");
	EXPECT_EQ(f.offered("git restore "), strings{});
	ASSERT_EQ(f.git_in(outer, "add inner"), 0);
	f.providers.command_boundary();
	EXPECT_EQ(f.told("git reset HEAD ")["inner"], "new commits");

	// The ordinary files, and at once the second time.
	ASSERT_EQ(f.git_in(f.scratch.dir(), "init -q --bare bare"), 0);
	std::filesystem::create_directories(f.scratch.file("plain"));
	for (const char* where : {"bare", "plain", "missing"}) {
		f.cd(f.scratch.file(where));
		EXPECT_TRUE(f.ask("git add ").waiting) << where;
		f.idle();
		EXPECT_FALSE(f.ask("git add ").waiting) << where;
	}
}

TEST_F(UiGitChanges, TheRepositorysOwnProgramsDoNotStart) {
	f.change_everything();
	const std::string ran = f.scratch.file("ran");
	const std::string program = f.scratch.file("program");
	write_file(program, "#!/bin/sh\necho \"$0 $*\" >>'" + ran + "'\nexit 0\n");
	std::filesystem::permissions(program, std::filesystem::perms::owner_all);
	for (const char* hook : {"fsmonitor-watchman", "post-index-change", "pre-commit"})
		std::filesystem::copy_file(program, f.repo + "/.git/hooks/" + hook,
		                           std::filesystem::copy_options::overwrite_existing);
	for (const char* key : {"core.fsmonitor", "core.pager", "pager.status", "core.editor", "core.askPass",
	                        "core.sshCommand", "diff.external", "credential.helper"})
		ASSERT_EQ(f.git(std::string{"config "} + key + " '" + program + "'"), 0);
	f.put(".gitattributes", "* filter=pwn\n");
	for (const char* key : {"filter.pwn.clean", "filter.pwn.process"})
		ASSERT_EQ(f.git(std::string{"config "} + key + " '" + program + "'"), 0);
	ASSERT_EQ(f.git("config filter.pwn.required true"), 0);
	std::filesystem::last_write_time(f.repo + "/.gitattributes", std::filesystem::file_time_type::clock::now());
	std::filesystem::remove(ran);
	EXPECT_EQ(f.offered("git add mod"), (strings{"modified"}));
	EXPECT_FALSE(std::filesystem::exists(ran)) << contents(ran);
	// The copy is remembered: two runs and no more.
	f.providers.command_boundary();
	EXPECT_EQ(f.offered("git add mod"), (strings{"modified"}));
	EXPECT_FALSE(std::filesystem::exists(ran)) << contents(ran);
	EXPECT_EQ(f.settings_asked, 1);
	(void)f.git("status");
	EXPECT_TRUE(std::filesystem::exists(ran)) << "the test tests nothing";
}

// ---------------------------------------------------------------------------
// When git is asked, and for how long that is good
// ---------------------------------------------------------------------------

TEST_F(UiGitChanges, ItIsAskedWhenTheWordBeginsAndNotPerKey) {
	f.change_everything();
	const std::string line = "ga mod";
	for (std::size_t at = 1; at <= line.size(); ++at)
		if (line[at - 1] == ' ') {
			f.completer.word_begins(std::string_view{line}.substr(0, at), at);
			f.completer.word_begins(std::string_view{line}.substr(0, at), at);
			f.idle();
		}
	EXPECT_EQ(f.runs, (strings{"rev-parse", "status"}));
	EXPECT_EQ(f.ready, 1);
	EXPECT_FALSE(f.ask("ga m").waiting);
	EXPECT_EQ(f.texts(f.ask("ga mo")), (strings{"modified"}));
	EXPECT_EQ(f.runs.size(), 2u);

	for (const char* other : {"echo ", "git log ", "git commit ", "git commit -m ", "git reset --hard ",
	                          "git reset --soft HEAD ", "git diff ", "git "})
		f.completer.word_begins(other, std::string_view{other}.size());
	f.idle();
	EXPECT_EQ(f.runs.size(), 2u);
	f.completer.word_begins("git checkout -- ", 16);
	f.idle();
	EXPECT_EQ(f.runs.size(), 2u) << "the answer is still good";
	f.providers.command_boundary();
	f.completer.word_begins("git reset ", 10);
	f.idle();
	EXPECT_EQ(f.runs.size(), 4u);
}

TEST_F(UiGitChanges, AnAnswerEndsWithACommandACdOrItsAge) {
	f.change_everything();
	EXPECT_EQ(f.told("git add ").count("kept"), 0u);
	f.put("kept", "changed by another program\n");
	EXPECT_FALSE(f.ask("git add ").waiting);
	test_now += git_changes::k_good;
	ASSERT_TRUE(f.ask("git add ").waiting);
	f.idle();
	EXPECT_EQ(f.told("git add ")["kept"], "modified");

	f.providers.command_boundary();
	EXPECT_TRUE(f.ask("git add ").waiting);
	f.idle();
	f.cd(f.repo + "/sub");
	EXPECT_TRUE(f.ask("git add ").waiting);

	// A command that runs while git is still looking: that answer is dropped.
	ASSERT_TRUE(f.providers.idle_step());
	f.providers.command_boundary();
	const int before = f.ready;
	std::exchange(f.running.done, nullptr)(f.running.userdata, f.running.outcome);
	EXPECT_EQ(f.ready, before);
	EXPECT_TRUE(f.ask("git add ").waiting);
}

TEST_F(UiGitChanges, AnOpenListKeepsItsAnswer) {
	f.change_everything();
	ASSERT_TRUE(f.ask("git add ").waiting);
	// Too late: the files, and for as long as they are on the screen.
	EXPECT_FALSE(f.ask("git add ", patience::waited).waiting);
	f.idle();
	EXPECT_NE(f.texts(f.ask("git add ", patience::may_wait, true)), f.texts(f.ask("git add ")));
	// And the other way round: what changed, however old it gets.
	const strings changed = f.texts(f.ask("git add "));
	EXPECT_EQ(changed.at(0), ".");
	test_now += 100 * git_changes::k_good;
	EXPECT_EQ(f.texts(f.ask("git add ", patience::may_wait, true)), changed);
	// Who cannot be asked again is not told to wait.
	EXPECT_FALSE(f.ask("git add ", patience::none).waiting);
}

TEST_F(UiGitChanges, ALetterThatMatchesNothingChangedBringsTheFilesBack) {
	f.change_everything();
	(void)f.offered("git add ");
	completion_query query{"git add un", 10};
	query.popup = query.automatic = query.follows = true;
	completion_result held;
	f.completer.complete(query, held);
	ASSERT_EQ(f.texts(held), (strings{"untracked"}));
	completion_refilter out;
	query.buffer = "git add unt";
	query.cursor = 11;
	EXPECT_EQ(f.completer.refilter(query, held, out), completion_refilter::verdict::rows);
	query.buffer = "git add unx";
	EXPECT_NE(f.completer.refilter(query, held, out), completion_refilter::verdict::rows);
}

TEST_F(UiGitChanges, AGitThatTakesTooLongRests) {
	f.change_everything();
	for (const bool timed_out : {true, false}) {
		f.providers.command_boundary();
		test_now += git_changes::k_rest;
		ASSERT_TRUE(f.ask("git add ").waiting);
		while (f.runs.empty() || f.runs.back() != "status") {
			ASSERT_TRUE(f.providers.idle_step());
			if (f.runs.back() != "status")
				std::exchange(f.running.done, nullptr)(f.running.userdata, f.running.outcome);
		}
		(timed_out ? f.running.outcome.timed_out : f.running.outcome.truncated) = true;
		f.idle();
		f.runs.clear();
		f.providers.command_boundary();
		EXPECT_FALSE(f.ask("git add ").waiting) << "the ordinary files, at once";
		f.idle();
		EXPECT_TRUE(f.runs.empty());
	}
	test_now += git_changes::k_rest;
	EXPECT_TRUE(f.ask("git add ").waiting);
}

// ---------------------------------------------------------------------------
// At the loop: a Tab before the answer
// ---------------------------------------------------------------------------

// The session's wiring, with a git that answers when the test opens its fifo.
struct slow_git {
	lesh::testing::temp_path scratch;
	shell_in shell;
	lesh::runtime::shell_state state;
	provider_registry providers;
	lesh::ui::local_paths paths;
	lesh::ui::git_stand_ins stand_ins{
		paths, [](const void* self) {
			return lesh::tl::small_string{static_cast<const slow_git*>(self)->scratch.file("home")};
		}, this};
	shell_completer completer{&shell};
	editor_host host{&shell, &completer};
	lesh::testing::fake_tty tty;
	event_loop loop{tty.fds(), options()};
	lesh_registry& reg{lesh::leshper::context_of(loop.editor()).actions()};

	static loop_options options() {
		loop_options made;
		made.manage_terminal = false;
		made.prompt = "> ";
		return made;
	}
	slow_git() {
		const std::string git = scratch.file("bin/git");
		write_file(git, "#!/bin/sh\ncase \"$*\" in\n"
		                "*rev-parse*) printf 'true\\n/x/.git\\n.git\\n\\n';;\n"
		                "*' config '*) ;;\n"
		                "*' status '*) read go <'" + scratch.file("gate") + "'\n"
		                "  printf '? one\\0? two\\0'; : >'" + scratch.file("told") + "';;\n"
		                "*) exit 1;;\nesac\n");
		std::filesystem::permissions(git, std::filesystem::perms::owner_all);
		EXPECT_EQ(::mkfifo(scratch.file("gate").c_str(), 0600), 0);
		gate = ::open(scratch.file("gate").c_str(), O_RDWR | O_CLOEXEC);
		EXPECT_GE(gate, 0);
		write_file(scratch.file("dir/ordinary"), "");
		write_file(scratch.file("dir/other"), "");
		std::filesystem::create_directories(scratch.file("home"));
		shell.variables = {{"PATH", scratch.file("bin")}, {"PWD", scratch.file("dir")},
		                   {"HOME", scratch.file("home")}};
		providers.set_fish(nullptr);
		providers.on_work([](void* self) noexcept { static_cast<slow_git*>(self)->loop.owe_idle_work(); }, this);
		providers.git().set_runner(
			[](void* self, const lesh::lua::run_spec& spec, git_completion::done_fn done, void* userdata) {
				slow_git& me = *static_cast<slow_git*>(self);
				return me.loop.run_aside(spec, me.state, done, userdata);
			},
			this);
		providers.git().set_stand_ins(&stand_ins);
		providers.git().on_changes(
			[](void* self) noexcept { static_cast<slow_git*>(self)->loop.completion_source_done(); }, this);
		completer.set_providers(&providers);
		reg.host = &host;
		loop.attach_registry(reg);
		loop.set_idle_work([](void* self) { return !static_cast<slow_git*>(self)->providers.idle_step(); }, this);
		loop.set_completion_patience_for_tests(std::chrono::hours{1});
		loop.enter_read();
		loop.editor().columns = 60;
		loop.editor().rows = 20;
		std::string tab;
		EXPECT_TRUE(lesh::leshper::parse_key_notation("<Tab>", tab));
		lesh::leshper::context_of(loop.editor()).keymaps().find(lesh::leshper::keymap_registry::emacs)
			->bind(tab, "complete_word");
	}
	~slow_git() { ::close(gate); }
	// Both ends are held here, so neither this nor the git waits for the other to
	// have come first.
	void open_the_gate() const { ASSERT_EQ(::write(gate, "go\n", 3), 3); }
	int gate = -1;

	template <typename Until>
	bool turn_until(Until until) {
		for (int i = 0; i < 6000 && !until(); ++i)
			loop.turn(5);  // no SIGCHLD wakes this loop
		return until();
	}
	[[nodiscard]] strings rows() const {
		strings out;
		if (loop.editor().pager.open)
			for (const auto& one : loop.editor().pager.candidates)
				out.emplace_back(one.text);
		return out;
	}
	[[nodiscard]] std::string line() const {
		return std::string{std::string_view{loop.editor().buffer.text()}};
	}
};

TEST(UiGitChangesLate, TheListOpensWhenTheAnswerComes) {
	slow_git t;
	t.reg.completion.auto_open = false;
	t.tty.type("git add \t");
	ASSERT_TRUE(t.turn_until([&] { return t.line() == "git add " && t.loop.poll_timeout_ms() > 0; }));
	EXPECT_FALSE(t.loop.editor().pager.open) << "something was shown before the answer";
	t.open_the_gate();
	ASSERT_TRUE(t.turn_until([&] { return t.loop.editor().pager.open; }));
	EXPECT_EQ(t.rows(), (strings{".", "one", "two"}));
	EXPECT_EQ(t.line(), "git add . ");
}

TEST(UiGitChangesLate, TheSpaceAsksAndTheTabFindsTheAnswer) {
	slow_git t;
	t.reg.completion.auto_open = false;
	int answers = 0;
	t.providers.git().on_changes([](void* count) noexcept { ++*static_cast<int*>(count); }, &answers);
	t.tty.type("git add ");
	t.open_the_gate();
	ASSERT_TRUE(t.turn_until([&] { return answers == 1; })) << "nothing was asked before the Tab";
	t.tty.type("\t");
	ASSERT_TRUE(t.turn_until([&] { return t.loop.editor().pager.open; }));
	EXPECT_EQ(t.rows(), (strings{".", "one", "two"}));
	EXPECT_EQ(answers, 1);
}

TEST(UiGitChangesLate, ThePopupThatOpensByItselfWaitsTheSameWay) {
	slow_git t;
	t.reg.completion.auto_open = true;
	t.tty.type("git add o");
	ASSERT_TRUE(t.turn_until([&] { return t.loop.poll_timeout_ms() > 1000; })) << "the pause is over";
	EXPECT_FALSE(t.loop.editor().pager.open);
	t.open_the_gate();
	ASSERT_TRUE(t.turn_until([&] { return t.loop.editor().pager.open; }));
	EXPECT_EQ(t.rows(), (strings{"one"}));
	EXPECT_EQ(t.line(), "git add o") << "a pause writes nothing";
}

TEST(UiGitChangesLate, ALineThatMovedOnGetsNothing) {
	slow_git t;
	t.reg.completion.auto_open = false;
	t.tty.type("git add \t");
	ASSERT_TRUE(t.turn_until([&] { return t.line() == "git add " && t.loop.poll_timeout_ms() > 0; }));
	t.tty.type("x");
	ASSERT_TRUE(t.turn_until([&] { return t.line() == "git add x"; }));
	t.open_the_gate();
	ASSERT_TRUE(t.turn_until([&] { return std::filesystem::exists(t.scratch.file("told")); }));
	// What the answer would have done is done by the time nothing is due any more.
	ASSERT_TRUE(t.turn_until([&] { return t.loop.poll_timeout_ms() == -1; }));
	EXPECT_FALSE(t.loop.editor().pager.open);
	EXPECT_EQ(t.line(), "git add x");
}

TEST(UiGitChangesLate, WhenItTakesTooLongTheFilesOpenAndStay) {
	slow_git t;
	t.loop.set_completion_patience_for_tests(0ms);
	t.tty.type("git add " + t.scratch.file("dir") + "/o\t");
	ASSERT_TRUE(t.turn_until([&] { return t.loop.editor().pager.open; }));
	const strings files{"ordinary", "other"};
	EXPECT_EQ(t.rows(), files);
	t.open_the_gate();
	ASSERT_TRUE(t.turn_until([&] { return t.loop.poll_timeout_ms() == -1
	                                      && std::filesystem::exists(t.scratch.file("told")); }));
	EXPECT_EQ(t.rows(), files) << "the rows changed under the reader";
}

} // namespace
