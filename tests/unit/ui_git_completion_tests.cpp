// Git's options (#464): what lesh says about them, what git itself adds and
// takes away, and that git is asked aside, once, and only about its builtins.
//
// NO REAL GIT RUNS HERE. The git is a script in the test's own directory that
// writes down how it was called.

#include "temp_path.h"
#include "ui_fakes.h"

#include "lua/run.h"
#include "runtime/shell_state.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/fish_completion.h"
#include "ui/git_completion.h"
#include "ui/git_options.h"
#include "ui/loop.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace lesh::ui;
using strings = std::vector<std::string>;

std::string contents(const std::string& path) {
	std::ifstream in{path};
	std::ostringstream out;
	out << in.rdbuf();
	return out.str();
}

struct git_fixture {
	lesh::testing::temp_path scratch;
	lesh::testing::fake_knowledge shell;
	lesh::runtime::shell_state state;
	provider_registry providers;
	shell_completer completer{&shell};
	int owed = 0;

	// What a program started for the completion left to be read.
	struct pending {
		git_completion::done_fn done = nullptr;
		void* userdata = nullptr;
		lesh::lua::run_outcome outcome;
	};
	pending running;

	git_fixture() {
		std::filesystem::create_directories(scratch.file("bin"));
		std::filesystem::create_directories(scratch.file("fish"));
		shell.set_path(scratch.file("bin"));
		shell.set_variable("HOME", scratch.file("home"));
		shell.set_variable("PWD", scratch.dir());
		begin(providers);
		completer.set_providers(&providers);
	}

	void begin(provider_registry& one) {
		lesh::tl::vector<lesh::tl::small_string> directories;
		directories.emplace_back(scratch.file("fish"));
		one.set_fish(lesh::tl::make_unique<fish_completions>(std::move(directories)));
		one.on_work([](void* self) noexcept { ++static_cast<git_fixture*>(self)->owed; }, this);
		one.git().set_runner(
			[](void* self, const lesh::lua::run_spec& spec, git_completion::done_fn done, void* userdata) {
				pending& r = static_cast<git_fixture*>(self)->running;
				lesh::lua::run_blocking(spec, static_cast<git_fixture*>(self)->state, r.outcome);
				r.done = done;
				r.userdata = userdata;
				return r.outcome.started;
			},
			this);
	}

	// `body` answers for "$*", the arguments after `--no-pager`.
	void install(const std::string& body) {
		const std::string path = scratch.file("bin/git");
		std::ofstream{path} << "#!/bin/sh\nshift\necho \"$*\" >>'" << scratch.file("log")
		                    << "'\ncase \"$*\" in\n" << body << "\nesac\nexit 129\n";
		std::filesystem::permissions(path, std::filesystem::perms::owner_all);
	}
	[[nodiscard]] std::string log() const { return contents(scratch.file("log")); }

	// The idle work, to its end.
	void idle() {
		while (providers.idle_step() || running.done != nullptr) {
			if (const auto done = std::exchange(running.done, nullptr); done != nullptr)
				done(running.userdata, running.outcome);
		}
	}

	completion_result run(std::string_view line) {
		completion_result result;
		completer.complete(completion_query{line, line.size()}, result);
		return result;
	}
	strings texts(std::string_view line) {
		strings out;
		for (const candidate& one : run(line).candidates)
			out.emplace_back(one.text);
		return out;
	}
	std::string says(std::string_view line, std::string_view text) {
		const completion_result result = run(line);
		for (const candidate& one : result.candidates)
			if (one.text == text)
				return std::string{std::string_view{result.descriptions}.substr(
					one.description_at(), one.description_length())};
		return "<absent>";
	}
};

bool has(const strings& list, std::string_view one) {
	return std::find(list.begin(), list.end(), one) != list.end();
}

constexpr const char* kGit = R"(--list-cmds=parseopt) printf 'commit\nshortlog\nstash\n'; exit 0;;
'commit --git-completion-helper-all') echo '--quiet --author= --amend --message= --no-verify --edit --brand-new --brand-new-value= --verify -- --no-quiet --no-edit --no-brand-new'; exit 0;;
'shortlog --git-completion-helper-all') echo '--numbered --summary -- --no-numbered'; exit 0;;
'stash --git-completion-helper-all') echo 'push pop'; exit 0;;
'stash push --git-completion-helper-all') echo '--quiet --later'; exit 0;;)";

// ---------------------------------------------------------------------------

