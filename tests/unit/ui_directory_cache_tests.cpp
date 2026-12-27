// The directory cache (#249): the `$PATH` directories and the directories Tab
// lists, kept until a file watch says their entries changed.
//
// REAL DIRECTORIES, because a watch is the thing under test and a watch needs a
// kernel. Every case asserts the pair the cache exists for: the ANSWER is the one
// the uncached walk gives, and the WORK behind it (`reads`) is what a cache
// should have done - none on a hit, one re-read after a change.

#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "ui/slow_paths.h"
#include "leshper/abi.h"
#include "ui/shell_knowledge.h"
#include "ui/shell_state_knowledge.h"
#include "runtime/shell_state.h"
#include "temp_path.h"
#include "ui_fakes.h"

#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using lesh::ui::command_kind;
using lesh::ui::completion_query;
using lesh::ui::completion_result;
using lesh::ui::directory_cache;
using lesh::ui::directory_listing;
using lesh::ui::shell_completer;

void make_file(const std::string& path, mode_t mode) {
	std::FILE* f = std::fopen(path.c_str(), "w");
	ASSERT_NE(f, nullptr) << path;
	std::fputs("#!/bin/sh\n", f);
	std::fclose(f);
	ASSERT_EQ(::chmod(path.c_str(), mode), 0);
}

void make_executable(const std::string& path) { make_file(path, 0755); }
void make_plain(const std::string& path) { make_file(path, 0644); }

// The working directory, restored however the case ends.
class working_directory {
public:
	working_directory() : _saved(std::filesystem::current_path()) {}
	~working_directory() {
		std::error_code ignored;
		std::filesystem::current_path(_saved, ignored);
	}
	void change(const std::string& to) { std::filesystem::current_path(to); }

private:
	std::filesystem::path _saved;
};

std::vector<std::string> names_of(const directory_listing* listing) {
	std::vector<std::string> out;
	if (listing == nullptr)
		return out;
	for (const directory_listing::row* one = listing->begin(); one != listing->end(); ++one)
		out.emplace_back(listing->name(*one));
	return out;
}

class UiDirectoryCache : public ::testing::Test {
protected:
	[[nodiscard]] std::string dir(std::string_view name) {
		const std::string where = _tmp.file(name);
		std::filesystem::create_directories(where);
		return where;
	}

	lesh::testing::temp_path _tmp;
	directory_cache cache;
};

} // namespace

// ---------------------------------------------------------------------------
// The `$PATH` side: the highlighter's question
// ---------------------------------------------------------------------------

TEST_F(UiDirectoryCache, APathDirectoryIsReadOnceAndThenAnsweredFromMemory) {
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");

	EXPECT_TRUE(cache.path_has_command(bin, "tool"));
	EXPECT_EQ(cache.reads(), 1u);
	EXPECT_TRUE(cache.path_watching());
	for (int i = 0; i < 5; ++i) {
		EXPECT_TRUE(cache.path_has_command(bin, "tool"));
		EXPECT_FALSE(cache.path_has_command(bin, "to"));
		EXPECT_FALSE(cache.path_has_command(bin, "tools"));
	}
	EXPECT_EQ(cache.reads(), 1u);
}

TEST_F(UiDirectoryCache, AFileCreatedInAPathDirectoryIsSeen) {
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");
	EXPECT_FALSE(cache.path_has_command(bin, "fresh"));
	make_executable(bin + "/fresh");
	EXPECT_TRUE(cache.path_has_command(bin, "fresh"));
	EXPECT_EQ(cache.reads(), 2u);
}

TEST_F(UiDirectoryCache, AFileRemovedFromAPathDirectoryIsGone) {
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");
	EXPECT_TRUE(cache.path_has_command(bin, "tool"));
	ASSERT_EQ(::unlink((bin + "/tool").c_str()), 0);
	EXPECT_FALSE(cache.path_has_command(bin, "tool"));
}

TEST_F(UiDirectoryCache, AFileRenamedInAPathDirectoryMovesItsName) {
	const std::string bin = dir("bin");
	make_executable(bin + "/old");
	EXPECT_TRUE(cache.path_has_command(bin, "old"));
	ASSERT_EQ(::rename((bin + "/old").c_str(), (bin + "/new").c_str()), 0);
	EXPECT_FALSE(cache.path_has_command(bin, "old"));
	EXPECT_TRUE(cache.path_has_command(bin, "new"));
}

