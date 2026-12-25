#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/fish_completion.h"
#include "ui/history/directories.h"
#include "ui/history/store.h"
#include "ui/history_search.h"
#include "ui/usage.h"

#include "leshtl_print.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// WHAT IS USED MOST GOES FIRST (#461): the real completer, providers and
// directory table over a made-up history, with a clock of the test's own.

using namespace lesh;
using namespace lesh::ui;

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kNow = 2'000'000'000;
constexpr std::uint64_t kHour = 3600;
constexpr std::uint64_t kDay = 24 * kHour;

std::uint64_t g_now = kNow;

class tables final : public shell_knowledge {
public:
	struct alias_table final : syntax::alias_source {
		std::map<std::string, std::string> named;
		bool lookup_alias(std::string_view name, std::string_view& value) const override {
			const auto found = named.find(std::string{name});
			if (found == named.end())
				return false;
			value = found->second;
			return true;
		}
	};
	alias_table table;
	std::vector<std::string> builtins;
	std::map<std::string, std::string> variables;
	std::string path_directory;

	[[nodiscard]] const syntax::alias_source* aliases() const override { return &table; }
	[[nodiscard]] command_kind classify(std::string_view) const override { return command_kind::unknown; }
	[[nodiscard]] bool path(std::string_view& out) const override {
		out = path_directory;
		return !path_directory.empty();
	}
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = variables.find(std::string{name});
		if (found == variables.end())
			return false;
		out = found->second;
		return true;
	}
	void enumerate(name_domain which, tl::vector<tl::small_string>& into) const override {
		if (which == name_domain::builtin)
			for (const std::string& one : builtins)
				into.emplace_back(one);
		if (which == name_domain::alias)
			for (const auto& [name, value] : table.named)
				into.emplace_back(name);
	}
};

struct line {
	std::string text;
	std::string cwd = "/elsewhere";
	std::uint64_t when = kNow - 2 * kDay;
	std::int32_t exit_code = 0;
	std::uint32_t runs = 1;
};

// Newest first is oldest last: the counting does not care.
class made_up final : public history_source {
public:
	std::vector<line> lines;

	void for_each_newest_first(tl::function_ref<bool(std::string_view)> fn) const override {
		for (const line& one : lines)
			if (!fn(one.text))
				return;
	}
	struct cursor final : history_cursor {
		const std::vector<line>* over = nullptr;
		std::size_t at = 0;
		bool next(std::string_view& entry) override {
			item one;
			if (!next_item(one))
				return false;
			entry = one.text;
			return true;
		}
		bool next_item(item& entry) override {
			if (at == over->size())
				return false;
			const line& one = (*over)[at++];
			entry = {one.text, one.cwd, false, one.when, one.exit_code, -1, one.runs};
			return true;
		}
	};
	[[nodiscard]] tl::unique<history_cursor> open_cursor() const override {
		tl::unique<cursor> made = tl::make_unique<cursor>();
		made->over = &lines;
		return made;
	}

	void ran(std::size_t times, line one) {
		for (std::size_t i = 0; i < times; ++i)
			lines.push_back(one);
	}
};

using names = std::vector<std::string>;

class UiUsage : public ::testing::Test {
protected:
	UiUsage() {
		g_now = kNow;
		tl::vector<tl::small_string> none;
		providers.set_fish(tl::make_unique<fish_completions>(std::move(none)));
		completer.set_providers(&providers);
		completer.set_usage(&usage);
		usage.attach(&history, &visited);
		usage.set_clock([]() -> std::uint64_t { return g_now; });
		shell.variables["PWD"] = "/work";
		shell.builtins = {"gate", "gcc", "gdb", "gimp", "git", "gitk", "go", "grep", "legit"};
	}

	names ask(std::string_view text, bool open = false, bool follows = false) {
		completion_query query{text, text.size()};
		query.settings = &settings;
		query.popup = true;
		query.open = open;
		query.follows = follows;
		completer.complete(query, answer);
		names out;
		for (const candidate& one : answer.candidates)
			out.emplace_back(std::string_view{one.text});
		return out;
	}
	static names first(names all, std::size_t count) {
		all.resize(std::min(all.size(), count));
		return all;
	}

	tables shell;
	made_up history;
	history::directory_store visited;
	directory_cache cache;
	provider_registry providers;
	shell_completer completer{&shell, cache};
	completion_usage usage;
	leshper::completion_settings settings;
	completion_result answer;
};

} // namespace

