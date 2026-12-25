// The names in a repository (#407): branches in the order they were used, tags,
// remotes, the stash, git's own aliases; how they are read, and what is done about
// a large repository, a broken one and one that means harm.
//
// The files are written by hand, but for a worktree, a submodule and a packed
// repository, where git's own are what the test is about.

#include "project_fixture.h"

#include "lua/run.h"
#include "ui/git_refs.h"

#include <algorithm>

namespace {

using namespace lesh::ui;
using lesh::testing::strings;
using patience = source_patience;

const std::string kHash(40, 'a');

class UiGitRefs : public ::testing::Test, public lesh::testing::project_fixture {
public:
	void branch(const std::string& name, const std::string& in = ".git") {
		put(in + "/refs/heads/" + name, kHash + "\n");
	}
	void remote_branch(const std::string& name) { put(".git/refs/remotes/" + name, kHash + "\n"); }
	void tag(const std::string& name) { put(".git/refs/tags/" + name, kHash + "\n"); }
	static std::string moved(const std::string& from, const std::string& to) {
		return kHash + " " + kHash + " A <a@b> 1700000000 +0000\tcheckout: moving from " + from + " to "
		       + to + "\n";
	}
	// Four branches, of which `main` is the current one and `beta` was before.
	void repository() {
		for (const char* name : {"alpha", "beta", "feature/x", "main"})
			branch(name);
		put(".git/HEAD", "ref: refs/heads/main\n");
		put(".git/logs/HEAD", moved("main", "feature/x") + kHash + " " + kHash
		                          + " A <a@b> 1700000000 +0000\tcommit: moving from alpha to alpha\n"
		                          + moved("feature/x", "beta") + moved("beta", kHash)
		                          + moved(kHash, "gone") + moved("beta", "main"));
	}
	int git(const std::string& arguments) const {
		const std::string home = scratch.file("home");
		return std::system(("cd '" + root + "' && env -i PATH=\"$PATH\" HOME='" + home
		                    + "' GIT_CONFIG_NOSYSTEM=1 git -c init.defaultBranch=main -c user.name=a "
		                      "-c user.email=a@b -c commit.gpgsign=false -c protocol.file.allow=always "
		                    + arguments + " >/dev/null 2>&1")
		                       .c_str());
	}
};

strings first(strings all, std::size_t count) {
	all.resize(std::min(all.size(), count));
	return all;
}

} // namespace

TEST_F(UiGitRefs, BranchesStandInTheOrderTheyWereUsedAndTheCurrentOneSaysSo) {
	repository();
	remote_branch("origin/zeta");
	remote_branch("origin/HEAD");
	tag("v1");
	put("file", "");
	EXPECT_EQ(told("git checkout "),
	          (strings{"beta: branch", "feature/x: branch", "alpha: branch", "main: current branch",
	                   "origin/zeta: remote branch", "v1: tag", "file: "}))
		<< "nobody switches to where they are";
	const strings other{"beta", "feature/x", "alpha", "main", "origin/zeta", "v1"};
	for (const char* line : {"git merge ", "git rebase ", "git switch --detach ", "git checkout -q "})
		EXPECT_EQ(first(offered(line), other.size()), other) << line;
	for (const char* line : {"git branch -d ", "git branch -D "})
		EXPECT_EQ(offered(line), (strings{"beta", "feature/x", "alpha", "main"})) << line;
	// Where it is as good an answer as any other it is the first.
	for (const char* line : {"git log ", "git reset ", "git branch -m ", "git push origin "})
		EXPECT_EQ(first(offered(line), 2), (strings{"main", "beta"})) << line;
	EXPECT_EQ(offered("git push origin "), (strings{"main", "beta", "feature/x", "alpha", "v1"}));
	// A letter narrows the list and leaves the order.
	EXPECT_EQ(offered("git checkout a"), (strings{"alpha"}));
	EXPECT_EQ(offered("git checkout feature/"), (strings{"x"}));
}

