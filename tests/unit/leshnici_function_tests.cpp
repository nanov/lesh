// `take` and `extract` (#418): shell functions of lesh's own behind a builtin's
// name. Each case runs the real binary in a folder of its own.

#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

namespace {

class LeshniciFunctions : public ::testing::Test {
protected:
	void SetUp() override {
		char name[] = "/tmp/lesh-functions.XXXXXX";
		ASSERT_NE(::mkdtemp(name), nullptr);
		_dir = std::filesystem::canonical(name).string();
		shell("mkdir home bin w src src/proj src/proj/sub; cd src; echo a >proj/a; echo b >proj/sub/b;"
		      "echo one >one.txt; echo g >'g h.txt'; tar czf ../w/proj.tar.gz proj;"
		      "tar cf ../w/many-1.2.tar proj one.txt; tar czf ../w/-dash.tgz one.txt;"
		      "gzip -c one.txt >../w/one.txt.gz; gzip -c 'g h.txt' >'../w/g h.txt.gz';"
		      "echo junk >../w/bad.tar.gz; echo x >../w/what.foo");
	}
	void TearDown() override { std::filesystem::remove_all(_dir); }

	// What `script` writes, both streams, in the folder with the archives.
	std::string run(const std::string& script, const std::string& options = "-o leshnici",
	                const std::string& path = "/usr/bin:/bin") {
		std::ofstream{_dir + "/script"} << script;
		return shell("cd w; env -i HOME='" + _dir + "/home' TMPDIR='" + _dir + "' PATH='" + path
		             + "' '" LESH_BINARY "' " + options + " ../script 2>&1");
	}
	std::string shell(const std::string& command) {
		std::string out;
		std::FILE* const from = ::popen(("cd '" + _dir + "'; " + command).c_str(), "r");
		if (from == nullptr)
			return "popen failed";
		char block[4096];
		for (std::size_t got; (got = std::fread(block, 1, sizeof block, from)) != 0;)
			out.append(block, got);
		::pclose(from);
		return out;
	}
	[[nodiscard]] bool has(const std::string& name) const {
		return std::filesystem::exists(_dir + "/w/" + name);
	}

	std::string _dir;
};

} // namespace

TEST_F(LeshniciFunctions, ExtractGivesOneThingUnderItsNameAndSeveralInADirectory) {
	EXPECT_EQ(run("extract proj.tar.gz many-1.2.tar one.txt.gz 'g h.txt.gz' -dash.tgz; echo $?\n"),
	          "proj.tar.gz -> proj/\nmany-1.2.tar -> many-1.2/\none.txt.gz -> one.txt\n"
	          "g h.txt.gz -> g h.txt\n-dash.tgz -> -dash/\n0\n");
	EXPECT_TRUE(has("proj/sub/b"));
	EXPECT_TRUE(has("many-1.2/proj/a") && has("many-1.2/one.txt"));
	EXPECT_EQ(shell("cat w/one.txt 'w/g h.txt' w/-dash/one.txt"), "one\ng\none\n");
	EXPECT_EQ(shell("ls -A w | wc -l | tr -d ' '"), "12\n") << "nothing is left lying about";
}

TEST_F(LeshniciFunctions, ExtractWritesOverNothing) {
	EXPECT_EQ(run("mkdir proj; echo mine >one.txt; extract proj.tar.gz one.txt.gz; cat one.txt; ls proj\n"
	              "extract proj.tar.gz; echo $?\n"),
	          "proj.tar.gz -> proj-2/\none.txt.gz -> one.txt-2/\nmine\nproj.tar.gz -> proj-3/\n0\n");
	EXPECT_TRUE(has("proj-2/proj/a") && has("one.txt-2/one.txt") && has("proj-3/proj/a"));
}

