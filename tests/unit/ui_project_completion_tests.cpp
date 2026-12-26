// The scripts of a package.json and the targets of a Makefile (#407).

#include "project_fixture.h"

#include "ui/project_completion.h"
#include "ui/rex/wire.h"

namespace {

using namespace lesh::ui;
using lesh::testing::strings;

class UiProjectCompletion : public ::testing::Test, public lesh::testing::project_fixture {};

} // namespace

// ---------------------------------------------------------------------------
// package.json
// ---------------------------------------------------------------------------

TEST_F(UiProjectCompletion, TheNearestPackageJsonsScriptsWithWhatTheyRun) {
	put("package.json", R"({
		"name": "x", "config": {"scripts": {"not": "this"}},
		"scripts": {"test": "vitest run", "build": "tsc -p . && echo \"done\"", "dev:web": "vite",
		            "pre\u0062uild": "x\ty", "odd one": "a", "none": 3},
		"after": [1, {"scripts": {}}]
	})");
	std::filesystem::create_directories(root + "/src/deep");
	shell.values["PWD"] = root + "/src/deep";
	const strings expected{"build: tsc -p . && echo \"done\"", "dev:web: vite", "odd\\ one: a",
	                       "prebuild: x y", "test: vitest run"};
	for (const char* line : {"npm run ", "npm run-script ", "yarn run ", "pnpm run ", "bun run ",
	                         "npm --silent run ", "npm run --silent ", "npm -w ui run ", "yarn ", "pnpm ",
	                         "bun "})
		EXPECT_EQ(told(line), expected) << line;
	EXPECT_EQ(offered("npm run te"), (strings{"test"}));
	EXPECT_EQ(offered("npm run dev:"), (strings{"dev:web"}));
	// Behind the script, and where no script stands, it is another's to say.
	for (const char* line : {"npm run build ", "npm ", "npm install ", "npm run -", "npm -w "}) {
		const strings rows = offered(line);
		EXPECT_EQ(std::count(rows.begin(), rows.end(), "build"), 0) << line;
	}
	// A nearer one, though it has none.
	put("src/package.json", "{}");
	EXPECT_EQ(offered("npm run "), strings{});
	EXPECT_EQ(offered("npm --prefix ../.. run ").size(), 5u);
	EXPECT_EQ(offered("npm --prefix=" + root + " run ").size(), 5u);
	EXPECT_EQ(offered("yarn --cwd ../.. t"), (strings{"test"}));
	std::filesystem::remove(root + "/src/package.json");
	put("package.json", R"({"scripts": {"other": "y"}})");
	EXPECT_EQ(offered("npm run "), (strings{"other"}));
}

TEST_F(UiProjectCompletion, ThePackagesAProjectHas) {
	put("package.json", R"({
		"dependencies": {"react": "^19.0.0", "@types/node": "~22"}, "scripts": {"re": "x"},
		"devDependencies": {"vite": "npm:rolldown-vite@7", "react": "18"}, "optionalDependencies": {"fsevents": "2"},
		"peerDependencies": {"-rf": "1", "b\u001b[2J": "1", "odd": 3}, "overrides": {"not": "this"}
	})");
	put("wide", "");
	const strings expected{"@types/node: ~22", "fsevents: 2", "react: ^19.0.0", "vite: npm:rolldown-vite@7"};
	for (const char* line : {"npm uninstall ", "npm rm --save-dev ", "npm update ", "npm -w ui outdated ",
	                         "yarn remove ", "yarn upgrade ", "pnpm remove ", "pnpm --dir . up ", "bun remove "})
		EXPECT_EQ(told(line), expected) << line;
	EXPECT_EQ(offered("npm uninstall react v"), (strings{"vite"}));
	EXPECT_EQ(offered("npm uninstall @ty"), (strings{"@types/node"}));
	// What no file of the project names.
	for (const char* line : {"npm uninstall -g w", "npm --global update w", "npm install w", "yarn add w"})
		EXPECT_EQ(offered(line), (strings{"wide"})) << line;
	put("package.json", "{}");
	EXPECT_EQ(offered("npm uninstall w"), (strings{"wide"}));
}

TEST_F(UiProjectCompletion, TheScriptsOfYarnStandBesideWhatFishSays) {
	const std::string fish = scratch.file("fish");
	put(fish + "/yarn.fish", "complete -c yarn -f -a 'add' -d 'Add a package'\n");
	lesh::tl::vector<lesh::tl::small_string> directories;
	directories.emplace_back(fish);
	providers.set_fish(lesh::tl::make_unique<fish_completions>(std::move(directories)));
	put("package.json", R"({"scripts": {"build": "tsc"}})");
	EXPECT_EQ(told("yarn "), (strings{"add: Add a package", "build: tsc"}));
	EXPECT_EQ(offered("yarn run "), (strings{"build"}));
}