TEST_F(UiDirectoryCache, ARenameIntoAPathDirectoryFromOutsideIsSeen) {
	const std::string bin = dir("bin");
	const std::string elsewhere = dir("staging");
	make_executable(elsewhere + "/arrived");
	EXPECT_FALSE(cache.path_has_command(bin, "arrived"));
	ASSERT_EQ(::rename((elsewhere + "/arrived").c_str(), (bin + "/arrived").c_str()), 0);
	EXPECT_TRUE(cache.path_has_command(bin, "arrived"));
}

TEST_F(UiDirectoryCache, AChangeInOnePathDirectoryRereadsOnlyThatWatch) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	make_executable(b + "/deep");
	const std::string path = a + ":" + b;
	EXPECT_TRUE(cache.path_has_command(path, "deep"));
	EXPECT_EQ(cache.reads(), 2u);
	make_executable(a + "/new");
	EXPECT_TRUE(cache.path_has_command(path, "new"));
	// The drain says "entries changed", never which directory: both are
	// re-read, lazily - `new` is found in `a`, so `b` waits for a question that
	// needs it.
	EXPECT_EQ(cache.reads(), 3u);
	EXPECT_TRUE(cache.path_has_command(path, "deep"));
	EXPECT_EQ(cache.reads(), 4u);
}

TEST_F(UiDirectoryCache, ADirectoryOrAPlainFileIsNotACommand) {
	const std::string bin = dir("bin");
	make_plain(bin + "/notes");
	std::filesystem::create_directories(bin + "/sub");
	EXPECT_FALSE(cache.path_has_command(bin, "notes"));
	EXPECT_FALSE(cache.path_has_command(bin, "sub"));
}

TEST_F(UiDirectoryCache, ASymlinkToAnExecutableIsACommand) {
	const std::string bin = dir("bin");
	const std::string real = dir("real");
	make_executable(real + "/target");
	ASSERT_EQ(::symlink((real + "/target").c_str(), (bin + "/link").c_str()), 0);
	EXPECT_TRUE(cache.path_has_command(bin, "link"));
}

TEST_F(UiDirectoryCache, AChmodIsSeenAtTheNextCommandBoundary) {
	// THE KEPT KIND. A watch on a directory does not hear a chmod on a file in it,
	// so the kind stays as it was until a command runs - which is where this
	// shell's own `chmod +x` (or a `hash -r`) would have been.
	const std::string bin = dir("bin");
	make_plain(bin + "/script");
	EXPECT_FALSE(cache.path_has_command(bin, "script"));
	ASSERT_EQ(::chmod((bin + "/script").c_str(), 0755), 0);
	EXPECT_FALSE(cache.path_has_command(bin, "script"));
	cache.command_boundary();
	EXPECT_TRUE(cache.path_has_command(bin, "script"));
	EXPECT_EQ(cache.reads(), 1u) << "a kind re-resolved is a stat, not a re-read";
}

TEST_F(UiDirectoryCache, ADifferentPathRetargetsTheSide) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	make_executable(a + "/only_a");
	make_executable(b + "/only_b");
	EXPECT_TRUE(cache.path_has_command(a, "only_a"));
	EXPECT_FALSE(cache.path_has_command(a, "only_b"));
	// `PATH=b` - an assignment, an export, a function's local: the value is what
	// changed, and the value is what the cache compares.
	EXPECT_TRUE(cache.path_has_command(b, "only_b"));
	EXPECT_FALSE(cache.path_has_command(b, "only_a"));
	// And back again: re-targeted, re-read, still right.
	EXPECT_TRUE(cache.path_has_command(a, "only_a"));
	EXPECT_EQ(cache.reads(), 3u);
}

TEST_F(UiDirectoryCache, AnAbsentPathDirectoryIsRetriedAtTheNextCommandBoundary) {
	const std::string later = _tmp.file("later");
	EXPECT_FALSE(cache.path_has_command(later, "tool"));
	std::filesystem::create_directories(later);
	make_executable(later + "/tool");
	// Not probed per keystroke: absent until a command has run.
	EXPECT_FALSE(cache.path_has_command(later, "tool"));
	cache.command_boundary();
	EXPECT_TRUE(cache.path_has_command(later, "tool"));
}