TEST_F(UiUsage, WithNothingUsedTheListIsAsItWas) {
	EXPECT_EQ(ask("g"), (names{"gate", "gcc", "gdb", "gimp", "git", "gitk", "go", "grep"}));
}

TEST_F(UiUsage, TheCommandsRunMostGoFirstWhereverTheLineRunsThem) {
	history.ran(1, {.text = "FOO=1 sudo git -C ../x commit -m 'go go go'"});
	history.ran(1, {.text = "cat x | grep y && git status"});
	history.ran(1, {.text = "for f in a b; do\n  git add $f\n  echo $(grep x $f)\ndone"});
	history.ran(1, {.text = "gdb ./x"});
	history.ran(9, {.text = "gate up", .exit_code = 127});
	history.ran(9, {.text = "echo gimp # gcc"});
	history.ran(9, {.text = "/opt/go run"});
	EXPECT_EQ(ask("g"), (names{"git", "grep", "gdb", "gate", "gcc", "gimp", "gitk", "go"}));
	// It takes nothing's place in a looser match: `legit` is no prefix's rival.
	history.ran(9, {.text = "legit"});
	EXPECT_EQ(ask("gi"), (names{"git", "gimp", "gitk"}));
}

TEST_F(UiUsage, AgeAndTheCurrentDirectoryWeighAndFiveMoveAtMost) {
	history.ran(3, {.text = "gate", .when = kNow - 29 * kDay});     // 3 x 0.25
	history.ran(2, {.text = "gcc", .when = kNow - 60});              // 2 x 4
	history.ran(3, {.text = "gdb", .when = kNow - 3 * kDay});        // 3 x 0.5
	history.ran(1, {.text = "gimp", .cwd = "/work", .when = kNow - 3 * kDay});  // 4 x 0.5
	history.ran(1, {.text = "gitk", .when = kNow - 3 * kDay});       // 0.5
	history.ran(5, {.text = "grep", .when = kNow - 3 * kDay});       // 2.5
	EXPECT_EQ(ask("g"), (names{"gcc", "grep", "gimp", "gdb", "gate", "git", "gitk", "go"}));
}

TEST_F(UiUsage, TheRunsOfALineCountAndHalveWithEveryMonth) {
	history.ran(1, {.text = "gate old", .when = kNow - 365 * kDay, .runs = 100});
	history.ran(1, {.text = "gcc x", .when = kNow - 2 * kHour, .runs = 3});
	history.ran(1, {.text = "gdb x", .when = kNow - 2 * kHour, .runs = 5});
	history.ran(4, {.text = "gimp", .when = kNow - 2 * kHour});
	// As long ago: 100 halved twice is less than 30.
	history.ran(1, {.text = "grep x", .when = kNow - 65 * kDay, .runs = 100});
	history.ran(1, {.text = "go x", .when = kNow - 20 * kDay, .runs = 30});
	EXPECT_EQ(ask("g"), (names{"gdb", "gimp", "go", "grep", "gcc", "gate", "git", "gitk"}));
}

TEST_F(UiUsage, AnAliasCountsForItselfAndForWhatItStandsFor) {
	shell.table.named = {{"gco", "git checkout"}, {"grep", "grep --color"}};
	history.ran(2, {.text = "gco main"});
	history.ran(3, {.text = "grep x"});
	EXPECT_EQ(first(ask("g"), 4), (names{"grep", "gco", "git", "gate"}));
	EXPECT_EQ(ask("git c").front(), "checkout");
}

TEST_F(UiUsage, SubcommandsAreRankedPerCommandAndArgumentsNever) {
	const names before = ask("git c");
	ASSERT_GT(before.size(), 3u);
	ASSERT_NE(before.front(), "commit");
	history.ran(1, {.text = "git -C ../x commit -m 'clone the thing'"});
	history.ran(1, {.text = "git commit --amend && git push"});
	history.ran(1, {.text = "/usr/bin/git checkout clone"});
	history.ran(9, {.text = "docker cherry"});
	history.ran(9, {.text = "git frobnicate cherry-pick"});
	completion_usage counted;
	counted.attach(&history, nullptr);
	counted.set_clock([]() -> std::uint64_t { return g_now; });
	completer.set_usage(&counted);
	names after = ask("git c");
	EXPECT_EQ(first(after, 2), (names{"commit", "checkout"}));
	EXPECT_EQ(after[2], before[0] == "checkout" ? before[1] : before[0]);
	std::sort(after.begin(), after.end());
	names sorted = before;
	std::sort(sorted.begin(), sorted.end());
	EXPECT_EQ(after, sorted);  // rows move, none comes or goes
}