TEST_F(UiGitRefs, TheOrderHoldsUnderEverySetting) {
	repository();
	put("a-directory/file", "");
	put("a-file", "");
	lesh::leshper::completion_settings settings;
	settings.dirs_first = true;
	completion_result result;
	const std::string_view line = "git checkout ";
	completion_query query{line, line.size()};
	query.settings = &settings;
	std::filesystem::current_path(root);
	const auto texts = [&] {
		completer.complete(query, result);
		strings out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	};
	const strings expected{"beta", "feature/x", "alpha", "main", "a-directory", "a-file"};
	EXPECT_EQ(texts(), expected);
	settings.groups = true;
	EXPECT_EQ(texts(), expected);
	// The place each row had is gone from it, with the popup and without.
	EXPECT_TRUE(std::all_of(result.candidates.begin(), result.candidates.end(),
	                        [](const candidate& one) { return one.first_span == 0; }));
}

TEST_F(UiGitRefs, ADetachedHeadAndOneWithoutACommitMarkNoBranch) {
	repository();
	put(".git/HEAD", kHash + "\n");
	EXPECT_EQ(told("git switch "),
	          (strings{"main: branch", "beta: branch", "feature/x: branch", "alpha: branch"}));
	put(".git/HEAD", "ref: refs/heads/unborn\n");
	EXPECT_EQ(offered("git switch "), (strings{"main", "beta", "feature/x", "alpha"}));
}

TEST_F(UiGitRefs, WithoutARepositoryThereAreNoNames) {
	EXPECT_EQ(offered("git switch "), strings{});
	EXPECT_EQ(offered("git push "), strings{});
	EXPECT_EQ(offered("git stash pop "), strings{});
	// And one that appears is seen.
	repository();
	EXPECT_EQ(offered("git switch ").size(), 4u);
	std::filesystem::remove_all(root + "/.git");
	EXPECT_EQ(offered("git switch "), strings{});
}

TEST_F(UiGitRefs, WhatChangedIsSeenAndWhatDidNotIsNotReadAgain) {
	repository();
	put(".git/packed-refs", "# pack-refs with: peeled fully-peeled sorted \n" + kHash
	                            + " refs/heads/main\n" + kHash + " refs/heads/packed\n" + kHash
	                            + " refs/tags/v1\n^" + kHash + "\n");
	EXPECT_EQ(offered("git switch "), (strings{"beta", "feature/x", "alpha", "packed", "main"}));
	(void)offered("git switch ");
	(void)offered("git merge ");
	EXPECT_EQ(providers.refs().packed_reads(), 1u);
	branch("feature/new");
	EXPECT_EQ(offered("git switch "),
	          (strings{"beta", "feature/x", "alpha", "feature/new", "packed", "main"}));
	std::filesystem::remove(root + "/.git/refs/heads/alpha");
	EXPECT_EQ(offered("git switch "), (strings{"beta", "feature/x", "feature/new", "packed", "main"}));
	EXPECT_EQ(providers.refs().packed_reads(), 1u) << "only the loose ones moved";
	put(".git/packed-refs", kHash + " refs/heads/other");  // no line end
	EXPECT_EQ(offered("git switch "), (strings{"beta", "feature/x", "feature/new", "other", "main"}));
	put(".git/HEAD", "ref: refs/heads/other\n");
	EXPECT_EQ(offered("git switch ").back(), "other");
	std::filesystem::remove(root + "/.git/packed-refs");
	EXPECT_EQ(offered("git switch ").size(), 4u);
	// `git push ` needs none of this.
	const std::size_t before = providers.refs().packed_reads();
	put(".git/packed-refs", kHash + " refs/heads/other\n");
	(void)offered("git push ");
	EXPECT_EQ(providers.refs().packed_reads(), before);
}

TEST_F(UiGitRefs, ARepositoryGitPackedItself) {
	ASSERT_EQ(git("init"), 0);
	ASSERT_EQ(git("commit --allow-empty -m one"), 0);
	ASSERT_EQ(git("branch side"), 0);
	ASSERT_EQ(git("tag -a -m note v1"), 0);
	ASSERT_EQ(git("checkout side"), 0);
	ASSERT_EQ(git("pack-refs --all"), 0);
	EXPECT_EQ(told("git checkout "), (strings{"main: branch", "side: current branch", "v1: tag"}));
	put("changed", "one");
	ASSERT_EQ(git("add changed"), 0);
	ASSERT_EQ(git("stash push -m first"), 0);
	put("changed", "two");
	ASSERT_EQ(git("add changed"), 0);
	ASSERT_EQ(git("stash push -m second"), 0);
	EXPECT_EQ(told("git stash drop "),
	          (strings{"stash@{0}: On side: second", "stash@{1}: On side: first"}));
}