TEST_F(UiDirectoryCache, WarmingAtTheBoundaryTakesTheColdReadOffTheKeystroke) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	make_executable(b + "/deep");
	const std::string path = a + ":" + b + ":" + _tmp.file("absent");
	cache.warm_path(path);
	EXPECT_EQ(cache.reads(), 2u);
	EXPECT_FALSE(cache.path_has_command(path, "nothing"));
	EXPECT_TRUE(cache.path_has_command(path, "deep"));
	EXPECT_EQ(cache.reads(), 2u) << "the keystroke after a warm read nothing";
	// And with nothing changed, warming again is a drain and no read.
	cache.command_boundary();
	cache.warm_path(path);
	EXPECT_EQ(cache.reads(), 2u);
	make_executable(a + "/fresh");
	cache.warm_path(path);
	EXPECT_EQ(cache.reads(), 4u);
	EXPECT_TRUE(cache.path_has_command(path, "fresh"));
	EXPECT_EQ(cache.reads(), 4u);
}

TEST_F(UiDirectoryCache, WithAWarmOwedTheHighlighterStatsAndReadsNothing) {
	// #356: the boundary owes the warm and the prompt goes up first. A keystroke
	// in between is answered right, one `stat` per directory, and leaves every
	// read to the warm.
	const std::string a = dir("a");
	const std::string b = dir("b");
	make_executable(b + "/deep");
	make_plain(a + "/plain");
	const std::string path = a + ":" + _tmp.file("absent") + ":" + b;
	cache.owe_warm();
	EXPECT_TRUE(cache.path_has_command(path, "deep"));
	EXPECT_FALSE(cache.path_has_command(path, "plain"));
	EXPECT_FALSE(cache.path_has_command(path, "nothing"));
	EXPECT_EQ(cache.reads(), 0u) << "a cold keystroke read a directory";
	EXPECT_FALSE(cache.path_watching()) << "a cold keystroke established the watch";
	EXPECT_TRUE(cache.warm_owed());
}

TEST_F(UiDirectoryCache, TheWarmReadsOneDirectoryPerStep) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	const std::string c = dir("c");
	make_executable(c + "/late");
	const std::string path = a + ":" + _tmp.file("absent") + ":" + b + ":" + c;
	cache.owe_warm();
	EXPECT_FALSE(cache.warm_step(path));
	EXPECT_EQ(cache.reads(), 1u);
	// A keystroke between two steps: `a` from memory, `c` by `stat`.
	EXPECT_TRUE(cache.path_has_command(path, "late"));
	EXPECT_EQ(cache.reads(), 1u);
	// The absent element costs no step of its own.
	EXPECT_FALSE(cache.warm_step(path));
	EXPECT_EQ(cache.reads(), 2u);
	// A file that arrives mid-warm is in the read that follows it.
	make_executable(c + "/arrived");
	EXPECT_TRUE(cache.warm_step(path));
	EXPECT_EQ(cache.reads(), 3u);
	EXPECT_FALSE(cache.warm_owed());
	EXPECT_TRUE(cache.path_has_command(path, "arrived"));
	EXPECT_TRUE(cache.path_has_command(path, "late"));
	EXPECT_EQ(cache.reads(), 3u) << "the warm cache read again on a keystroke";
	// Nothing owed: a step is free.
	EXPECT_TRUE(cache.warm_step(path));
	EXPECT_EQ(cache.reads(), 3u);
}

TEST_F(UiDirectoryCache, APathChangedMidWarmRestartsIt) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	const std::string c = dir("c");
	make_executable(c + "/only_c");
	cache.owe_warm();
	EXPECT_FALSE(cache.warm_step(a + ":" + b));
	EXPECT_EQ(cache.reads(), 1u);
	// `PATH=c:b` ran meanwhile: the side is re-targeted and the warm walks it.
	const std::string changed = c + ":" + b;
	EXPECT_TRUE(cache.path_has_command(changed, "only_c"));
	EXPECT_FALSE(cache.warm_step(changed));
	EXPECT_TRUE(cache.warm_step(changed));
	EXPECT_EQ(cache.reads(), 3u);
	EXPECT_TRUE(cache.path_has_command(changed, "only_c"));
	EXPECT_EQ(cache.reads(), 3u);
}