TEST_F(UiProjectCompletion, APackageJsonThatIsNoneGivesNothing) {
	for (const std::string& text :
	     {std::string{}, std::string{"{"}, std::string{"[]"}, std::string{"{\"scripts\": [1]}"},
	      std::string{"{\"scripts\": {\"a\""}, std::string{"{\"scripts\": {\"a\": \"b"},
	      std::string{"{\"scripts\": {\"a\\ud800\": \"\\u12\"}}"}, std::string{"{\"scripts\": \"x\"}"},
	      std::string(500'000, '['), std::string{"\0\0\0", 3}}) {
		put("package.json", text);
		EXPECT_EQ(offered("npm run "), strings{}) << text.substr(0, 40);
	}
	put("package.json", "{\"pad\": \"" + std::string(k_most_text, 'x') + "\", \"scripts\": {\"a\": \"b\"}}");
	EXPECT_EQ(offered("npm run "), strings{}) << "larger than anybody writes one";
	put("package.json", "\xEF\xBB\xBF {\"scripts\": {\"good\": \"1\", \"half\": \"2\", \"cut");
	EXPECT_EQ(offered("npm run "), strings{});
	put("package.json", "\xEF\xBB\xBF {\"scripts\": {\"good\": \"1\"}}");
	EXPECT_EQ(offered("npm run "), (strings{"good"}));
	std::filesystem::remove(root + "/package.json");
	fifo("package.json");
	EXPECT_EQ(offered("npm run "), strings{});
}

TEST_F(UiProjectCompletion, AScriptsNameIsQuotedAndItsCommandIsText) {
	put("package.json", R"({"scripts": {"$(id);x": "a\u001b]0;t\u0007b", "\u001b[2J": "x", "-g": "x",
		"a\u202eb": "x", "ok": "one\u009b2Jtwo\nthree"}})");
	EXPECT_EQ(told("npm run "), (strings{"\\$\\(id\\)\\;x: a ]0;t b", "ok: one 2Jtwo three"}));
}

// ---------------------------------------------------------------------------
// make
// ---------------------------------------------------------------------------

TEST_F(UiProjectCompletion, TargetsWithTheirText) {
	put("Makefile",
	    "VAR = a:b\nOTHER := x\nTHIRD ::= y\nLATE ?= z\n"
	    ".PHONY: all clean\n.SUFFIXES:\n.DEFAULT_GOAL := all\n"
	    "##@ Building\n"
	    "all: lib app ## Build everything\n\t@echo notatarget: x\n"
	    "## Take it all away\nclean:\n\trm -rf out\n"
	    "lib app: $(OBJ) | out; echo hi\n"
	    "%.o: %.c\n\tcc $<\n$(OUT)/x: y\n${OUT}: y\n"
	    "one \\\n  two: three \\\n  four ## Two of them\n"
	    "one: more\n"
	    "all: VAR = b\n"
	    "gen.c gen.h &: gen.y\n"
	    "double:: x\n"
	    "define TEXT\nhidden: x\nendef\n"
	    "ifeq (a,b)\nwhen: x\nendif\n"
	    "out/.stamp: ; touch $@\n"
	    "# comment: x\n");
	EXPECT_EQ(told("make "),
	          (strings{"all: Build everything", "app: ", "clean: Take it all away", "double: ", "gen.c: ",
	                   "gen.h: ", "lib: ", "one: Two of them", "out/.stamp: ", "two: Two of them",
	                   "when: "}));
	EXPECT_EQ(offered("make -j4 all cl"), (strings{"clean"}));
	EXPECT_EQ(offered("make -j 4 cl"), (strings{"clean"}));
	EXPECT_EQ(offered("gmake -k cl"), (strings{"clean"}));
	put("clear.c", "");
	EXPECT_EQ(offered("make cle"), (strings{"clean"}));
	EXPECT_EQ(offered("make clear"), (strings{"clear.c"})) << "nothing named so: perhaps a file";
}

TEST_F(UiProjectCompletion, TheSectionsOfAMakefileAndTheTargetsToTakeCareWith) {
	put("Makefile",
	    "first: x ## No section\n"
	    "##@ Shipping\ndeploy: x ## Push it [prod]\ncheck: x ## Look at it\n"
	    "##@ Cleaning \x1b[31m\nwipe: x ## Everything goes [DANGER]\nprod: x ## prod] [prod\n"
	    "##@ Shipping\nannounce: x ## Tell them\n"
	    "##@\nafter: x\ncheck: more\n");
	EXPECT_EQ(offered("make "),
	          (strings{"after", "announce", "check", "deploy", "first", "prod", "wipe"}));
	const auto danger = static_cast<std::uint8_t>(lesh::leshper::pager_origin::danger);
	const completion_result plain = ask("make ");
	EXPECT_TRUE(plain.group_titles.empty());
	for (const candidate& one : plain.candidates) {
		EXPECT_EQ(one.group, 0) << std::string_view{one.text};
		EXPECT_EQ(one.origin == danger, one.text == "deploy" || one.text == "wipe") << std::string_view{one.text};
	}
	// With the groups on, by section in the file's order.
	lesh::leshper::completion_settings settings;
	settings.groups = true;
	completion_query query{"make ", 5};
	query.settings = &settings;
	completion_result result;
	completer.complete(query, result);
	strings rows;
	for (const candidate& one : result.candidates)
		rows.push_back(std::to_string(one.group) + " " + std::string{one.text});
	EXPECT_EQ(rows, (strings{"0 after", "0 first", "128 announce", "128 check", "128 deploy", "129 prod",
	                         "129 wipe"}));
	EXPECT_EQ(result.group_titles, "Shipping\nCleaning  [31m\n");
}

TEST_F(UiProjectCompletion, TheMakefileThatMakeWouldRead) {
	std::filesystem::create_directories(root + "/sub");
	EXPECT_EQ(offered("make al"), strings{});
	put("Makefile", "third: x\n");
	EXPECT_EQ(offered("make "), (strings{"third"}));
	put("GNUmakefile", "first: x\ninclude more.mk none.mk $(SOME).mk\n-include sub/*.mk\n");
	EXPECT_EQ(offered("make "), (strings{"first"}));
	put("more.mk", "included: x ## From there\ninclude GNUmakefile more.mk\n");
	EXPECT_EQ(told("make "), (strings{"first: ", "included: From there"})) << "it was looked for";
	put("sub/Makefile", "below: x\n");
	put("sub/rules", "named: x\n");
	for (const char* line : {"make -C sub ", "make -Csub ", "make --directory=sub ", "make --directory sub "})
		EXPECT_EQ(offered(line), (strings{"below"})) << line;
	EXPECT_EQ(offered("make -C sub -f rules "), (strings{"named"}));
	EXPECT_EQ(offered("make -f sub/rules -f Makefile "), (strings{"named", "third"}));
	EXPECT_EQ(offered("make --file=sub/rules "), (strings{"named"}));
	EXPECT_EQ(offered("sudo make -C sub "), (strings{"below"}));
	// A word that is no target.
	for (const char* line : {"make -f ", "make X=f", "make -", "make -C \"$x\" "}) {
		const strings rows = offered(line);
		EXPECT_EQ(std::count(rows.begin(), rows.end(), "first"), 0) << line;
	}
	// The directory above has nothing to do with it.
	shell.values["PWD"] = root + "/sub";
	std::filesystem::remove(root + "/sub/Makefile");
	EXPECT_EQ(offered("make f"), strings{});
}

TEST_F(UiProjectCompletion, AMakefileThatMeansHarm) {
	put("Makefile", "good: x ## a\x1b[2Jb\xc2\x9b""c\nbad\x1b[31m: x\n-f: x\n;rm: x\n`id`: x\nal*: x\n"
	                "a\xe2\x80\xae""b: x\n");
	EXPECT_EQ(told("make "), (strings{"\\;rm: ", "\\`id\\`: ", "good: a [2Jb c"}));
	put("Makefile", "good: x\n\\");
	EXPECT_EQ(offered("make "), (strings{"good"}));
	put("Makefile", std::string(1000, '(') + "x: y\n: z\n:\n::\n=\n:=\ngood:");
	EXPECT_EQ(offered("make "), (strings{"good"}));
	put("Makefile", "define a\ngood: x\n");
	EXPECT_EQ(offered("make g"), strings{});
	put("Makefile", "good: x\n#" + std::string(k_most_text, 'x'));
	EXPECT_EQ(offered("make g"), strings{});
	std::string many;
	for (int i = 0; i < 20'000; ++i)
		many += "target" + std::to_string(i) + ": x\n";
	put("Makefile", many);
	EXPECT_EQ(offered("make ").size(), 20'000u);
	std::filesystem::remove(root + "/Makefile");
	fifo("Makefile");
	EXPECT_EQ(offered("make g"), strings{});
}

TEST(UiRexWire, MembersOneAfterTheOther) {
	const std::string_view object = R"( { "a" : 1 , "b\"" : {"c": [2, "}"]}, "d":null} )";
	std::string got;
	std::string_view key;
	std::string_view value;
	std::size_t at = 0;
	while (rex::json_next_member(object, at, key, value))
		got += std::string{key} + "=" + std::string{value} + ";";
	EXPECT_EQ(got, R"(a=1;b\"={"c": [2, "}"]};d=null;)");
	for (const std::string_view none : {"", "{}", "[]", "{,}", "{\"a\"}", "{\"a\":}", "{\"a"}) {
		at = 0;
		EXPECT_FALSE(rex::json_next_member(none, at, key, value)) << none;
	}
}