TEST(UiGitCompletion, TheOptionsAreThereWithoutGitAndWithoutFish) {
	git_fixture f;
	EXPECT_EQ(f.texts("git commit --am"), (strings{"--amend"}));
	EXPECT_EQ(f.says("git commit --am", "--amend"), "replace the last commit");
	EXPECT_EQ(f.texts("git -C /tmp commit --am"), (strings{"--amend"}));
	EXPECT_EQ(f.texts("git --no-p"), (strings{"--no-pager"}));

	// An option that wants a value is offered with its `=`, and the value next.
	const completion_result author = f.run("git commit --au");
	ASSERT_EQ(author.candidates.size(), 1u);
	EXPECT_EQ(author.candidates[0].text, "--author=");
	EXPECT_EQ(author.candidates[0].kind, lesh::leshper::pager_kind::plain) << "no space after it";
	EXPECT_EQ(f.texts("git commit --cleanup=scis"), (strings{"scissors"}));
	EXPECT_EQ(f.texts("git log --decorate=sh"), (strings{"short"}));
	EXPECT_TRUE(f.texts("git commit -m ").empty()) << "a message is nobody's to guess";

	// The short one with its long one, and not again once either was given.
	EXPECT_EQ(f.says("git commit -", "-m"), f.says("git commit -", "--message="));
	const strings given = f.texts("git commit -a --amend -");
	for (const char* gone : {"-a", "--all", "--amend"})
		EXPECT_FALSE(has(given, gone)) << gone;
	EXPECT_TRUE(has(given, "-v"));

	// The `--no-` forms wait until they are asked for.
	EXPECT_FALSE(has(f.texts("git commit --"), "--no-edit"));
	EXPECT_TRUE(has(f.texts("git commit --"), "--no-verify")) << "an option of its own";
	EXPECT_TRUE(has(f.texts("git commit --amend --no"), "--no-edit"));

	// The second level, and nothing for a word that is no subcommand.
	EXPECT_EQ(f.texts("git stash po"), (strings{"pop"}));
	EXPECT_EQ(f.texts("git stash push --inc"), (strings{"--include-untracked"}));
	EXPECT_EQ(f.run("git nonesuch --a").source, provider_source::none);
	EXPECT_EQ(f.owed, 0) << "there is no git to ask";
}

TEST(UiGitCompletion, GitIsAskedAsideOnceAndDecides) {
	git_fixture f;
	f.install(kGit);
	EXPECT_TRUE(has(f.texts("git commit --"), "--fixup=")) << "before the answer: what lesh knows";
	EXPECT_EQ(f.log(), "") << "nothing ran on the key";
	EXPECT_GT(f.owed, 0);
	f.idle();
	EXPECT_EQ(f.log(), "--list-cmds=parseopt\ncommit --git-completion-helper-all\n");

	const strings now = f.texts("git commit --");
	EXPECT_FALSE(has(now, "--fixup=")) << "this git does not know it";
	EXPECT_TRUE(has(now, "--brand-new"));
	EXPECT_TRUE(has(now, "--brand-new-value="));
	EXPECT_TRUE(has(now, "--verify"));
	EXPECT_FALSE(has(now, "--no-brand-new"));
	EXPECT_EQ(std::set<std::string>(now.begin(), now.end()).size(), now.size()) << "one twice";
	EXPECT_EQ(f.says("git commit --am", "--amend"), "replace the last commit");
	EXPECT_EQ(f.says("git commit --no-b", "--no-brand-new"), "the opposite of --brand-new");
	EXPECT_TRUE(has(f.texts("git commit -"), "-q"));
	EXPECT_FALSE(has(f.texts("git commit -"), "-s")) << "gone with --signoff";

	// A subcommand lesh says nothing about, and one of a subcommand's own.
	(void)f.run("git shortlog --");
	f.idle();
	EXPECT_EQ(f.texts("git shortlog --"), (strings{"--numbered", "--summary"}));
	(void)f.run("git stash push --");
	f.idle();
	EXPECT_EQ(f.texts("git stash push --"), (strings{"--later", "--quiet"}));
	EXPECT_EQ(f.texts("git stash "), (strings{"pop", "push"}));

	// The next session reads the answers back, until git changes.
	std::filesystem::remove(f.scratch.file("log"));
	provider_registry later;
	f.begin(later);
	f.completer.set_providers(&later);
	EXPECT_TRUE(has(f.texts("git commit --"), "--brand-new"));
	EXPECT_EQ(f.texts("git shortlog --"), (strings{"--numbered", "--summary"}));
	EXPECT_FALSE(later.idle_step());
	f.install(std::string{kGit} + "\nanother) ;;");
	EXPECT_TRUE(has(f.texts("git commit --"), "--brand-new")) << "looked at once a command";
	later.command_boundary();
	EXPECT_FALSE(has(f.texts("git commit --"), "--brand-new"));
	EXPECT_TRUE(later.idle_step());
	EXPECT_EQ(f.log(), "--list-cmds=parseopt\n");
}