TEST_F(LeshniciFunctions, ExtractRemovesOnlyWhatItUnpackedAndUnpacksElsewhere) {
	// The status is tar's: 1 from bsdtar, 2 from GNU's.
	EXPECT_EQ(run("extract -r -t new/deep proj.tar.gz bad.tar.gz 2>/dev/null; echo $(( $? != 0 ))\n"),
	          "proj.tar.gz -> new/deep/proj/\n1\n");
	EXPECT_TRUE(has("new/deep/proj/a") && has("bad.tar.gz"));
	EXPECT_FALSE(has("proj.tar.gz") || has("new/deep/bad"));
}

TEST_F(LeshniciFunctions, ExtractSaysWhatIsWrong) {
	const std::string out = run("extract what.foo nofile one.txt.gz; echo $?; pwd | sed 's,.*/,,'\n"
	                            "extract -x; echo $?; extract >/dev/null 2>&1; echo $?\n");
	EXPECT_NE(out.find("extract: not an archive it knows: what.foo\nextract: no such file: nofile\n"
	                   "one.txt.gz -> one.txt\n1\nw\nextract: no such option: -x\n"),
	          std::string::npos)
		<< out;
	EXPECT_FALSE(has("what"));
}

TEST_F(LeshniciFunctions, TakeMakesTheDirectoriesAndGoesIntoTheLast) {
	EXPECT_EQ(run("top=$PWD; w() { print -r -- ${PWD#$top/}; }\n"
	              "take 'a b/c' d/e; w; cd $top; take -- -1; w; cd $top; take $top/f; w\n"
	              "take one 2>/dev/null; w; setopt autopushd; take g; w; cd -; w\n"
	              "x=$(take h; w); echo $x; w; take; echo $?\n"),
	          "d/e\n-1\nf\nf/one\nf/one/g\nf/one\nf/one/h\nf/one\n"
	          "usage: take [-h] directory ...\n       take url-of-an-archive | url-of-a-git-repository\n1\n");
}

TEST_F(LeshniciFunctions, TheyMeanTheSameUnderOtherOptionsAndPresets) {
	constexpr const char* script = "take 'o p'; cd ..; extract proj.tar.gz; echo $?\n";
	constexpr const char* expected = "proj.tar.gz -> proj/\n0\n";
	EXPECT_EQ(run(script, "-o leshnici -o ksharrays -o shwordsplit -o globsubst -o nounset -o errexit"),
	          expected);
	for (const char* preset : {"--emulate sh -o leshnici", "--emulate bash -o leshnici"}) {
		shell("rm -rf w/proj 'w/o p'");
		EXPECT_EQ(run(script, preset), expected) << preset;
		EXPECT_TRUE(has("o p") && has("proj/a")) << preset;
	}
}

// What the user has comes first: an alias, a function, a program in PATH.
TEST_F(LeshniciFunctions, TheUsersOwnComesFirst) {
	shell("printf '#!/bin/sh\\necho program \"$@\"\\n' >bin/extract; chmod +x bin/extract");
	const std::string path = _dir + "/bin:/usr/bin:/bin";
	EXPECT_EQ(run("extract a; command extract b; echo c | extract d; echo $(extract e)\n", "-o leshnici", path),
	          "program a\nprogram b\nprogram d\nprogram e\n");
	EXPECT_EQ(run("extract() { echo function $1; }; extract a\nalias extract='echo alias'\nextract b\n",
	              "-o leshnici", path),
	          "function a\nalias b\n");
	EXPECT_EQ(run("take() { echo mine; }; take x\n"), "mine\n");
	EXPECT_FALSE(has("x"));
}

// Before the first call there is the row and no function, and without the option
// there is neither.
TEST_F(LeshniciFunctions, NothingIsReadBeforeTheFirstCall) {
	EXPECT_EQ(run("echo ${#functions}; whence -v take; take a; whence -v take; echo ${(k)functions}\n"
	              "unfunction take; whence -v take; command take b; echo $?\n"),
	          "0\ntake is a shell builtin\ntake is a shell function from lesh\ntake\n"
	          "take is a shell builtin\n../script:2: command not found: take\n127\n");
	EXPECT_EQ(run("take a; echo $?; autoload -Uz take; take a; echo ${PWD##*/}\n", ""),
	          "../script:1: command not found: take\n127\na\n");
}
