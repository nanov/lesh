// The names everyday commands take and the machine knows (#407). The processes are
// ones a test started, and every file is in a scratch folder.

#include "project_fixture.h"

#include "ui/background_names.h"

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>

extern char** environ;

namespace {

using namespace lesh::ui;
using lesh::testing::strings;
using std::chrono::seconds;

background_names::clock::time_point g_now{};

class UiBackground : public ::testing::Test, public lesh::testing::project_fixture {
public:
	UiBackground() { g_now = {}; }
	// The idle work until there is none.
	int work() {
		int pieces = 0;
		while (providers.read_step())
			++pieces;
		return pieces;
	}
	// A Tab, what it owes, and the Tab again: `name: description`.
	strings settled(std::string_view line) {
		if (ask(line, source_patience::may_wait).waiting)
			(void)work();
		const completion_result result = ask(line, source_patience::waited);
		strings out;
		for (const candidate& one : result.candidates)
			out.push_back(std::string{one.text} + ": "
			              + std::string{std::string_view{result.descriptions}.substr(
							  one.description_at(), one.description_length())});
		return out;
	}
	strings names(std::string_view line) {
		strings out;
		for (const std::string& one : settled(line))
			out.push_back(one.substr(0, one.find(": ")));
		return out;
	}
};

// A program of the test's own that waits, under a name nothing else has.
class sleeper {
public:
	sleeper(const std::string& path, std::vector<std::string> arguments) {
		// A copy: the kernel names a process by what a link leads to.
		if (!std::filesystem::exists(path))
			std::filesystem::copy_file(LESH_IDLE_PROCESS, path);
		std::vector<char*> argv{const_cast<char*>(path.c_str())};
		for (std::string& one : arguments)
			argv.push_back(one.data());
		argv.push_back(nullptr);
		EXPECT_EQ(::posix_spawn(&pid, path.c_str(), nullptr, nullptr, argv.data(), environ), 0);
	}
	~sleeper() {
		::kill(pid, SIGKILL);
		::waitpid(pid, nullptr, 0);
	}
	sleeper(const sleeper&) = delete;
	sleeper& operator=(const sleeper&) = delete;
	[[nodiscard]] std::string number() const { return std::to_string(pid); }
	::pid_t pid = -1;
};

[[nodiscard]] bool has(const strings& all, const std::string& one) {
	return std::find(all.begin(), all.end(), one) != all.end();
}

} // namespace

TEST_F(UiBackground, KillOffersProcessesByNumberAndByName) {
	const std::string program = scratch.file("leshzz-nap");
	const sleeper first{program, {"61"}};
	const sleeper second{program, {"62"}};
	const std::string about = "leshzz-nap 61";

	// Never on the key: the question is written down, and the Tab waits.
	const completion_result asked = ask("kill ", source_patience::may_wait);
	EXPECT_TRUE(asked.waiting);
	EXPECT_TRUE(asked.candidates.empty());
	EXPECT_EQ(owed, 1);
	EXPECT_GE(work(), 2) << "the list, and then the commands in pieces";
	EXPECT_EQ(ready, 1);

	const strings all = settled("kill ");
	EXPECT_TRUE(has(all, first.number() + ": " + about));
	EXPECT_FALSE(has(names("kill "), std::to_string(::getpid()))) << "not the shell itself";
	const strings both = names("kill ");
	EXPECT_LT(std::find(both.begin(), both.end(), second.number()),
	          std::find(both.begin(), both.end(), first.number()))
		<< "the last one first";
	EXPECT_TRUE(has(settled("kill " + first.number()), first.number() + ": " + about));

	for (const char* line : {"kill leshzz", "kill -9 LESHZZ-n", "kill -s TERM leshzz"})
		EXPECT_EQ(names(line), (strings{second.number(), first.number()})) << line;
	for (const std::string& one : names("kill 62"))
		EXPECT_TRUE(one.starts_with("62")) << "a number is that of a process, and no word of its command";
	EXPECT_EQ(names("kill " + first.number() + " leshzz"), (strings{second.number()}));
	EXPECT_TRUE(names("kill nothing-is-called-this").empty());
	// The rest is as it was.
	EXPECT_EQ(names("kill -TER"), (strings{"-TERM"}));
	EXPECT_EQ(names("kill -s TER"), (strings{"TERM"}));
	EXPECT_TRUE(names("kill %").empty());
}

