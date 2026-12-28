// leshnici's `git` cache (#247): the HEAD reader's answer, kept until a file
// watch says the repository changed.
//
// UNLIKE `leshnici_git_tests.cpp`, THESE RUN THE REAL `git`. That file builds
// layouts by hand because it tests what the reader makes of bytes; this one tests
// whether the cache hears every way git CHANGES those bytes - a lock file renamed
// over HEAD, a ref written beside its directory, `packed-refs` rewritten, a
// worktree's private HEAD - and the only honest source of those writes is git.
// Each case skips when there is no `git` on the PATH.
//
// What every case asserts is the pair the cache exists for: the answer is the
// one `read_git_head` gives, and the work behind it (`resolves`, `hits`) is the
// work a cache should have done.

#include "leshnici/prompt/git_head.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using lesh::leshnici::prompt::git_head;
using lesh::leshnici::prompt::git_head_cache;
using lesh::leshnici::prompt::read_git_head;

// `git` with everything a developer's global config could change pinned down:
// no signing, no hooks, a known initial branch and an identity.
int git(const std::string& dir, std::string_view args) {
	std::string command = "GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null git -C '" + dir
	                      + "' -c user.name=t -c user.email=t@t -c commit.gpgsign=false"
	                        " -c init.defaultBranch=main -c core.hooksPath=/dev/null "
	                      + std::string{args} + " >/dev/null 2>&1";
	return std::system(command.c_str());
}

bool have_git() { return std::system("git --version >/dev/null 2>&1") == 0; }

void write_file(const std::string& path, std::string_view text) {
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	out << text;
}

class LeshniciGitCache : public ::testing::Test {
protected:
	void SetUp() override {
		if (!have_git())
			GTEST_SKIP() << "no git on the PATH";
	}

	// A repository with one commit on `main`.
	[[nodiscard]] std::string make_repo(std::string_view name) {
		const std::string root = _tmp.file(name);
		std::filesystem::create_directories(root);
		EXPECT_EQ(git(root, "init -q"), 0);
		EXPECT_EQ(git(root, "commit -q --allow-empty -m one"), 0);
		return root;
	}

	// The cache's answer, checked against the uncached reader's on every call:
	// whatever the cache did, it must say what a fresh read says.
	[[nodiscard]] git_head read(git_head_cache& cache, const std::string& dir) {
		const git_head cached = cache.read(dir);
		const git_head fresh = read_git_head(dir);
		EXPECT_EQ(cached.found, fresh.found) << dir;
		EXPECT_EQ(cached.nowhere, fresh.nowhere) << dir;
		EXPECT_EQ(cached.detached, fresh.detached) << dir;
		EXPECT_EQ(cached.branch, fresh.branch) << dir;
		EXPECT_EQ(cached.short_sha, fresh.short_sha) << dir;
		return cached;
	}

	// The second read of a place sets the watch (#354).
	[[nodiscard]] git_head settled(git_head_cache& cache, const std::string& dir) {
		(void)read(cache, dir);
		return read(cache, dir);
	}

	lesh::testing::temp_path _tmp;
};

// `refuse` stands for a mount whose server is gone (#474): git is sent there, and
// the shell itself does not look.
TEST_F(LeshniciGitCache, OnlyGitIsSentWhereTheFilesMayNotAnswer) {
	const std::string root = std::filesystem::canonical(make_repo("far")).string();
	const std::string log = _tmp.file("asked");
	const std::string stub = _tmp.file("git-stub");
	write_file(stub, "#!/bin/sh\necho \"$2\" >>'" + log + "'\necho from-git\n");
	std::filesystem::permissions(stub, std::filesystem::perms::owner_all);
	std::filesystem::create_directories(_tmp.file("near"));
	write_file(_tmp.file("near/.git"), "gitdir: " + root + "/.git\n");

	git_head_cache cache;
	cache.paths().refuse(root);
	lesh::leshnici::prompt::git_probe_options options;
	options.budget_ms = 20000;
	options.git_command = stub.c_str();
	EXPECT_EQ(cache.read(root, options).branch, "from-git");
	EXPECT_EQ(cache.read(_tmp.file("near"), options).branch, "from-git") << "a worktree of it";
	EXPECT_FALSE(cache.watching());

	// NOT AT EVERY PROMPT when there was no answer in time.
	write_file(stub, "#!/bin/sh\necho \"$2\" >>'" + log + "'\nexec sleep 60\n");
	std::filesystem::remove(log);
	options.budget_ms = 300;
	EXPECT_FALSE(cache.read(root, options).found);
	const auto size = std::filesystem::exists(log) ? std::filesystem::file_size(log) : 0;
	options.budget_ms = 20000;
	EXPECT_FALSE(cache.read(root, options).found);
	EXPECT_EQ(std::filesystem::exists(log) ? std::filesystem::file_size(log) : 0, size);
}