TEST(UiGitCompletion, OnlyABuiltinIsEverRun) {
	git_fixture f;
	f.install(std::string{kGit}
	          + "\n*frob*|*checkout*) touch '" + f.scratch.file("ran") + "'; exit 0;;");
	(void)f.run("git frob --a");
	f.idle();
	(void)f.run("git frob --a");
	(void)f.run("git checkout --a");  // not in this git's list
	(void)f.run("git stash clear --a");  // nor in what `stash` said
	f.idle();
	EXPECT_FALSE(std::filesystem::exists(f.scratch.file("ran")));
	EXPECT_EQ(f.log(), "--list-cmds=parseopt\nstash --git-completion-helper-all\n");
	EXPECT_EQ(f.run("git frob --a").source, provider_source::none);
}

TEST(UiGitCompletion, ItRunsInARepositoryOfItsOwn) {
	git_fixture f;
	f.install(R"x(--list-cmds=parseopt) echo commit; exit 0;;
*) [ "$GIT_OPTIONAL_LOCKS" = 0 ] && [ -z "${GIT_TRACE+x}" ] && [ "$GIT_DIR" = "$(pwd -P)" ] &&
	[ -f "$GIT_DIR/HEAD" ] && [ -d "$GIT_DIR/objects" ] && [ -d "$GIT_DIR/refs" ] && ! read -r x &&
	echo --all-well; exit 0;;)x");
	ASSERT_TRUE(f.state.set_exported("GIT_TRACE", "1"));
	ASSERT_TRUE(f.state.set_exported("GIT_DIR", "/nonexistent"));
	(void)f.run("git commit --");
	f.idle();
	EXPECT_EQ(f.texts("git commit --"), (strings{"--all-well"}));
}

TEST(UiGitCompletion, AnOldGitAndABrokenOneTakeNothingAway) {
	git_fixture old;
	old.install(R"(--list-cmds=parseopt) echo commit; exit 0;;
'commit --git-completion-helper') echo '--quiet --plain'; exit 0;;)");
	(void)old.run("git commit --");
	old.idle();
	EXPECT_TRUE(has(old.texts("git commit --"), "--plain"));
	EXPECT_TRUE(has(old.texts("git commit --"), "--amend")) << "it does not name all it takes";

	git_fixture broken;
	broken.install("--list-cmds=parseopt) echo commit; exit 0;;\n*) echo '--oh no: a $sentence'; exit 0;;");
	(void)broken.run("git commit --");
	broken.idle();
	EXPECT_EQ(broken.texts("git commit --am"), (strings{"--amend"}));
	EXPECT_FALSE(has(broken.texts("git commit --"), "--oh"));
	broken.idle();
	EXPECT_EQ(broken.log(), "--list-cmds=parseopt\ncommit --git-completion-helper-all\n")
		<< "not asked again";
}

TEST(UiGitCompletion, FishsFileAddsWhatItHas) {
	git_fixture f;
	std::ofstream{f.scratch.file("fish/git.fish")}
		<< "complete -c git -n '__fish_git_using_command commit' -l brand-new -d 'said by fish'\n"
		   "complete -c git -n '__fish_git_using_command commit' -l amend -d 'said by fish too'\n"
		   "complete -c git -n '__fish_git_using_command commit' -l author -x -a 'me you'\n"
		   "complete -c git -n '__fish_git_using_command frob' -l only-here -d 'fish alone'\n";
	EXPECT_EQ(f.says("git commit --b", "--brand-new"), "said by fish") << "before git answers";
	f.install(kGit);
	f.providers.command_boundary();
	(void)f.run("git commit --");
	f.idle();
	EXPECT_EQ(f.says("git commit --", "--brand-new"), "said by fish");
	EXPECT_EQ(f.says("git commit --", "--amend"), "replace the last commit");
	const strings all = f.texts("git commit --");
	EXPECT_EQ(std::set<std::string>(all.begin(), all.end()).size(), all.size());
	EXPECT_FALSE(has(all, "--author")) << "it is there as --author=";
	EXPECT_EQ(f.texts("git commit --author="), (strings{"me", "you"}));
	EXPECT_EQ(f.texts("git frob --"), (strings{"--only-here"}));
}

