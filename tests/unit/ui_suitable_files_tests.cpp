// The files that suit a command stand first (#407), and the others behind them.

#include "project_fixture.h"

#include "spec/command_spec.h"

namespace {

using namespace lesh::ui;
using lesh::testing::strings;

class UiCompleteSuitable : public ::testing::Test, public lesh::testing::project_fixture {
public:
	void fish(const std::string& command, std::string_view text) {
		const std::string directory = scratch.file("fish");
		put(directory + "/" + command + ".fish", text);
		lesh::tl::vector<lesh::tl::small_string> directories;
		directories.emplace_back(directory);
		providers.set_fish(lesh::tl::make_unique<fish_completions>(std::move(directories)));
	}
	std::string first(std::string_view line) {
		const strings rows = offered(line);
		return rows.empty() ? "(none)" : rows.front();
	}
	void files(std::initializer_list<const char*> names) {
		for (const char* one : names)
			put(one, "");
	}
};

} // namespace

TEST(CommandSpecSuits, AnEndingOrAWholeName) {
	using lesh::spec::suits_a;
	EXPECT_TRUE(suits_a("a.ts", ".tsx .ts"));
	EXPECT_TRUE(suits_a("photo.JPG", ".png .jpg"));
	EXPECT_TRUE(suits_a("x.tar.gz", ".tar.gz"));
	EXPECT_TRUE(suits_a("Makefile", ".mk Makefile"));
	EXPECT_FALSE(suits_a("makefile", "Makefile"));
	EXPECT_FALSE(suits_a("MyMakefile", "Makefile"));
	EXPECT_FALSE(suits_a(".ts", ".ts")) << "a hidden file, not an ending";
	EXPECT_FALSE(suits_a("ats", ".ts"));
	EXPECT_FALSE(suits_a("a.ts", ""));
	EXPECT_FALSE(suits_a("", " . "));
}

TEST_F(UiCompleteSuitable, StandFirstAndTheOthersStay) {
	files({"alpha.txt", "beta.py", "delta.PY", "sub/x", "zeta.py", "beta.ts", "gamma.md"});
	EXPECT_EQ(offered("python "),
	          (strings{"beta.py", "delta.PY", "zeta.py", "alpha.txt", "beta.ts", "gamma.md", "sub"}));
	EXPECT_EQ(offered("tsc "),
	          (strings{"beta.ts", "alpha.txt", "beta.py", "delta.PY", "gamma.md", "sub", "zeta.py"}));
	EXPECT_EQ(offered("sudo python be"), (strings{"beta.py", "beta.ts"}));
	EXPECT_EQ(offered("tsc be"), (strings{"beta.ts", "beta.py"}));
	// What a program's own arguments are, nobody knows; nor another command's.
	const strings plain{"alpha.txt", "beta.py", "beta.ts", "delta.PY", "gamma.md", "sub", "zeta.py"};
	EXPECT_EQ(offered("python beta.py "), plain);
	EXPECT_EQ(offered("unknown "), plain);
	EXPECT_EQ(offered("ruby "), plain) << "none suits: the order is as it was";
}

TEST_F(UiCompleteSuitable, ByTheSubcommandAndTheOption) {
	files({"a.txt", "b.tar.gz", "c.yaml", "d.json", "Dockerfile", "z.jar", "z.java"});
	for (const char* line : {"tar xf ", "tar -xf ", "tar xvzf ", "tar --file ", "tar -x -f ", "gtar -tf "})
		EXPECT_EQ(first(line), "b.tar.gz") << line;
	EXPECT_EQ(first("tar cf new.tar "), "Dockerfile");
	EXPECT_EQ(first("kubectl apply -f "), "c.yaml");
	EXPECT_EQ(offered("kubectl apply -f "),
	          (strings{"c.yaml", "d.json", "Dockerfile", "a.txt", "b.tar.gz", "z.jar", "z.java"}));
	EXPECT_EQ(first("java -jar "), "z.jar");
	EXPECT_EQ(first("tsc -p "), "d.json");
	EXPECT_EQ(first("docker build -f "), "Dockerfile");
}

TEST_F(UiCompleteSuitable, AsAFishFileSaysIt) {
	files({"a.txt", "b.foo", "c.bar", "d.py"});
	fish("python", "complete -c python -s x -r -k -a '(__fish_complete_suffix .foo .bar)'\n"
	               "complete -c python -s h -d help\n");
	EXPECT_EQ(offered("python -x "), (strings{"b.foo", "c.bar", "a.txt", "d.py"}));
	EXPECT_EQ(first("python "), "d.py") << "it says nothing there: lesh's own row";
	fish("own", "complete -c own -k -xa '(__fish_complete_suffix (commandline -ct) .bar)'\n"
	            "complete -c own -s h -d help\n");
	EXPECT_EQ(first("own "), "c.bar");
}

TEST_F(UiCompleteSuitable, TheListInHandAnswersAsAFreshOneDoes) {
	files({"beta.py", "bear.txt", "best.py", "bend.md"});
	EXPECT_EQ(offered("python be"), (strings{"best.py", "beta.py", "bear.txt", "bend.md"}));
	EXPECT_EQ(offered("python be"), (strings{"best.py", "beta.py", "bear.txt", "bend.md"}));
	EXPECT_EQ(offered("tsc be"), (strings{"bear.txt", "bend.md", "best.py", "beta.py"}));
}