TEST_F(UiUsage, ADirectoryCountsForTheVisitsBelowIt) {
	const lesh::testing::temp_path tree;
	const std::string root{tree.dir()};
	for (const char* name : {"here", "primer", "print", "private", "project notes/a", "projects/lesh/src"})
		fs::create_directories(fs::path{root} / name);
	shell.variables["PWD"] = root + "/here";
	const auto visit = [&](std::size_t times, std::string_view name, std::uint64_t ago) {
		for (std::size_t i = 0; i < times; ++i)
			visited.visit(root + "/" + std::string{name}, kNow - ago);
	};
	visit(2, "projects/lesh", 2 * kHour);
	visit(1, "projects/lesh/src", 2 * kHour);
	visit(2, "project notes", 2 * kHour);
	visit(4, "primer", 30 * kDay);
	visit(9, "privateer", 60);  // not `private`
	EXPECT_EQ(ask("cd " + root + "/here/../pr"), (names{"projects", "project\\ notes", "primer", "print", "private"}));
	EXPECT_EQ(ask("cd " + root + "/pr").front(), "projects");
	// Files among them: a list nobody asked to be ordered.
	EXPECT_EQ(ask("ls " + root + "/pr").front(), "primer");
	// CDPATH's directories by the visits below them, too.
	shell.variables["CDPATH"] = root;
	EXPECT_EQ(ask("cd pr").front(), "projects");
	// Where one stands is not where one goes.
	visit(50, "here", 60);
	EXPECT_EQ(ask("cd " + root + "/").front(), "projects");
}

TEST_F(UiUsage, AnOpenListKeepsItsOrder) {
	history.ran(1, {.text = "grep x"});
	const names opened = ask("g", false, true);
	ASSERT_EQ(opened.front(), "grep");
	// Time passes and the list is asked for again: the same. Typing only narrows.
	visited.visit("/work/x", kNow);
	g_now = kNow + 30 * kDay;
	history.ran(9, {.text = "gate"});
	EXPECT_EQ(ask("g", true, true), opened);
	completion_refilter rows;
	completion_query query{"gi", 2};
	query.settings = &settings;
	query.follows = true;
	ASSERT_EQ(completer.refilter(query, answer, rows), completion_refilter::verdict::rows);
	ASSERT_EQ(rows.rows.size(), 3u);
	EXPECT_LT(rows.rows[0].row, rows.rows[1].row);
}

TEST_F(UiUsage, ALongHistoryIsCountedInStepsAndTheOpenListWaitsForTheNext) {
	history.ran(completion_usage::k_inline_entries + 300, {.text = "grep x"});
	bool owed = false;
	usage.on_work([](void* flag) noexcept { *static_cast<bool*>(flag) = true; }, &owed);
	EXPECT_FALSE(usage.working());  // nothing before the first completion
	EXPECT_EQ(ask("g").front(), "gate");
	EXPECT_TRUE(owed);
	std::size_t steps = 0;
	for (; usage.working(); ++steps)
		usage.step(shell.aliases());
	EXPECT_EQ(steps, 2u);
	EXPECT_EQ(ask("g", true).front(), "gate");
	EXPECT_EQ(ask("g").front(), "grep");
}