TEST_F(UiDirectoryCache, TabWithAWarmOwedReadsWhatItLists) {
	// Completion needs whole listings, so a cold Tab reads them on demand, as it
	// did before #356 - and the warm that follows finds them loaded.
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");
	cache.owe_warm();
	ASSERT_EQ(cache.sync_path(bin), 1u);
	EXPECT_EQ(names_of(cache.path_listing(0)), (std::vector<std::string>{"tool"}));
	EXPECT_EQ(cache.reads(), 1u);
	EXPECT_TRUE(cache.warm_step(bin));
	EXPECT_EQ(cache.reads(), 1u);
}

TEST_F(UiDirectoryCache, ARelativePathElementIsNeverCached) {
	const std::string here = dir("here");
	const std::string there = dir("there");
	make_executable(here + "/local");
	working_directory cwd;
	cwd.change(here);
	EXPECT_TRUE(cache.path_has_command(".", "local"));
	EXPECT_TRUE(cache.path_has_command("", "local")) << "an empty element is `.`";
	cwd.change(there);
	EXPECT_FALSE(cache.path_has_command(".", "local"));
	EXPECT_EQ(cache.reads(), 0u) << "a relative element is a stat, as before #249";
}

TEST_F(UiDirectoryCache, ADirectoryReplacedWholesaleIsWatchedAgain) {
	const std::string bin = dir("bin");
	make_executable(bin + "/v1");
	EXPECT_TRUE(cache.path_has_command(bin, "v1"));
	std::filesystem::remove_all(bin);
	const std::string staged = dir("bin.new");
	make_executable(staged + "/v2");
	ASSERT_EQ(::rename(staged.c_str(), bin.c_str()), 0);
	EXPECT_FALSE(cache.path_has_command(bin, "v1"));
	EXPECT_TRUE(cache.path_has_command(bin, "v2"));
	// And the new directory is the one being watched now.
	make_executable(bin + "/v3");
	EXPECT_TRUE(cache.path_has_command(bin, "v3"));
}

TEST_F(UiDirectoryCache, WithNoWatchEveryAnswerIsTheUncachedOne) {
	cache.allow_watch(false);
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");
	EXPECT_TRUE(cache.path_has_command(bin, "tool"));
	make_executable(bin + "/fresh");
	EXPECT_TRUE(cache.path_has_command(bin, "fresh"));
	ASSERT_EQ(::chmod((bin + "/fresh").c_str(), 0644), 0);
	EXPECT_FALSE(cache.path_has_command(bin, "fresh")) << "no kept kind without a watch";
	EXPECT_FALSE(cache.path_watching());
	EXPECT_EQ(cache.watches_opened(), 0u);
	EXPECT_EQ(cache.reads(), 0u) << "the uncached highlighter stats; it never reads";
}

// ---------------------------------------------------------------------------
// The listing side: what Tab walks
// ---------------------------------------------------------------------------

TEST_F(UiDirectoryCache, AListingIsReadOnceAndSorted) {
	const std::string d = dir("d");
	make_plain(d + "/b");
	make_plain(d + "/a");
	make_plain(d + "/c");
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a", "b", "c"}));
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a", "b", "c"}));
	EXPECT_EQ(cache.reads(), 1u);
	EXPECT_TRUE(cache.listing_watching());
}

TEST_F(UiDirectoryCache, AListingHearsCreateRemoveAndRename) {
	const std::string d = dir("d");
	make_plain(d + "/a");
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a"}));
	make_plain(d + "/b");
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a", "b"}));
	ASSERT_EQ(::unlink((d + "/a").c_str()), 0);
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"b"}));
	ASSERT_EQ(::rename((d + "/b").c_str(), (d + "/z").c_str()), 0);
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"z"}));
	EXPECT_EQ(cache.reads(), 4u);
}

TEST_F(UiDirectoryCache, TheWorkingDirectoryListingFollowsCd) {
	const std::string one = dir("one");
	const std::string two = dir("two");
	make_plain(one + "/in_one");
	make_plain(two + "/in_two");
	working_directory cwd;
	cwd.change(one);
	EXPECT_EQ(names_of(cache.listing("")), (std::vector<std::string>{"in_one"}));
	EXPECT_EQ(names_of(cache.listing("")), (std::vector<std::string>{"in_one"}));
	EXPECT_EQ(cache.reads(), 1u);
	cwd.change(two);
	EXPECT_EQ(names_of(cache.listing("")), (std::vector<std::string>{"in_two"}));
	make_plain(two + "/later");
	EXPECT_EQ(names_of(cache.listing("")), (std::vector<std::string>{"in_two", "later"}));
}