TEST_F(UiGitRefs, AWorktreeHasItsOwnHeadAndSharesTheRest) {
	ASSERT_EQ(git("init"), 0);
	ASSERT_EQ(git("commit --allow-empty -m one"), 0);
	ASSERT_EQ(git("remote add origin https://example.org/x"), 0);
	ASSERT_EQ(git("worktree add ../tree -b side"), 0);
	shell.values["PWD"] = scratch.file("tree");
	EXPECT_EQ(told("git switch "), (strings{"main: branch", "side: current branch"}));
	EXPECT_EQ(told("git push "), (strings{"origin: https://example.org/x"}));
	shell.values["PWD"] = root;
	EXPECT_EQ(told("git switch "), (strings{"side: branch", "main: current branch"}));
}

TEST_F(UiGitRefs, ASubmoduleIsItsOwnRepository) {
	const std::string other = scratch.file("other");
	ASSERT_EQ(git("init"), 0);
	ASSERT_EQ(git("init '" + other + "'"), 0);
	ASSERT_EQ(git("-C '" + other + "' commit --allow-empty -m one"), 0);
	ASSERT_EQ(git("-C '" + other + "' branch theirs"), 0);
	ASSERT_EQ(git("submodule add '" + other + "' deep/module"), 0);
	ASSERT_TRUE(std::filesystem::is_regular_file(root + "/deep/module/.git"));
	std::filesystem::create_directories(root + "/deep/module/sub");
	shell.values["PWD"] = root + "/deep/module/sub";
	EXPECT_EQ(offered("git switch "), (strings{"main", "theirs"}));
	EXPECT_EQ(offered("git merge "), (strings{"main", "origin/main", "origin/theirs"}));
}

TEST_F(UiGitRefs, ARepositoryWithoutAWorkingTree) {
	ASSERT_EQ(git("init --bare bare"), 0);
	put("bare/refs/heads/main", kHash + "\n");
	shell.values["PWD"] = root + "/bare/refs";
	EXPECT_EQ(told("git branch -d "), (strings{"main: current branch"}));
}

TEST_F(UiGitRefs, GitIsAskedAboutTheDirectoryTheLineNames) {
	repository();
	branch("theirs", "../other/.git");
	put("../other/.git/HEAD", "ref: refs/heads/theirs\n");
	EXPECT_EQ(offered("git -C ../other switch "), (strings{"theirs"}));
	EXPECT_EQ(offered("git -C .. -C other switch "), (strings{"theirs"}));
	EXPECT_EQ(offered("git -C " + scratch.file("other") + " switch "), (strings{"theirs"}));
	shell.values["HOME"] = scratch.dir();
	EXPECT_EQ(offered("git -C ~/other switch "), (strings{"theirs"}));
	EXPECT_EQ(offered("git -c a=b switch ").size(), 4u);
	// One that only the shell or git could say: nothing, and not another's.
	EXPECT_EQ(offered("git --git-dir=../other/.git switch "), strings{});
	EXPECT_EQ(offered("git -C \"$there\" switch "), strings{});
	EXPECT_EQ(offered("git switch ").size(), 4u);
}

TEST_F(UiGitRefs, RemotesSayWhereAndNeverHowToSignIn) {
	repository();
	put(".git/config",
	    "[core]\n\tbare = false\n"
	    "[remote \"origin\"]\n\turl = https://me:secret@example.org/a.git ; mine\n"
	    "\tfetch = +refs/heads/*:refs/remotes/origin/*\n"
	    "[remote \"token\"] url = \"https://ghp_secret@example.org/b\"\n"
	    "[Remote \"ssh\"]\nurl=ssh://git:pw@example.org:22/c\n"
	    "[remote \"scp\"]\nurl = git@example.org:d/e.git\nurl = second\n"
	    "[remote \"long\"]\nurl = /a/very\\\n/long\n"
	    "[remote \"empty\"]\n"
	    "# [remote \"commented\"]\n"
	    "[remote \"broken\n[remote.old]\nurl = here\n");
	const strings expected{"empty: remote", "long: /a/very/long", "old: here",
	                       "origin: https://example.org/a.git", "scp: git@example.org:d/e.git",
	                       "ssh: ssh://git@example.org:22/c", "token: https://example.org/b"};
	EXPECT_EQ(told("git push "), expected);
	EXPECT_EQ(told("git fetch "), expected);
	EXPECT_EQ(told("git remote show "), expected);
	const std::size_t reads = providers.refs().config_reads();
	(void)offered("git pull ");
	EXPECT_EQ(providers.refs().config_reads(), reads);
	put(".git/config", "[remote \"new\"]\n");
	EXPECT_EQ(offered("git pull "), (strings{"new"}));
}