TEST_F(UiUsage, GroupsKeepTheirHeadingsAndAUsersOwnRowsTheirPlaces) {
	shell.table.named = {{"gco", "git checkout"}};
	settings.groups = true;
	history.ran(1, {.text = "gco"});
	history.ran(3, {.text = "grep x"});
	const names plain = ask("g");
	EXPECT_EQ(plain[plain[0] == "gco" ? 1 : 0], "grep");
	for (std::size_t i = 1; i < answer.candidates.size(); ++i)
		EXPECT_LE(answer.candidates[i - 1].group, answer.candidates[i].group);

	settings.groups = false;
	providers.set_user("run", [](void* call, void*) {
		auto& one = *static_cast<provider_call*>(call);
		one.sink->answer_depends_on_word();
		one.sink->add("gate");
		one.sink->add("grep");
		return true;
	}, nullptr);
	EXPECT_EQ(ask("run g"), (names{"gate", "grep"}));
	EXPECT_EQ(ask("time g").front(), "grep");
	// `sudo` runs files only (#407), and they are ranked as any command is.
	EXPECT_EQ(ask("sudo g"), names{});
	const lesh::testing::temp_path files;
	for (const char* name : {"gate", "grep"}) {
		std::ofstream{files.file(name)} << "x";
		std::filesystem::permissions(files.file(name), std::filesystem::perms::owner_all);
	}
	shell.path_directory = files.dir();
	EXPECT_EQ(ask("sudo g"), (names{"grep", "gate"}));
}

// THE HISTORY FILE: every run of this session, the others' once each, and after
// a vacuum nothing twice.
TEST(UiUsageStore, RunsAreReadOnceAcrossSiblingsAndAVacuum) {
	const lesh::testing::temp_path tree;
	history::store mine;
	history::store other;
	mine.set_automatic_vacuum(false);
	other.set_automatic_vacuum(false);
	(void)mine.open(tree.dir());
	(void)other.open(tree.dir());
	std::uint64_t now = kNow;
	const auto run = [&](history::store& in, std::string_view text) {
		history::test_hooks::set_now_override(++now);
		(void)in.add(text, "/work");
		in.resolve_pending(0);
	};
	history_source::uses_mark mark;
	const auto fresh = [&] {
		mine.drain_watch();
		names out;
		if (const tl::unique<history_cursor> walk = mine.open_uses(mark)) {
			history_cursor::item one;
			while (walk->next_item(one))
				out.emplace_back(one.text);
		}
		std::sort(out.begin(), out.end());
		return out;
	};
	run(mine, "ls");
	run(mine, "ls");
	run(mine, " secret");
	run(other, "make");
	EXPECT_EQ(fresh(), (names{"ls", "ls", "make"}));
	EXPECT_EQ(fresh(), names{});
	run(other, "make");
	run(mine, "ls");
	EXPECT_EQ(fresh(), (names{"ls", "make"}));
	run(other, "true");
	(void)other.vacuum_now();
	run(other, "false");
	EXPECT_EQ(fresh(), (names{"false", "true"}));
	(void)mine.vacuum_now();
	EXPECT_EQ(fresh(), names{});
	history::test_hooks::clear_now_override();
}

TEST(UiUsageStore, ANewShellKnowsHowOftenAndCountsItsOwnOnce) {
	const lesh::testing::temp_path tree;
	std::uint64_t now = kNow;
	const auto run = [&](history::store& in, std::string_view text) {
		history::test_hooks::set_now_override(++now);
		(void)in.add(text, "/work");
		in.resolve_pending(0);
	};
	const auto counted = [](const history::store& in) {
		std::map<std::string, std::uint32_t> out;
		history_source::uses_mark mark;
		if (const tl::unique<history_cursor> walk = in.open_uses(mark)) {
			history_cursor::item one;
			while (walk->next_item(one))
				out[std::string{one.text}] += one.runs;
		}
		return out;
	};
	using counts = std::map<std::string, std::uint32_t>;
	{
		history::store before;
		before.set_automatic_vacuum(false);
		(void)before.open(tree.dir());
		for (int i = 0; i < 6; ++i)
			run(before, i % 3 == 0 ? "ls" : "make");
		(void)before.vacuum_now();
		run(before, "make");
	}
	history::store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(tree.dir());
	EXPECT_EQ(counted(mine), (counts{{"ls", 2}, {"make", 5}}));
	// Its own runs are rows and, after a vacuum, in the file's counts as well.
	run(mine, "make");
	run(mine, "make");
	(void)mine.vacuum_now();
	run(mine, "ls");
	EXPECT_EQ(counted(mine), (counts{{"ls", 3}, {"make", 7}}));
	// The same after another shell's.
	history::store other;
	other.set_automatic_vacuum(false);
	(void)other.open(tree.dir());
	run(other, "true");
	(void)other.vacuum_now();
	mine.drain_watch();
	run(mine, "ls");
	EXPECT_EQ(counted(mine), (counts{{"ls", 4}, {"make", 7}, {"true", 1}}));
	history::test_hooks::clear_now_override();
}