TEST_F(UiDirectoryCache, MoreDirectoriesThanTheSideKeepsStillAnswerRight) {
	std::vector<std::string> dirs;
	for (std::size_t i = 0; i < directory_cache::kMaxListings + 3; ++i) {
		dirs.push_back(dir("d" + std::to_string(i)));
		make_plain(dirs.back() + "/f" + std::to_string(i));
	}
	for (int round = 0; round < 2; ++round)
		for (std::size_t i = 0; i < dirs.size(); ++i)
			EXPECT_EQ(names_of(cache.listing(dirs[i])),
			          (std::vector<std::string>{"f" + std::to_string(i)}));
}

TEST_F(UiDirectoryCache, AnUnreadableDirectoryIsNoListing) {
	EXPECT_EQ(cache.listing(_tmp.file("missing")), nullptr);
}

TEST_F(UiDirectoryCache, WithNoWatchAListingIsReadEveryTime) {
	cache.allow_watch(false);
	const std::string d = dir("d");
	make_plain(d + "/a");
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a"}));
	EXPECT_EQ(names_of(cache.listing(d)), (std::vector<std::string>{"a"}));
	EXPECT_EQ(cache.reads(), 2u);
	EXPECT_FALSE(cache.listing_watching());
}

// ---------------------------------------------------------------------------
// Through the completer and the host: the answers are the uncached ones
// ---------------------------------------------------------------------------

namespace {

std::vector<std::string> complete_texts(const shell_completer& completer, std::string_view line) {
	completion_result result;
	completer.complete(completion_query{line, line.size()}, result);
	std::vector<std::string> out;
	for (const auto& one : result.candidates)
		out.push_back(one.text);
	return out;
}

} // namespace

TEST_F(UiDirectoryCache, CommandCompletionAgreesWithTheUncachedWalk) {
	const std::string a = dir("a");
	const std::string b = dir("b");
	make_executable(a + "/grep");
	make_executable(a + "/grok");
	make_plain(a + "/gravel");
	std::filesystem::create_directories(a + "/gdir");
	make_executable(b + "/grep");
	make_executable(b + "/git");
	// THE REAL ADAPTER, because the two walks ask it different questions: the
	// uncached one takes `enumerate`'s split, the cached one the value - and the
	// split and the value have to be the same `$PATH`.
	lesh::runtime::shell_state state;
	ASSERT_TRUE(state.set("PATH", a + ":" + b));
	const lesh::ui::shell_state_knowledge shell{state};
	const shell_completer cached{&shell, cache};
	const shell_completer uncached{&shell};
	EXPECT_EQ(complete_texts(cached, "gr"), (std::vector<std::string>{"grep", "grok"}));
	EXPECT_EQ(complete_texts(cached, "g"), complete_texts(uncached, "g"));
	EXPECT_EQ(complete_texts(cached, "gr"), complete_texts(uncached, "gr"));
	EXPECT_EQ(complete_texts(cached, ""), complete_texts(uncached, ""));
	const std::size_t reads = cache.reads();
	(void)complete_texts(cached, "gr");
	EXPECT_EQ(cache.reads(), reads);
	make_executable(b + "/grunt");
	EXPECT_EQ(complete_texts(cached, "gr"), (std::vector<std::string>{"grep", "grok", "grunt"}));
	// `PATH=b` run by the shell: the next Tab walks `b` alone.
	ASSERT_TRUE(state.set("PATH", b));
	EXPECT_EQ(complete_texts(cached, "gr"), (std::vector<std::string>{"grep", "grunt"}));
	EXPECT_EQ(complete_texts(cached, "gr"), complete_texts(uncached, "gr"));
}