TEST_F(UiGitRefs, WhatARemoteHasIsNamedAsItIsThere) {
	repository();
	for (const char* name : {"origin/main", "origin/there", "origin/HEAD", "origin-two/other"})
		remote_branch(name);
	EXPECT_EQ(told("git push --delete origin "),
	          (strings{"main: branch on origin", "there: branch on origin"}));
	EXPECT_EQ(offered("git fetch origin "), (strings{"main", "there"}));
	EXPECT_EQ(offered("git pull --rebase origin t"), (strings{"there"}));
	EXPECT_EQ(offered("git fetch nowhere "), (strings{"main", "beta", "feature/x", "alpha"}));
	EXPECT_EQ(offered("git branch -r -d "),
	          (strings{"origin-two/other", "origin/main", "origin/there"}));
}

// `git switch origin/there` fails and `git switch there` makes the branch, unless
// two remotes have one.
TEST_F(UiGitRefs, SwitchOffersWhatItTakes) {
	repository();
	tag("v1");
	for (const char* name : {"origin/main", "origin/there", "origin/both", "fork/both", "fork/a/b"})
		remote_branch(name);
	EXPECT_EQ(told("git switch "),
	          (strings{"beta: branch", "feature/x: branch", "alpha: branch", "main: current branch",
	                   "a/b: remote branch fork/a/b", "there: remote branch origin/there"}));
	EXPECT_EQ(offered("git switch --detach "),
	          (strings{"beta", "feature/x", "alpha", "main", "fork/a/b", "fork/both", "origin/both",
	                   "origin/main", "origin/there", "v1"}));
	EXPECT_EQ(offered("git switch -c new v"), (strings{"v1"}));
	EXPECT_EQ(offered("git branch new v"), (strings{"v1"}));
	EXPECT_EQ(offered("git tag -d "), (strings{"v1"}));
	EXPECT_EQ(offered("git tag -d v1 "), (strings{"v1"}));
}

TEST_F(UiGitRefs, TheStashHasItsMessagesAndItsOwnOrder) {
	repository();
	std::string log;
	for (int i = 11; i >= 0; --i)
		log += kHash + " " + kHash + " A <a@b> 1700000000 +0000\tOn main: number " + std::to_string(i) + "\n";
	put(".git/logs/refs/stash", log);
	for (const char* line : {"git stash pop ", "git stash apply ", "git stash drop ", "git stash show "}) {
		const strings rows = told(line);
		ASSERT_EQ(rows.size(), 12u) << line;
		EXPECT_EQ(rows[0], "stash@{0}: On main: number 0");
		EXPECT_EQ(rows[2], "stash@{2}: On main: number 2");
		EXPECT_EQ(rows[11], "stash@{11}: On main: number 11");
	}
	for (const char* line : {"git stash pop stash@{1", "git stash pop stash@\\{1"})
		EXPECT_EQ(offered(line).size(), 3u) << line;
	shell.classes = true;
	EXPECT_EQ(offered("git stash pop ")[0], "stash@\\{0\\}");
	shell.classes = false;
	EXPECT_EQ(offered("git stash pop 'stash@{1"),
	          (strings{"stash@{1}", "stash@{10}", "stash@{11}"}));
	EXPECT_EQ(offered("git stash branch new ").size(), 12u);
	std::filesystem::remove(root + "/.git/logs/refs/stash");
	EXPECT_EQ(offered("git stash pop "), strings{});
}