TEST_F(LeshniciGitCache, AnUnchangedRepositoryIsAnsweredWithoutAWalk) {
	const std::string repo = make_repo("plain");
	git_head_cache cache;

	EXPECT_EQ(settled(cache, repo).branch, "main");
	ASSERT_TRUE(cache.watching()) << "this filesystem gave no watch";
	const std::size_t walked = cache.resolves();

	for (int i = 0; i < 10; ++i)
		EXPECT_EQ(read(cache, repo).branch, "main");
	EXPECT_EQ(cache.resolves(), walked) << "an unchanged repository was walked again";
	EXPECT_EQ(cache.hits(), 10u);
}

TEST_F(LeshniciGitCache, TheFirstReadOfAPlaceSetsNoWatch) {
	const std::string one = make_repo("one");
	const std::string two = make_repo("two");
	git_head_cache cache;
	EXPECT_EQ(read(cache, one).branch, "main");
	EXPECT_EQ(read(cache, two).branch, "main");
	EXPECT_EQ(cache.resolves(), 2u);
	EXPECT_EQ(cache.watches_opened(), 0u);
	ASSERT_EQ(git(two, "checkout -q -b topic"), 0);
	EXPECT_EQ(read(cache, two).branch, "topic");
	EXPECT_TRUE(cache.watching());
}

TEST_F(LeshniciGitCache, ACheckoutInAnotherProcessIsSeenOnTheNextRead) {
	const std::string repo = make_repo("checkout");
	git_head_cache cache;
	EXPECT_EQ(settled(cache, repo).branch, "main");

	ASSERT_EQ(git(repo, "checkout -q -b topic"), 0);
	EXPECT_EQ(read(cache, repo).branch, "topic");
	ASSERT_EQ(git(repo, "checkout -q main"), 0);
	EXPECT_EQ(read(cache, repo).branch, "main");

	// And settles again.
	const std::size_t hits = cache.hits();
	EXPECT_EQ(read(cache, repo).branch, "main");
	EXPECT_EQ(cache.hits(), hits + 1);
}

TEST_F(LeshniciGitCache, ACommitMovesTheShortSha) {
	const std::string repo = make_repo("commit");
	git_head_cache cache;
	const std::string before = settled(cache, repo).short_sha;

	ASSERT_EQ(git(repo, "commit -q --allow-empty -m two"), 0);
	const git_head after = read(cache, repo);
	EXPECT_EQ(after.branch, "main");
	EXPECT_NE(after.short_sha, before);
}

TEST_F(LeshniciGitCache, CreatingABranchIsHeardAndChangesNothing) {
	const std::string repo = make_repo("branch");
	git_head_cache cache;
	EXPECT_EQ(settled(cache, repo).branch, "main");

	ASSERT_EQ(git(repo, "branch side"), 0);
	EXPECT_EQ(read(cache, repo).branch, "main");
	// A nested name creates a directory under refs/heads, which is an entry of
	// the one being watched.
	ASSERT_EQ(git(repo, "checkout -q -b feature/deep"), 0);
	EXPECT_EQ(read(cache, repo).branch, "feature/deep");
	ASSERT_EQ(git(repo, "commit -q --allow-empty -m deep"), 0);
	EXPECT_EQ(read(cache, repo).branch, "feature/deep");
}