TEST_F(UiDirectoryCache, PathCompletionAgreesWithTheUncachedWalk) {
	const std::string d = dir("d");
	make_plain(d + "/file.txt");
	make_executable(d + "/run.sh");
	make_plain(d + "/.hidden");
	std::filesystem::create_directories(d + "/sub");
	ASSERT_EQ(::symlink("file.txt", (d + "/link").c_str()), 0);
	const shell_completer cached{nullptr, cache};
	const shell_completer uncached{nullptr};
	for (const std::string& line : {std::string{"ls " + d + "/"}, std::string{"ls " + d + "/s"},
	                                std::string{"ls " + d + "/."}, std::string{"ls " + d + "/r"}}) {
		completion_result a;
		completion_result b;
		cached.complete(completion_query{line, line.size()}, a);
		uncached.complete(completion_query{line, line.size()}, b);
		ASSERT_EQ(a.candidates.size(), b.candidates.size()) << line;
		for (std::size_t i = 0; i < a.candidates.size(); ++i) {
			EXPECT_EQ(a.candidates[i].text, b.candidates[i].text) << line;
			EXPECT_EQ(a.candidates[i].kind, b.candidates[i].kind) << line << " " << a.candidates[i].text;
		}
	}
	EXPECT_EQ(cache.reads(), 1u);
}

TEST_F(UiDirectoryCache, TheHostClassifiesThroughTheCache) {
	const std::string bin = dir("bin");
	make_executable(bin + "/tool");
	lesh::testing::fake_knowledge shell;
	shell.set_path(bin);
	shell.define("tool_alias", command_kind::alias);
	EXPECT_EQ(lesh::ui::classify_command_name(shell, "tool", &cache), command_kind::external);
	EXPECT_EQ(lesh::ui::classify_command_name(shell, "tool_alias", &cache), command_kind::alias);
	EXPECT_EQ(lesh::ui::classify_command_name(shell, "nope", &cache), command_kind::unknown);
	shell.set_path(_tmp.file("elsewhere"));
	EXPECT_EQ(lesh::ui::classify_command_name(shell, "tool", &cache), command_kind::unknown);
	shell.unset_path();
	EXPECT_EQ(lesh::ui::classify_command_name(shell, "tool", &cache), command_kind::unknown);
}

// ---------------------------------------------------------------------------
// The answer that may not wait (#462). `dead` stands for a mount whose server is
// gone: everything in it is there and executable, so an answer about it is proof
// that it was asked.
// ---------------------------------------------------------------------------

TEST_F(UiDirectoryCache, APathIsWalkedToTheMountAndNoFurther) {
	const std::string dead = std::filesystem::canonical(dir("dead")).string();
	const std::string root = std::filesystem::path{dead}.parent_path().string();
	make_executable(dead + "/tool");
	std::filesystem::create_directories(root + "/a/b");
	std::filesystem::create_symlink("../dead", root + "/a/relative");
	std::filesystem::create_symlink(dead + "/tool", root + "/a/absolute");
	std::filesystem::create_symlink("loop", root + "/a/loop");

	lesh::ui::local_paths local;
	EXPECT_TRUE(local.reaches(dead + "/tool", ""));
	local.refuse(dead);
	EXPECT_FALSE(local.reaches(dead, ""));
	EXPECT_FALSE(local.reaches(dead + "/tool", ""));
	EXPECT_FALSE(local.reaches(root + "/a/relative/tool", ""));
	EXPECT_FALSE(local.reaches(root + "/a/absolute", ""));
	EXPECT_FALSE(local.reaches(root + "/a/b/../../dead/tool", ""));
	EXPECT_FALSE(local.reaches("./tool", dead));
	EXPECT_FALSE(local.reaches("../../dead/tool", root + "/a/b"));
	EXPECT_FALSE(local.reaches("tool", "")) << "relative to nobody knows where";
	EXPECT_TRUE(local.reaches(root + "/a/b/../loop/x", "")) << "ELOOP is an answer";
	EXPECT_TRUE(local.reaches(root + "/nothing/here", ""));
	EXPECT_TRUE(local.reaches("../a", root + "/a"));

	// WHAT THE WALK REMEMBERS IS NEVER OLDER THAN THE TABLE, which is read again
	// after a second, or a command.
	static lesh::ui::local_paths::clock::time_point now{};
	local.set_clock([] { return now; });
	const auto move_there = [&] {
		std::filesystem::remove_all(root + "/a/b");
		std::filesystem::create_symlink("../dead", root + "/a/b");
	};
	local.expire();
	EXPECT_TRUE(local.reaches(root + "/a/b/tool", ""));
	move_there();
	now += lesh::ui::local_paths::k_fresh;
	EXPECT_FALSE(local.reaches(root + "/a/b/tool", ""));
}