TEST_F(UiGitRefs, GitsAliasesAreOfferedAndCompletedAsWhatTheyStandFor) {
	repository();
	put(scratch.file("home/.gitconfig"),
	    "[alias]\n\tco = checkout\n\tlast = log -1 HEAD\n\tst = status -sb\n\tshell = !echo x\n"
	    "\tcommit = checkout\n\tloop = loop\n\ta = b\n\tb = a\n\tunstage = \"restore --staged\"\n"
	    "\topen = checkout \\\"half\n\tdel = branch -d\n\tpops = stash 'pop'\n"
	    "[include]\n\tpath = ~/more\n\tpath = gone\n");
	put(scratch.file("home/more"), "[alias]\n\tMg = merge\n[include]\npath = more\n");
	put(".git/config", "[alias]\n\tco = switch\n");
	EXPECT_EQ(told("git co"), (strings{"co: switch", "commit: save the staged changes",
	                                   "config: read and set options"}))
		<< "the repository's comes last, and git's own commands first";
	EXPECT_EQ(told("git unst"), (strings{"unstage: restore --staged"}));
	const strings names{"beta", "feature/x", "alpha", "main"};
	EXPECT_EQ(offered("git co "), names);
	EXPECT_EQ(offered("git mg al"), (strings{"alpha"}));
	EXPECT_EQ(offered("git MG al"), (strings{"alpha"}));
	EXPECT_EQ(offered("git del "), names);
	EXPECT_EQ(offered("git -C . del -"), offered("git branch -d -"));
	put(".git/logs/refs/stash", kHash + " " + kHash + " A <a@b> 1 +0\tWIP\n");
	EXPECT_EQ(offered("git pops "), (strings{"stash@{0}"}));
	// Not ours to say; and none of them hangs.
	for (const char* line : {"git shell ", "git loop ", "git a ", "git open "})
		(void)offered(line);
	// Outside a repository the user's own still hold.
	shell.values["PWD"] = "/";
	EXPECT_EQ(told("git co"), (strings{"co: checkout", "commit: save the staged changes",
	                                   "config: read and set options"}));
	// Under XDG_CONFIG_HOME too.
	put(scratch.file("xdg/git/config"), "[alias]\n\tcoffee = commit\n");
	shell.values["XDG_CONFIG_HOME"] = scratch.file("xdg");
	EXPECT_EQ(offered("git cof"), (strings{"coffee"}));
}

// ---------------------------------------------------------------------------
// What means harm, or is broken
// ---------------------------------------------------------------------------

TEST_F(UiGitRefs, NoNameReachesTheTerminalOrTheLineAsAnythingButAName) {
	repository();
	std::filesystem::remove(root + "/.git/logs/HEAD");
	for (const std::string& bad : {std::string{"\x1b]0;x\x07"}, std::string{"a\x1b[31mred"}, std::string{"-f"},
	                              std::string{"--upload-pack=x"}, std::string{"tab\there"},
	                              std::string{"c1\xc2\x9b""31m"}, std::string{"turn\xe2\x80\xae""ed"},
	                              std::string{"bad\xff"}, std::string{"del\x7f"}})
		put(".git/packed-refs", contents_of(".git/packed-refs") + kHash + " refs/heads/" + bad + "\n"
		                            + kHash + " refs/tags/" + bad + "\n");
	put(".git/packed-refs", contents_of(".git/packed-refs") + kHash + " refs/heads/$(touch x);`id`&\n");
	put(".git/refs/heads/x\x1b[2J", kHash);
	put(".git/refs/heads/held.lock", kHash);
	put(".git/logs/refs/stash", kHash + " " + kHash
	                                + " A <a@b> 1 +0\tOn main: \x1b]52;c;eA==\x07 one\xc2\x9b""2J\xe2\x80\xae two\xff\n");
	put(".git/config", "[remote \"\x1b[2J\"]\nurl = x\n[remote \"--exec=x\"]\nurl = x\n"
	                   "[remote \"fine\"]\nurl = \"a\\nb\x1b[2J\"\n[alias]\nx = \"log \x1b[31m\"\n");
	EXPECT_EQ(offered("git merge "), (strings{"\\$\\(touch\\ x\\)\\;\\`id\\`\\&", "alpha", "beta",
	                                          "feature/x", "main"}));
	EXPECT_EQ(told("git stash pop "), (strings{"stash@{0}: On main:  ]52;c;eA==  one 2J  two "}));
	EXPECT_EQ(told("git push "), (strings{"fine: a b [2J"}));
	EXPECT_EQ(told("git x"), (strings{"x: log  [31m"}));
}

