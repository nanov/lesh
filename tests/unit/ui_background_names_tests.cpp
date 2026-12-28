// The names everyday commands take and the machine knows (#407). The processes are
// ones a test started, and every file is in a scratch folder.

#include "project_fixture.h"

#include "ui/account_names.h"
#include "ui/background_names.h"

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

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
#ifndef __APPLE__
		// Linux lets the parent go on in the middle of the exec, before the
		// process has its new name and arguments.
		const std::string about = "/proc/" + std::to_string(pid) + "/cmdline";
		for (int tries = 0; tries < 1000; ++tries) {
			std::ifstream in{about};
			std::string first;
			if (std::getline(in, first, '\0') && first == path)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
#endif
	}
	~sleeper() {
		if (pid <= 0)  // -1 would be every process of the user
			return;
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
	// Where no number begins with 62, one that has the two digits in order matches.
	for (const std::string& one : names("kill 62"))
		EXPECT_NE(one.find('2', std::min(one.find('6'), one.size())), std::string::npos) << "a number is that of a process, and no word of its command";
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

TEST_F(UiBackground, PkillAndKillallTakeASignal) {
	for (const char* line : {"pkill -TER", "killall -TER", "pkill -f -TER"})
		EXPECT_EQ(told(line), (strings{"-TERM: terminate"})) << line;
	EXPECT_TRUE(has(names("killall -"), "-HUP"));
	// One is enough, and pgrep sends none.
	for (const char* line : {"pkill -9 -TER", "pkill -KILL -TER", "killall -SIGHUP -TER", "pgrep -TER", "pkill x -TER",
	                         "pkill -- -TER"})
		EXPECT_TRUE(names(line).empty()) << line;
#ifndef __APPLE__
	EXPECT_EQ(names("killall -s TER"), (strings{"TERM"}));
	EXPECT_EQ(names("pkill --signal TER"), (strings{"TERM"}));
#endif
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

TEST_F(UiBackground, BrewOffersWhatIsInstalled) {
	const std::string brew = scratch.file("brew");
	shell.values["HOMEBREW_PREFIX"] = brew;
	for (const char* one : {"Cellar/jq/1.7", "Cellar/jq/1.8", "Cellar/node@22/22.1", "Cellar/half", "Cellar/.keep",
	                        "Cellar/bad\x1b[2J/1", "Caskroom/firefox/140.0", "Caskroom/firefox/.metadata", "opt",
	                        "Library/Taps/me/homebrew-tools", "Library/Taps/you/homebrew-tap"})
		std::filesystem::create_directories(brew + "/" + one);
	std::filesystem::create_symlink("../Cellar/jq/1.8", brew + "/opt/jq");
	std::filesystem::create_symlink("../Cellar/node@22/22.1", brew + "/opt/node@22");

	EXPECT_EQ(settled("brew uninstall "), (strings{"firefox: cask 140.0", "half: ", "jq: 1.8", "node@22: 22.1"}));
	EXPECT_EQ(names("brew upgrade jq f"), (strings{"firefox"}));
	EXPECT_EQ(names("brew -v rm --cask "), (strings{"firefox"}));
	EXPECT_EQ(names("brew info --formula jq "), (strings{"half", "node@22"}));
	EXPECT_EQ(names("brew pin "), (strings{"half", "jq", "node@22"}));
	EXPECT_EQ(names("brew services restart j"), (strings{"jq"}));
	EXPECT_EQ(settled("brew untap "), (strings{"me/tools: ", "you/tap: "}));
	// What takes no package that is installed: whoever knows more.
	put("wide", "");
	for (const char* line : {"brew w", "brew install w", "brew services w", "brew tap w"})
		EXPECT_EQ(names(line), (strings{"wide"})) << line;
	// Another place, and none at all.
	shell.values["HOMEBREW_PREFIX"] = scratch.file("nowhere");
	EXPECT_EQ(names("brew uninstall w"), (strings{"wide"}));
}

TEST_F(UiBackground, ManOffersThePagesOfTheManual) {
	for (const char* one : {"m/man1/leshzz-log.1", "m/man1/leshzz-print.1.gz", "m/man3/leshzz-print.3", "m/man3/leshzz-new.3ssl.zst",
	                        "m/man1/.leshzz-no.1", "m/man1/leshzz-none", "m/man1/-leshzz.1", "m/man1/leshzz\x1b.1",
	                        "m/cat1/leshzz-cat.1", "m/leshzz-file.1", "n/man8/leshzz-log.8", "n/man1/leshzz-log.1",
	                        "p/share/man/man7/leshzz-way.7", "p/man/man5/leshzz.conf.5"})
		put(one, "");
	const std::string manuals = root + "/m:" + root + "/n";
	shell.values["MANPATH"] = manuals;
	EXPECT_EQ(settled("man leshzz"),
	          (strings{"leshzz-log: 1, 8", "leshzz-new: 3ssl", "leshzz-print: 1, 3"}));
	for (const char* line : {"man 3 leshzz", "man -S 3 leshzz", "man -a 3 leshzz"})
		EXPECT_EQ(names(line), (strings{"leshzz-new", "leshzz-print"})) << line;
	EXPECT_EQ(names("man 8 leshzz"), (strings{"leshzz-log"}));
	EXPECT_TRUE(names("man 2 leshzz").empty());
	EXPECT_EQ(names("man leshzz-new leshzz-l"), (strings{"leshzz-log"}));
	EXPECT_EQ(names("man ./m/leshzz"), (strings{"leshzz-file.1"})) << "a page may be a file";
	// What is no name of a page, and nothing is read for it.
	providers.command_boundary();
	owed = 0;
	for (const char* line : {"man -k leshzz", "man -P leshzz"})
		EXPECT_TRUE(names(line).empty()) << line;
	EXPECT_EQ(owed, 0);
	// Without the variable, or with an empty part in it, from $PATH.
	shell.values["PATH"] = root + "/p/bin:" + root + "/p";
	shell.values["MANPATH"] = ":" + root + "/n";
	EXPECT_EQ(names("man leshzz"), (strings{"leshzz-log", "leshzz-way", "leshzz.conf"}));
	shell.values.erase("MANPATH");
	EXPECT_EQ(names("man leshzz"), (strings{"leshzz-way", "leshzz.conf"}));
	EXPECT_GT(work(), -1);
}

TEST_F(UiBackground, ChownTakesAUserAndAGroupAndThenFiles) {
	shell.values["USER"] = "leshzz-me";
	put("wide", "");
	// The one who sits here is no line of a file that is read.
	EXPECT_EQ(names("chown leshzz"), (strings{"leshzz-me"}));
	EXPECT_EQ(names("chown -R root"), (strings{"root"}));
	std::ifstream in{"/etc/group"};
	std::string first;
	for (std::string line; std::getline(in, line);)
		if (!line.starts_with('#') && line.find(":0:") != std::string::npos)
			first = line.substr(0, line.find(':'));
	for (const std::string line : {"chown root:", "chown :", "chgrp ", "chgrp -R -- "})
		EXPECT_TRUE(has(names(line + first), first)) << line;
	EXPECT_FALSE(has(names("chown "), first + ":"));
	for (const char* line : {"chown root w", "chown -R root:x w", "chgrp x w", "chown --reference=a w", "chown --reference a w"})
		EXPECT_EQ(names(line), (strings{"wide"})) << line;
	// A name goes in without a blank, for a group may follow it.
	EXPECT_EQ(ask("chown leshzz", source_patience::waited).candidates.front().kind, lesh::leshper::pager_kind::plain);
}

TEST_F(UiBackground, CargoOffersWhatOnePackageHas) {
	for (const char* one : {"src/main.rs", "src/lib.rs", "src/bin/one.rs", "src/bin/two/main.rs", "src/bin/none/x.txt", "examples/e1.rs",
	                        "examples/deep/main.rs", "examples/e.txt", "tests/t1.rs", "tests/.hid.rs", "tests/common/mod.rs", "benches/b1.rs"})
		put(one, "");
	// Cargo itself names these targets for this file: a table with a path takes the
	// file's own name away.
	put("Cargo.toml", R"(# [package]
package.name = "top" # not "bottom"
[package.metadata]
name = "other"
[[bin]]
name = "renamed"
path = 'src/main.rs'
[[bin]]
path = "src/bin/one.rs"
name = "uno"
[[example]]
name = "e1"
[dependencies]
serde = { version = "1.2", features = ["a", "}"], optional = true }
"log" = "0.4"
zip.version = "3"
[dependencies.rand]
version = "0.8"
optional = true
[target.'cfg(unix)'.dependencies]
libc = "0.2"
[dev-dependencies]
criterion = "0.5"
[features]
default = [ "fast", # why
  "dep:rand",
]
fast = []
"od\u001bd" = []
)");
	EXPECT_EQ(settled("cargo run --bin "), (strings{"renamed: ", "two: ", "uno: "}));
	EXPECT_EQ(names("cargo +nightly -C . r --bin="), (strings{"renamed", "two", "uno"}));
	EXPECT_EQ(names("cargo run --example "), (strings{"deep", "e1"}));
	EXPECT_EQ(names("cargo test --test "), (strings{"t1"}));
	EXPECT_EQ(names("cargo bench --bench "), (strings{"b1"}));
	const strings features{"default: fast, dep:rand", "fast: ", "od\\u001bd: ", "serde: optional dependency"};
	EXPECT_EQ(names("cargo build -F fa"), (strings{"fast"}));
	EXPECT_EQ(names("cargo build --features=serde,fa"), (strings{"fast"}));
	EXPECT_EQ(settled("cargo build -F ").size(), features.size());
	EXPECT_EQ(settled("cargo build -F def"), (strings{features[0]}));
	EXPECT_EQ(settled("cargo remove "), (strings{"libc: 0.2", "log: 0.4", "rand: 0.8", "serde: 1.2", "zip: 3"}));
	EXPECT_EQ(names("cargo rm --dev "), (strings{"criterion"}));
	EXPECT_EQ(names("cargo rm log l"), (strings{"libc"}));
	EXPECT_EQ(names("cargo build -p "), (strings{"top"}));
	// From a folder inside of it, and for another manifest.
	shell.values["PWD"] = root + "/src/bin";
	EXPECT_EQ(names("cargo run --example "), (strings{"deep", "e1"}));
	put("else/Cargo.toml", "[package]\nname='else'\nautobins=false\n[[bin]]\nname='only'\npath='x.rs'\n");
	put("else/src/main.rs", "");
	EXPECT_EQ(names("cargo run --manifest-path ../../else/Cargo.toml --bin "), (strings{"only"}));
	// What is no name, or one of another project.
	providers.command_boundary();
	owed = 0;
	for (const char* line : {"cargo new --bin ", "cargo add -F ", "cargo install --bin ", "cargo run -- --bin ", "cargo --bin "})
		EXPECT_FALSE(has(names(line), "only")) << line;
	EXPECT_EQ(owed, 0);
}

TEST_F(UiBackground, CargoOffersThePackagesOfAWorkspace) {
	put("Cargo.toml", "[workspace]\nresolver = \"2\"\nmembers = [\n  \"crates/*\", # all\n  './tool',\n]\nexclude = [\"crates/old\"]\n");
	put("crates/alpha/Cargo.toml", "[package]\nname = \"alpha\"\ndescription = \"\"\"The first\nof them\"\"\"\n[features]\nfa = []\n");
	put("crates/alpha/src/main.rs", "");
	put("crates/beta/Cargo.toml", "[package]\nname = \"beta\"\nversion = \"0.3.0\"\n[features]\nfb = []\n");
	put("crates/beta/src/main.rs", "");
	put("crates/old/Cargo.toml", "[package]\nname = \"old\"\n");
	put("crates/old/src/main.rs", "");
	put("crates/none/x", "");
	put("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion.workspace = true\n[workspace]\nmembers = [\"no\"]\n");
	const strings all{"alpha: The first of them", "beta: 0.3.0", "tool: "};
	EXPECT_EQ(settled("cargo build -p "), all);
	EXPECT_EQ(names("cargo build --workspace --exclude=b"), (strings{"beta"}));
	EXPECT_EQ(settled("cargo run --bin "), (strings{"alpha: alpha", "beta: beta"}));
	EXPECT_EQ(names("cargo run -p beta --bin "), (strings{"beta"}));
	EXPECT_EQ(names("cargo build -p beta@0.3.0 -F "), (strings{"fb"}));
	// In a member: its own, and the packages of all.
	shell.values["PWD"] = root + "/crates/alpha/src";
	EXPECT_EQ(names("cargo run --bin "), (strings{"alpha"}));
	EXPECT_EQ(names("cargo build -F "), (strings{"fa"}));
	EXPECT_EQ(names("cargo build --workspace -F "), (strings{"fa", "fb"}));
	EXPECT_EQ(settled("cargo test --package "), all);
	shell.values["PWD"] = root + "/crates/old";
	EXPECT_EQ(names("cargo build -p "), (strings{"old"}));
}

TEST_F(UiBackground, CargoReadsABrokenManifestToItsEnd) {
	for (const std::string text :
	     {"[", "[[", "[package", "name", "name =", "[package]\nname = \"a", "[package]\nname = \"\"\"a", "[features]\na = [\"b",
	      "[package]\nname = \"a\"\n[dependencies]\nb = { c = [", "a.b.c.d.e.f.g.h.i.j = 1", "= = =\n]]]\n}\n\\", "\"", "\'\'\'", "[package]\nname = \"\\",
	      "[workspace]\nmembers = [\"*/*/*\", \"\", \"/\", \"..\"]", "[package]\nname=''\n[[bin]]"}) {
		providers.command_boundary();
		put("Cargo.toml", text);
		(void)names("cargo run --bin ");
		(void)names("cargo build -F ");
	}
	std::filesystem::remove(root + "/Cargo.toml");
	fifo("Cargo.toml");
	providers.command_boundary();
	EXPECT_TRUE(names("cargo run --bin zz").empty());
}

TEST_F(UiBackground, PipOffersWhatIsInstalled) {
	const auto site = [](std::string_view prefix, std::string_view python, std::string_view one) {
		return std::string{prefix} + "/lib/" + std::string{python} + "/site-packages/" + std::string{one} + "/METADATA";
	};
	put("bin/pip3", "#!" + root + "/real/bin/python3.12\nimport sys\n");
	put(site("real", "python3.12", "requests-2.32.0.dist-info"), "");
	put(site("real", "python3.12", "future-0.18.2-py3.9.egg-info"), "");
	put(site("real", "python3.12", "typing_extensions-4.12.dist-info"), "");
	put(site("real", "python3.12", "requests"), "");
	put(site("real", "python3.12", "~equests-2.0.dist-info"), "");
	put(site(".", "python3.12", "black-24.1.dist-info"), "");
	put(site(".", "python3.11", "older-1.0.dist-info"), "");
	put(site(scratch.file("home") + "/.local", "python3.12", "mine-1.dist-info"), "");
	shell.values["PATH"] = root + "/none:" + root + "/bin";
	const strings all{"black: 24.1", "future: 0.18.2", "mine: 1", "requests: 2.32.0", "typing_extensions: 4.12"};
	EXPECT_EQ(settled("pip3 uninstall "), all);
	EXPECT_EQ(names("pip3 uninstall -y black mine re"), (strings{"requests"}));
	EXPECT_EQ(names("pip3 show bl"), (strings{"black"}));
	EXPECT_EQ(names("pip3 install -U bl"), (strings{"black"}));
	// An environment by its path; it does not see the user's own.
	put("env/bin/pip", "#!" + root + "/env/bin/python\n");
	put("env/pyvenv.cfg", "");
	put(site("env", "python3.13", "flask-3.0.dist-info"), "");
	EXPECT_EQ(settled("env/bin/pip uninstall "), (strings{"flask: 3.0"}));
	// Apple's is a program and no script, and these are about other packages.
	put("bin/pip", "\xca\xfe\xba\xbe");
	for (const char* line : {"pip uninstall bl", "pip3 install bl", "pip3 --python x uninstall bl", "pip3 uninstall -r bl", "pip3 bl"})
		EXPECT_TRUE(names(line).empty()) << line;
	EXPECT_EQ(background_kind_of("pip3.14"), background_kind::pip);
	EXPECT_EQ(background_kind_of("pipx"), background_kind::none);
}

namespace {

struct offered_accounts final : lesh::ui::provider_sink {
	void add(std::string_view label, lesh::leshper::pager_kind, std::string_view about, lesh::leshper::pager_origin) override {
		rows.push_back(std::string{label} + ": " + std::string{about});
	}
	void add_replacement(std::string_view, lesh::leshper::pager_kind, std::string_view) override {}
	void narrow(std::size_t) override {}
	void files() override {}
	void leave_to_key() override {}
	void answer_depends_on_word() override {}
	void directories() override {}
	void directories_in(std::string_view) override {}
	void commands() override {}
	void delegate(const provider_request&, std::size_t) override {}
	[[nodiscard]] lesh_registry* editor_registry() const noexcept override { return nullptr; }
	strings rows;
};

} // namespace

TEST(UiAccounts, PeopleComeFirstAndServicesLast) {
	account_names names;
	names.take("# a comment\n_www:*:70:70:World Wide Web Server:/Library:/usr/bin/false\nroot:*:0:0:System Administrator:/:/bin/sh\n"
	           "ann:x:1000:1000:Ann,Room 1,:/home/ann:/bin/sh\n-odd:x:1001:1:::\nnobody:x:65534:1::/:\nbad\x1b:x:1:1:::\nshort",
	           false);
	names.take("wheel:*:0:root\n_ssh:*:1:\n", true);
	offered_accounts sink;
	names.offer(false, lesh::leshper::pager_kind::plain, sink);
	EXPECT_EQ(sink.rows, (strings{"ann: Ann", "root: System Administrator", "nobody: ", "short: ", "_www: World Wide Web Server"}));
	sink.rows.clear();
	names.offer(true, lesh::leshper::pager_kind::word, sink);
	EXPECT_EQ(sink.rows, (strings{"wheel: ", "_ssh: "}));
}

namespace {

constexpr std::string_view kKubeconfig = R"(apiVersion: v1
clusters:
- cluster:
    server: https://10.0.0.1
  name: not-this
contexts:
- context:
    cluster: arn:aws:eks:eu:1:cluster/prod
    namespace: shop
    user: me
  name: prod
- context:
    cluster: "dev"
    user: me
    extensions:
    - name: not-this-either
      extension: {}
  name: "dev"
- name: 'odd one'   # first here
  context:
    cluster: far
- context: {}
  name: "bad\x1b"
- context: {}
  name: -rf
current-context: prod
kind: Config
users:
- name: nor-me
  user:
    token: secret-token
)";

} // namespace

TEST_F(UiBackground, KubectlsContextsAndNamespaces) {
	put(scratch.file("home") + "/.kube/config", kKubeconfig);
	const strings contexts{"dev: ", "odd\\ one: cluster far", "prod: current, namespace shop"};
	for (const char* line : {"kubectl --context ", "kubectl config use-context ", "kubectl -n x config delete-context ",
	                         "helm --kube-context ", "kubectx ", "k9s --context "})
		EXPECT_EQ(settled(line), contexts) << line;
	EXPECT_EQ(names("kubectl --context=pr"), (strings{"prod"}));
	for (const char* line : {"kubectl -n ", "kubectl get pods --namespace ", "kubens ", "helm -n sh"})
		EXPECT_EQ(settled(line), (strings{"shop: of prod"})) << line;
	put("wide", "");
	for (const char* line : {"kubectl w", "kubectl get w", "kubectl config use-context prod w", "kubectx prod w",
	                         "kubectl exec pod -- head -n w"})
		EXPECT_EQ(names(line), (strings{"wide"})) << line;
}

TEST_F(UiBackground, WhichKubeconfig) {
	put(scratch.file("home") + "/.kube/config", kKubeconfig);
	put("one", "contexts:\n  - name: a\n    context:\n      namespace: x\n  - name: b\ncurrent-context: b\n");
	put("two", "current-context: a\ncontexts:\r\n- context:\r\n    namespace: y\r\n  name: c\r\n- name: a\r\n");
	put("json", R"({"contexts": [{"name": "j"}]})");
	fifo("pipe");
	shell.values["KUBECONFIG"] = "one::" + root + "/two:pipe:missing:json";
	EXPECT_EQ(settled("kubectl --context "), (strings{"a: namespace x", "b: current", "c: namespace y"}));
	EXPECT_EQ(names("kubectl -n "), (strings{"x", "y"}));
	EXPECT_EQ(names("kubectl --kubeconfig two --context "), (strings{"a", "c"}));
	EXPECT_EQ(names("kubectl --kubeconfig=one --context "), (strings{"a", "b"}));
	put("wide", "");
	shell.values["KUBECONFIG"] = "missing";
	EXPECT_EQ(names("kubectl --context w"), (strings{"wide"}));
	EXPECT_EQ(names("kubectl --kubeconfig w"), (strings{"wide"}));
}