TEST_F(UiDirectoryCache, ACommandIsAnsweredWithoutAskingADeadMount) {
	const std::string bin = dir("bin");
	const std::string dead = std::filesystem::canonical(dir("dead")).string();
	make_executable(bin + "/tool");
	make_executable(dead + "/far");
	std::filesystem::create_symlink(dead + "/far", bin + "/link");
	lesh::testing::fake_knowledge shell;
	shell.define("ll", command_kind::alias);
	shell.set_variable("PWD", dead);
	lesh::ui::editor_host host{&shell, nullptr, &cache};
	cache.set_slow(&host.slow());
	host.slow().table().refuse(dead);

	// An accepted line's last frame, and a key: one answer.
	const auto at_once = [&](std::string_view name) -> std::string {
		std::uint32_t kind = 99;
		const std::uint32_t typed = host.classify_command(name);
		if (!host.classify_command_at_once(name, kind))
			return typed == lesh::leshper::host::k_not_known ? "not known" : "known to a key alone";
		EXPECT_EQ(typed, kind) << name;
		return kind == LESH_COMMAND_EXTERNAL  ? "external"
		       : kind == LESH_COMMAND_ALIAS   ? "alias"
		       : kind == LESH_COMMAND_UNKNOWN ? "unknown"
		                                      : "?";
	};
	// Read by the keys, and warm: the listing answers where it can.
	for (const bool warm : {false, true}) {
		if (warm)
			cache.warm_path(bin);
		shell.set_path(bin);
		EXPECT_EQ(at_once("ll"), "alias");
		EXPECT_EQ(at_once("tool"), "external");
		EXPECT_EQ(at_once("nothing"), "unknown");
		EXPECT_EQ(at_once("link"), "not known") << "a link into the mount";
		EXPECT_EQ(at_once(bin + "/tool"), "external");
		EXPECT_EQ(at_once("./far"), "not known");
		// A mount on `$PATH` hides nothing behind it, and leaves the rest open.
		shell.set_path(dead + ":" + bin);
		EXPECT_EQ(at_once("tool"), "external");
		EXPECT_EQ(at_once("nothing"), "not known");
	}
}

// Many kinds asked for come from one read of the directory (#334) and not from
// `access` for each, and must be what `access` says.
TEST_F(UiDirectoryCache, TheKindsOfAWholeDirectoryAreWhatAccessAnswers) {
	const std::string where = dir("many");
	constexpr mode_t modes[] = {0755, 0644, 0100, 0011, 0600, 0, 0750};
	for (int i = 0; i < 300; ++i)
		make_file(where + "/f" + std::to_string(i), modes[i % 7]);
	make_plain(where + "/caf\xc3\xa9 \xf0\x9f\x90\x9a");
	std::filesystem::create_directory(where + "/d");
	std::filesystem::create_symlink("f0", where + "/link");
	std::filesystem::create_symlink("d", where + "/link-dir");
	std::filesystem::create_symlink("nowhere", where + "/link-dead");
#ifdef __APPLE__
	const std::string acl = "/bin/chmod +a 'everyone allow execute' '" + where + "/f1' && "
	                        "/bin/chmod +a 'everyone deny execute' '" + where + "/f0'";
	ASSERT_EQ(std::system(acl.c_str()), 0);
#endif
	bool with_kinds = false;
	const auto check = [&](const char* when) {
		const directory_listing* const listing = cache.listing(where, with_kinds);
		ASSERT_NE(listing, nullptr);
		EXPECT_EQ(listing->size(), 305u);
		listing->expect(listing->size());
		for (const directory_listing::row* one = listing->begin(); one != listing->end(); ++one) {
			const std::string full = where + "/" + std::string{listing->name(*one)};
			struct ::stat info {};
			std::uint8_t want = 0;
			if (std::filesystem::is_symlink(full))
				want |= lesh::ui::entry_symlink;
			if (::stat(full.c_str(), &info) == 0) {
				if (S_ISDIR(info.st_mode))
					want |= lesh::ui::entry_directory;
				else if (::access(full.c_str(), X_OK) == 0)
					want |= lesh::ui::entry_executable;
			}
			EXPECT_EQ(listing->kind_of(*one), want) << when << " " << full;
		}
	};
	check("first");
	ASSERT_EQ(::chmod((where + "/f1").c_str(), 0755), 0);
	ASSERT_EQ(::chmod((where + "/f7").c_str(), 0644), 0);
	cache.command_boundary();
	check("after a command");
	cache.allow_watch(false);
	check("not kept");
	ASSERT_EQ(::chmod((where + "/f7").c_str(), 0755), 0);
	check("not kept, changed");
	with_kinds = true;
	check("with the names, not kept");
	cache.allow_watch(true);
	check("with the names, kept");
	ASSERT_EQ(::chmod((where + "/f7").c_str(), 0644), 0);
	std::filesystem::remove(where + "/f8");
	make_executable(where + "/f8");
	cache.command_boundary();
	check("with the names, after a command");
}