TEST_F(UiGitRefs, WhatIsNoFileIsNotOpened) {
	put(".git/refs/heads/main", kHash);
	for (const char* name : {".git/packed-refs", ".git/HEAD", ".git/config", ".git/logs/HEAD",
	                         ".git/logs/refs/stash", ".git/commondir"})
		fifo(name);
	EXPECT_EQ(offered("git switch "), (strings{"main"}));
	EXPECT_EQ(offered("git push "), strings{});
	EXPECT_EQ(offered("git stash pop "), strings{});
	// `.git` itself, and one that leads nowhere.
	std::filesystem::remove_all(root + "/.git");
	fifo(".git");
	EXPECT_EQ(offered("git switch "), strings{});
	std::filesystem::remove(root + "/.git");
	put(".git", "gitdir: ../nowhere\n");
	EXPECT_EQ(offered("git switch "), strings{});
	put(".git", "gitdir: ");
	EXPECT_EQ(offered("git switch "), strings{});
	put(".git", std::string(100'000, 'x'));
	EXPECT_EQ(offered("git switch "), strings{});
}

TEST_F(UiGitRefs, FilesOfAnotherShapeGiveWhatTheyHave) {
	repository();
	put(".git/logs/HEAD", std::string(300'000, 'x') + "\n\n\tcheckout: moving from \n"
	                          + "\tcheckout: moving from a to \n" + moved("main", "alpha"));
	put(".git/packed-refs", "\n \n^\n#\nrefs/heads/\nx refs/heads/\nx refs/heads/ok\r\nx refs/heads\n"
	                            + std::string(20'000, 'y') + "\nx refs/heads/after\n");
	EXPECT_EQ(offered("git switch "), (strings{"alpha", "after", "beta", "feature/x", "ok", "main"}));
	put(".git/config", "[remote \"a\"]\nurl = \"never closed\n[remote \"b\" \n]\n= x\nurl\n[");
	EXPECT_EQ(offered("git push "), (strings{"a"}));
	put(".git/config", "[remote \"a\"]\nurl = x\\");
	EXPECT_EQ(told("git push "), (strings{"a: x\\"}));
	put(".git/config", "[remote \"big\"]\n" + std::string(git_refs::k_most_config, '#'));
	EXPECT_EQ(offered("git push "), strings{});
	// A link to a directory above is not walked.
	std::filesystem::create_directory_symlink(root + "/.git/refs", root + "/.git/refs/heads/again");
	EXPECT_EQ(offered("git switch ").size(), 6u);
	// A repository with reftables: a file where the directory was.
	std::filesystem::remove_all(root + "/.git/refs");
	std::filesystem::remove(root + "/.git/packed-refs");
	put(".git/refs/heads", "this repository uses the reftable format\n");
	put(".git/HEAD", "ref: refs/heads/.invalid\n");
	EXPECT_EQ(offered("git switch "), strings{});
}

// ---------------------------------------------------------------------------
// Many of them
// ---------------------------------------------------------------------------

TEST_F(UiGitRefs, ALargeRepositoryIsReadAsideWhileTheCompletionWaits) {
	repository();
	std::string packed;
	char name[64];
	for (int i = 0; i < 100'000; ++i) {
		std::snprintf(name, sizeof name, " refs/remotes/origin/topic-%06d\n", i);
		packed += kHash + name;
	}
	packed += kHash + " refs/tags/zz-last\n";
	put(".git/packed-refs", packed);
	const std::string line = "git merge ";
	EXPECT_TRUE(ask(line, patience::may_wait).waiting);
	EXPECT_GT(owed, 0);
	// THE WAIT IS OVER BEFORE IT IS READ: what there is so far, with the user's own
	// branches first.
	const completion_result some = ask(line, patience::waited);
	EXPECT_FALSE(some.waiting);
	ASSERT_GT(some.candidates.size(), 4u);
	EXPECT_EQ(std::string_view{some.candidates[0].text}, "beta");
	EXPECT_EQ(ready, 0);
	int steps = 0;
	while (providers.read_step())
		++steps;
	EXPECT_GT(steps, 3) << "a piece at a time";
	EXPECT_EQ(ready, 1);

	const completion_result all = ask(line, patience::may_wait);
	EXPECT_FALSE(all.waiting);
	EXPECT_EQ(all.candidates.size(), git_refs::k_most_rows);
	EXPECT_EQ(std::string_view{all.candidates[0].text}, "beta");
	EXPECT_EQ(offered("git merge zz"), (strings{"zz-last"})) << "no name is out of reach";
	EXPECT_EQ(offered("git merge origin/topic-09999").size(), 10u);
	EXPECT_EQ(offered("git merge 099999"), (strings{"origin/topic-099999"}));
	EXPECT_EQ(offered("git merge MAI"), strings{}) << "nor does the settings' case give way";
	EXPECT_EQ(offered("git switch topic-09999").size(), 10u);
	EXPECT_EQ(offered("git fetch origin topic-000001"), (strings{"topic-000001"}));
	EXPECT_EQ(providers.refs().packed_reads(), 1u);
	// An open popup asks again for each letter, for it holds only some of them.
	completion_query query{line, line.size()};
	query.automatic = query.follows = true;
	completion_result held;
	completer.complete(query, held);
	completion_refilter rows;
	const std::string longer = line + "z";
	query.buffer = longer;
	query.cursor = longer.size();
	EXPECT_EQ(completer.refilter(query, held, rows), completion_refilter::verdict::later);
}

TEST_F(UiGitRefs, LeavingWhileItIsReadLeavesNothingBehind) {
	repository();
	std::string packed;
	for (int i = 0; i < 50'000; ++i)
		packed += kHash + " refs/tags/t" + std::to_string(i) + "\n";
	put(".git/packed-refs", packed);
	EXPECT_TRUE(ask("git merge ", patience::may_wait).waiting);
	EXPECT_TRUE(providers.read_step());
	branch("theirs", "../other/.git");
	shell.values["PWD"] = scratch.file("other");
	EXPECT_EQ(offered("git merge "), (strings{"theirs"}));
	EXPECT_FALSE(providers.read_step());
	// And a registry that goes in the middle.
	shell.values["PWD"] = root;
	EXPECT_TRUE(ask("git merge ", patience::may_wait).waiting);
}

TEST_F(UiGitRefs, ManyDirectoriesAreNotLookedAtOneByOne) {
	repository();
	for (int i = 0; i < 400; ++i)
		branch("d" + std::to_string(i) + "/one");
	EXPECT_EQ(offered("git switch ").size(), 404u);
	branch("d7/two");
	// Until a command has run, or a little time has passed.
	providers.command_boundary();
	EXPECT_EQ(offered("git switch d7/"), (strings{"one", "two"}));
}

// ---------------------------------------------------------------------------
// A disk that may not answer (#474)
// ---------------------------------------------------------------------------

TEST_F(UiGitRefs, ARepositoryOnAServerIsAskedAboutByAChildFirst) {
	repository();
	slow_paths slow{&shell};
	slow_paths::done_fn done = nullptr;
	void* userdata = nullptr;
	std::pair<slow_paths::done_fn*, void**> to{&done, &userdata};
	slow.set_runner(
		[](void* self, const lesh::lua::run_spec&, slow_paths::done_fn then, void* data) {
			auto& where = *static_cast<std::pair<slow_paths::done_fn*, void**>*>(self);
			*where.first = then;
			*where.second = data;
			return true;
		},
		&to);
	slow.table().refuse(root);
	completer.set_slow(&slow);
	EXPECT_EQ(ask("git switch ", patience::may_wait, true).candidates.size(), 0u) << "a pause asks nobody";
	EXPECT_FALSE(slow.step());
	EXPECT_TRUE(ask("git switch ", patience::may_wait).waiting);
	EXPECT_EQ(providers.refs().packed_reads(), 0u);
	ASSERT_TRUE(slow.step());
	lesh::lua::run_outcome outcome;
	outcome.out.assign("d");
	done(userdata, outcome);
	const completion_result found = ask("git switch ", patience::waited);
	EXPECT_EQ(found.candidates.size(), 4u);
	// Nothing of it is left to be read at some later time.
	std::string packed;
	for (int i = 0; i < 50'000; ++i)
		packed += kHash + " refs/heads/t" + std::to_string(i) + "\n";
	put(".git/packed-refs", packed);
	EXPECT_TRUE(ask("git switch ", patience::may_wait).waiting) << "one answer is for one key";
	ASSERT_TRUE(slow.step());
	done(userdata, outcome);
	EXPECT_FALSE(ask("git switch ", patience::waited).waiting);
	EXPECT_FALSE(providers.read_step());
	completer.set_slow(nullptr);
}