TEST_F(UiBackground, TheNameWholeAndOnce) {
	// The kernel keeps 15 or 16 bytes of it.
	const sleeper lonely{scratch.file("leshzz-a-long-name-of-a-program"), {"63"}};
	const sleeper one{scratch.file("leshzz-b"), {"64"}};
	const sleeper two{scratch.file("leshzz-b"), {"65"}};
	const sleeper odd{scratch.file("leshzz(c)"), {"66"}};
#ifdef __APPLE__
	const std::string whole = "leshzz-a-long-name-of-a-program";
#else
	const std::string whole = "leshzz-a-long-n";
#endif
	EXPECT_EQ(settled("pkill leshzz"), (strings{whole + ": leshzz-a-long-name-of-a-program 63", "leshzz-b: 2 processes"}));
	EXPECT_EQ(names("pgrep -l leshzz-b"), (strings{"leshzz-b"}));
	EXPECT_EQ(names("killall leshzz"), (strings{whole, "leshzz-b", "leshzz\\(c\\)"}));
	EXPECT_EQ(names("killall -9 leshzz-b leshzz-"), (strings{whole}));
	// What is no name of a process.
	for (const char* line : {"pkill leshzz-b leshzz", "pkill -u leshzz", "killall -u leshzz"})
		EXPECT_TRUE(names(line).empty()) << line;
}

TEST_F(UiBackground, NoEnvironmentIsShown) {
	const std::string program = scratch.file("leshzz-env");
	::setenv("LESHZZ_SECRET", "leshzz-hidden", 1);
	const sleeper one{program, {"67"}};
	::unsetenv("LESHZZ_SECRET");
	EXPECT_EQ(settled("kill leshzz"), (strings{one.number() + ": leshzz-env 67"}));
	EXPECT_TRUE(names("kill leshzz-hidden").empty());
}

TEST_F(UiBackground, AnAnswerIsGoodForAWhile) {
	const std::string program = scratch.file("leshzz-nap");
	providers.background("kill")->set_clock([] { return g_now; });
	const sleeper first{program, {"61"}};
	EXPECT_EQ(names("kill leshzz"), (strings{first.number()}));
	const sleeper second{program, {"62"}};
	EXPECT_EQ(names("kill leshzz"), (strings{first.number()})) << "within two seconds";
	g_now += seconds{3};
	EXPECT_EQ(names("kill leshzz"), (strings{second.number(), first.number()}));
	// A command may have ended some.
	providers.command_boundary();
	EXPECT_FALSE(providers.read_step());
	EXPECT_TRUE(ask("kill leshzz", source_patience::may_wait).waiting);
	// A list that cannot wait is made without them, and stays like that.
	EXPECT_TRUE(ask("kill leshzz").candidates.empty());
	(void)work();
	EXPECT_TRUE(ask("kill leshzz", source_patience::none, true, true).candidates.empty());
	EXPECT_EQ(ask("kill leshzz").candidates.size(), 2u);
}

TEST_F(UiBackground, AUsersProviderWinsAndNothingIsMade) {
	providers.set_user(
		"pkill",
		[](void* call, void*) {
			static_cast<provider_call*>(call)->sink->add("mine");
			return true;
		},
		nullptr);
	EXPECT_EQ(names("pkill "), (strings{"mine"}));
	EXPECT_EQ(owed, 0);
	EXPECT_FALSE(providers.read_step());
}