// One read for the names and the kinds (#334) lists what `readdir` lists, as
// `d_type` calls it, on every filesystem there is here.
TEST_F(UiDirectoryCache, NamesReadWithTheirKindsAreTheNamesReadAlone) {
	const std::string where = dir("one-read");
	make_executable(where + "/.hidden");
	std::filesystem::create_symlink("nowhere", where + "/dead");
	ASSERT_EQ(::mkfifo((where + "/fifo").c_str(), 0600), 0);
	(void)dir("one-read/none");
	directory_cache other;
	other.allow_watch(false);
	cache.allow_watch(false);
	// What is different between the two reads, or nothing.
	const auto difference = [&](const std::string& path) -> std::string {
		const directory_listing* const alone = cache.listing(path);
		const directory_listing* const both = other.listing(path, true);
		if (alone == nullptr || both == nullptr)
			return alone == both ? "" : "only one could be read";
		if (alone->size() != both->size())
			return std::to_string(alone->size()) + " and " + std::to_string(both->size()) + " names";
		for (std::size_t i = 0; i < alone->size(); ++i) {
			const directory_listing::row& a = alone->begin()[i];
			const directory_listing::row& b = both->begin()[i];
			// DT_UNKNOWN is `/dev/fd`, which the one read does know.
			if (alone->name(a) != both->name(b) || (a.type != DT_UNKNOWN && a.type != b.type)
			    || alone->kind_of(a) != both->kind_of(b))
				return std::string{alone->name(a)} + " and " + std::string{both->name(b)};
		}
		return "";
	};
	for (const std::string& path : {where, where + "/none", where + "/fifo", where + "/absent"})
		EXPECT_EQ(difference(path), "") << path;
	// The machine's own change between two reads - every terminal is a name in
	// /dev. A reader that is wrong is wrong every time.
	for (const char* const path : {"/", "/dev", "/usr/bin", "/etc", "/usr", "/Volumes", "/System/Volumes/Data",
	                               "/System/Volumes/VM"}) {  // mounted noexec
		const auto began = std::chrono::steady_clock::now();
		std::string found = difference(path);
		while (!found.empty() && std::chrono::steady_clock::now() - began < std::chrono::seconds{10})
			found = difference(path);
		EXPECT_EQ(found, "") << path;
	}
}

// What a child said of a slow directory (#477) is all that is known of it: nobody
// opens anything for the kinds. The child's are wrong here on purpose.
TEST_F(UiDirectoryCache, AListingAChildToldIsNeverReadForItsKinds) {
	const std::string where = dir("told");
	std::string names;
	std::string kinds;
	for (int i = 0; i < 40; ++i) {
		const std::string name = "f" + std::to_string(i);
		make_plain(where + "/" + name);
		names += where + "/" + name + '\0';
		kinds += i % 2 == 0 ? 'x' : '?';
	}
	directory_listing listing;
	listing.told(names, kinds);
	ASSERT_EQ(listing.size(), 40u);
	EXPECT_FALSE(listing.wants_count());
	listing.expect(listing.size());
	std::size_t executable = 0;
	std::size_t unsaid = 0;
	for (const directory_listing::row* one = listing.begin(); one != listing.end(); ++one) {
		executable += listing.kind_of(*one) == lesh::ui::entry_executable;
		unsaid += listing.kind_of(*one) == lesh::ui::entry_unsaid;
	}
	EXPECT_EQ(executable, 20u);
	EXPECT_EQ(unsaid, 20u);
}