TEST_F(LeshniciGitCache, ADetachedHeadAndBack) {
	const std::string repo = make_repo("detach");
	git_head_cache cache;
	const std::string sha = settled(cache, repo).short_sha;

	ASSERT_EQ(git(repo, "checkout -q --detach"), 0);
	const git_head detached = read(cache, repo);
	EXPECT_TRUE(detached.detached);
	EXPECT_EQ(detached.short_sha, sha);

	// A commit on a detached head rewrites HEAD itself.
	ASSERT_EQ(git(repo, "commit -q --allow-empty -m loose"), 0);
	EXPECT_NE(read(cache, repo).short_sha, sha);

	ASSERT_EQ(git(repo, "checkout -q main"), 0);
	EXPECT_EQ(read(cache, repo).branch, "main");
}

TEST_F(LeshniciGitCache, APackedBranchThatMovesIsSeen) {
	// `pack-refs --all` takes the loose ref away; the next commit writes one
	// again, under a `refs/heads/feature/` that may not exist any more.
	const std::string repo = make_repo("packed");
	ASSERT_EQ(git(repo, "checkout -q -b feature/x"), 0);
	ASSERT_EQ(git(repo, "pack-refs --all --prune"), 0);
	git_head_cache cache;
	const std::string packed = settled(cache, repo).short_sha;
	EXPECT_EQ(read(cache, repo).branch, "feature/x");

	ASSERT_EQ(git(repo, "commit -q --allow-empty -m after-pack"), 0);
	EXPECT_NE(read(cache, repo).short_sha, packed);
}

TEST_F(LeshniciGitCache, ALinkedWorktreeHasItsOwnHead) {
	const std::string main_root = make_repo("main");
	const std::string linked = _tmp.file("linked");
	ASSERT_EQ(git(main_root, "worktree add -q -b side '" + linked + "'"), 0);

	git_head_cache in_main, in_linked;
	EXPECT_EQ(settled(in_main, main_root).branch, "main");
	EXPECT_EQ(settled(in_linked, linked).branch, "side");

	// The main worktree moving does not move the linked one, and the other way.
	ASSERT_EQ(git(main_root, "checkout -q -b other"), 0);
	EXPECT_EQ(read(in_main, main_root).branch, "other");
	EXPECT_EQ(read(in_linked, linked).branch, "side");

	ASSERT_EQ(git(linked, "commit -q --allow-empty -m on-side"), 0);
	ASSERT_EQ(git(linked, "checkout -q -b side2"), 0);
	EXPECT_EQ(read(in_linked, linked).branch, "side2");
	EXPECT_EQ(read(in_main, main_root).branch, "other");
}

TEST_F(LeshniciGitCache, AGitdirFileIsFollowedAndWatchedWhereItPoints) {
	// The submodule shape: `.git` is a file naming a gitdir somewhere else.
	const std::string repo = make_repo("gitfile");
	const std::string elsewhere = _tmp.file("separate.git");
	std::filesystem::rename(repo + "/.git", elsewhere);
	write_file(repo + "/.git", "gitdir: " + elsewhere + "\n");

	git_head_cache cache;
	EXPECT_EQ(settled(cache, repo).branch, "main");
	ASSERT_EQ(git(repo, "checkout -q -b moved"), 0);
	EXPECT_EQ(read(cache, repo).branch, "moved");
}

TEST_F(LeshniciGitCache, ASubdirectoryOfTheRepositoryReadsTheSameHead) {
	const std::string repo = make_repo("deep");
	const std::string sub = repo + "/a/b";
	std::filesystem::create_directories(sub);

	git_head_cache cache;
	EXPECT_EQ(settled(cache, sub).branch, "main");
	ASSERT_EQ(git(repo, "checkout -q -b from-below"), 0);
	EXPECT_EQ(read(cache, sub).branch, "from-below");

	// A repository appearing BETWEEN the directory and the old root is the
	// nearer one, and the walk's own directories are what hear it.
	ASSERT_EQ(git(repo + "/a", "init -q"), 0);
	const git_head nested = read(cache, sub);
	EXPECT_TRUE(nested.found);
	EXPECT_EQ(nested.branch, "main");
	EXPECT_TRUE(nested.short_sha.empty()) << "a fresh init is an unborn branch";
}