TEST(UiGitCompletion, TheOpenListIsAskedAgainWhenTheNoFormsBegin) {
	git_fixture f;
	const auto ask = [&](std::string_view line, completion_result& into) {
		completion_query query{line, line.size()};
		query.popup = query.automatic = query.follows = true;
		f.completer.complete(query, into);
	};
	const auto refilter = [&](std::string_view line, const completion_result& held) {
		completion_query query{line, line.size()};
		query.popup = query.automatic = query.follows = true;
		completion_refilter out;
		return f.completer.refilter(query, held, out);
	};
	completion_result held;
	ask("git commit --", held);
	EXPECT_EQ(refilter("git commit --n", held), completion_refilter::verdict::rows);
	EXPECT_EQ(refilter("git commit --no", held), completion_refilter::verdict::later);
	ask("git commit --no", held);
	EXPECT_EQ(refilter("git commit --no-e", held), completion_refilter::verdict::rows);
	EXPECT_EQ(refilter("git commit --n", held), completion_refilter::verdict::later);
}

// The text itself: every subcommand it names has options, none of them twice,
// and each with a word about it that a popup's row has room for.
TEST(UiGitCompletion, TheTextIsWellFormed) {
	git_fixture f;
	const std::string table{git_option_table()};
	std::istringstream lines{table};
	std::string line;
	std::size_t options = 0;
	while (std::getline(lines, line)) {
		if (line.empty() || std::string{"=@&^"}.find(line[0]) != std::string::npos || line == "?")
			continue;
		const std::size_t bar = line.find('|');
		ASSERT_NE(bar, std::string::npos) << line;
		EXPECT_GT(line.size(), bar + 1) << line;
		EXPECT_LE(line.size() - bar - 1, 50u) << line;
		options += line[0] != '+';
	}
	EXPECT_GT(options, 500u);
	for (const char* one :
	     {"", "commit ", "checkout ", "switch ", "restore ", "add ", "push ", "pull ", "fetch ", "log ",
	      "diff ", "status ", "branch ", "merge ", "rebase ", "stash push ", "stash show ", "reset ",
	      "show ", "clone ", "remote ", "remote add ", "tag ", "cherry-pick ", "revert "}) {
		const completion_result all = f.run("git " + std::string{one} + "-");
		EXPECT_GT(all.candidates.size(), 1u) << one;
		for (const candidate& row : all.candidates) {
			std::string text{std::string_view{row.text}};
			EXPECT_NE(row.description_length(), 0u) << one << text;
		}
	}
}

// ---------------------------------------------------------------------------
// The loop's half: a program run aside
// ---------------------------------------------------------------------------

struct aside_answer {
	int calls = 0;
	bool timed_out = false;
	std::string out;
};
void take_answer(void* into, const lesh::lua::run_outcome& outcome) {
	auto& a = *static_cast<aside_answer*>(into);
	++a.calls;
	a.timed_out = outcome.timed_out;
	a.out.assign(outcome.out.data(), outcome.out.size());
}

TEST(UiLoopAside, AProgramIsReadToItsEndAndOneThatOverrunsIsKilled) {
	lesh::testing::temp_path scratch;
	lesh::runtime::shell_state state;
	lesh::testing::fake_tty tty;
	event_loop loop{tty.fds(), {}};
	aside_answer answer;
	lesh::lua::run_spec spec;
	for (const char* word : {"/bin/sh", "-c", "echo one; echo two"})
		spec.argv.emplace_back(word);
	ASSERT_TRUE(loop.run_aside(spec, state, &take_answer, &answer));
	EXPECT_FALSE(loop.run_aside(spec, state, &take_answer, &answer)) << "one at a time";
	while (answer.calls == 0)
		(void)loop.turn(10);  // no SIGCHLD wakes this loop
	EXPECT_EQ(answer.out, "one\ntwo\n");

	spec.argv.pop_back();
	const std::string forever = "sleep 100 & echo $! >'" + scratch.file("pid") + "'; wait";
	spec.argv.emplace_back(forever);
	spec.timeout = 0.5;
	spec.own_group = true;
	ASSERT_TRUE(loop.run_aside(spec, state, &take_answer, &answer));
	while (answer.calls == 1)
		(void)loop.turn(10);  // no SIGCHLD wakes this loop
	EXPECT_TRUE(answer.timed_out);
	// What the program started goes with it; launchd or init reaps that one.
	if (const std::string pid = contents(scratch.file("pid")); !pid.empty()) {
		int left = 1000;
		while (::kill(static_cast<pid_t>(std::stoi(pid)), 0) == 0 && --left > 0)
			::usleep(10'000);
		EXPECT_GT(left, 0) << "the sleep outlived its group";
	}
}

} // namespace