TEST_F(LeshniciGitCache, LeavingTheRepositoryAndEnteringAnother) {
	const std::string one = make_repo("one");
	const std::string two = make_repo("two");
	ASSERT_EQ(git(two, "checkout -q -b second"), 0);
	const std::string nowhere = _tmp.file("nowhere");
	std::filesystem::create_directories(nowhere);

	git_head_cache cache;
	EXPECT_EQ(settled(cache, one).branch, "main");
	EXPECT_FALSE(read(cache, nowhere).found);
	EXPECT_EQ(read(cache, two).branch, "second");
	EXPECT_EQ(read(cache, one).branch, "main");

	// Not a repository is an answer too, and it is cached and watched like one:
	// `git init` where the shell stands is heard.
	// The directories above are watched too, up to the shared temporary one, and
	// whatever another process makes there is a walk owed: so one read in between
	// two of its changes is what is asked for.
	EXPECT_FALSE(read(cache, nowhere).found);
	bool from_memory = false;
	for (int i = 0; i < 1000 && !from_memory; ++i) {
		const std::size_t walked = cache.resolves();
		EXPECT_FALSE(read(cache, nowhere).found);
		from_memory = cache.resolves() == walked;
	}
	EXPECT_TRUE(from_memory);
	ASSERT_EQ(git(nowhere, "init -q"), 0);
	EXPECT_TRUE(read(cache, nowhere).found);
}

TEST_F(LeshniciGitCache, AHandWrittenHeadIsSeenEvenInPlace) {
	// Not how git writes - git renames a lock file over it - but how a person or
	// another tool may, and the cache must not show the old branch for it.
	const std::string repo = make_repo("inplace");
	ASSERT_EQ(git(repo, "branch other"), 0);
	git_head_cache cache;
	EXPECT_EQ(settled(cache, repo).branch, "main");

	{
		std::fstream head{repo + "/.git/HEAD", std::ios::in | std::ios::out | std::ios::binary};
		ASSERT_TRUE(head.good());
		head.seekp(0);
		head << "ref: refs/heads/other\n";
	}
	EXPECT_EQ(read(cache, repo).branch, "other");
}

TEST_F(LeshniciGitCache, WithoutAWatchEveryReadWalksAndIsStillRight) {
	// What a network filesystem gets: the answer read per call, as before #247.
	const std::string repo = make_repo("nowatch");
	git_head_cache cache;
	cache.allow_watch(false);

	EXPECT_EQ(read(cache, repo).branch, "main");
	EXPECT_EQ(read(cache, repo).branch, "main");
	EXPECT_FALSE(cache.watching());
	EXPECT_EQ(cache.hits(), 0u);
	EXPECT_EQ(cache.resolves(), 2u);

	ASSERT_EQ(git(repo, "checkout -q -b elsewhere"), 0);
	EXPECT_EQ(read(cache, repo).branch, "elsewhere");

	// And turned back on, it caches again.
	cache.allow_watch(true);
	EXPECT_EQ(read(cache, repo).branch, "elsewhere");
	EXPECT_TRUE(cache.watching());
	EXPECT_EQ(read(cache, repo).branch, "elsewhere");
	EXPECT_EQ(cache.hits(), 1u);
}

TEST_F(LeshniciGitCache, AnUnrecognizedLayoutIsNotCached) {
	// A symref in a loose ref is a layout the fast path hands to `git`; the
	// cache must not keep that answer, because it does not know what git read.
	const std::string repo = make_repo("symref");
	git_head_cache cache;
	lesh::leshnici::prompt::git_probe_options options;
	options.budget_ms = 5000;  // a spawn under the sanitizers; see leshnici_git_tests
	ASSERT_EQ(git(repo, "symbolic-ref refs/heads/alias refs/heads/main"), 0);
	ASSERT_EQ(git(repo, "symbolic-ref HEAD refs/heads/alias"), 0);

	const git_head first = cache.read(repo, options);
	EXPECT_TRUE(first.found);
	EXPECT_FALSE(cache.watching());
	const std::size_t walked = cache.resolves();
	(void)cache.read(repo, options);
	EXPECT_EQ(cache.resolves(), walked + 1);
}

TEST_F(LeshniciGitCache, TheProcessCacheIsOneObject) {
	EXPECT_EQ(&lesh::leshnici::prompt::prompt_git_cache(),
	          &lesh::leshnici::prompt::prompt_git_cache());
}

} // namespace
