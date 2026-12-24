#include "leshnici/coreutils/grep/regex.h"

#include "leshnici/leshnici.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

// grep (#436). What it answers is compared with the real ones, byte for byte, by
// tools/grep_diff.py. Here is what that cannot see: that the filter in front of
// the DFA only ever adds candidates, that the DFA's table keeps to its bound, and
// that the question "is this one the external's?" has one answer everywhere.

namespace {

namespace g = lesh::leshnici::coreutils::grep;
using namespace lesh::runtime;

std::vector<std::string> lines_of(g::regex& re, const std::string& text) {
	std::vector<std::string> out;
	const char* p = text.data();
	const char* const end = p + text.size();
	g::line hit;
	while (p < end && re.find(p, end, hit)) {
		out.emplace_back(hit.begin, hit.end);
		p = hit.end + 1;
	}
	return out;
}

bool compile(g::regex& re, std::string_view pattern, g::regex_options with) {
	return re.compile({&pattern, 1}, with);
}

class pattern_maker {
public:
	explicit pattern_maker(unsigned seed) : _random(seed) {}
	std::size_t below(std::size_t n) { return _random() % n; }
	char letter() { return "abcde "[below(6)]; }
	std::string choice(int depth) {
		std::string out = sequence(depth);
		if (below(4) == 0)
			out += "|" + sequence(depth);
		return out;
	}

private:
	std::string sequence(int depth) {
		std::string out;
		for (std::size_t n = 1 + below(depth == 0 ? 5 : 3); n > 0; --n) {
			const std::size_t kind = below(12);
			if (kind < 6)
				out += letter();
			else if (kind < 8)
				out += '.';
			else if (kind < 10)
				out += std::string{below(2) == 0 ? "[" : "[^"} + "abcde"[below(5)] + "abcde"[below(5)] + "]";
			else if (depth < 3)
				out += "(" + choice(depth + 1) + ")";
			else
				out += letter();
			if (below(3) == 0)
				out += std::vector<std::string>{"*", "+", "?", "{2}", "{1,3}", "{2,}"}[below(6)];
		}
		return out;
	}
	std::mt19937 _random;
};

TEST(LeshniciGrepRegex, TheFilterDropsNoLine) {
	pattern_maker make{436};
	std::string text;
	for (int i = 0; i < 400; ++i) {
		for (std::size_t n = make.below(30); n > 0; --n)
			text += make.letter();
		text += '\n';
	}
	// The first four lost lines to the cut in ugrep's DFA.
	std::vector<std::string> patterns{"a?(c|c.){2,}.e", ".{1,3}(a*[^ae]d)c", "c.[ae][^bd]b+.{1,3}",
	                                  "[^ac]b|a{2}.ad", "[a-e]+d$", "bead", "b.*e.*c",
	                                  "bea|dd", "bea|dab|cced"};
	while (patterns.size() < 600)
		patterns.push_back(make.choice(0));
	unsigned answered = 0;
	for (const std::string& pattern : patterns) {
		for (const bool utf8 : {false, true}) {
			g::regex with, without;
			g::regex_options options{.real = g::flavour::gnu, .syntax = g::syntax_kind::extended,
			                         .utf8 = utf8};
			if (!compile(with, pattern, options))
				continue;
			options.filter = false;
			ASSERT_TRUE(compile(without, pattern, options)) << pattern;
			++answered;
			ASSERT_EQ(lines_of(with, text), lines_of(without, text)) << pattern;
		}
	}
	EXPECT_GT(answered, 900U);
}

TEST(LeshniciGrepRegex, AFullTableIsStartedAgainAndHoldsNoMore) {
	// 2^15 states, more than fit: which of the last fifteen letters were an `a`.
	g::regex re;
	ASSERT_TRUE(compile(re, "^[ab]*a[ab]{15}c$",
	                    {.real = g::flavour::gnu, .syntax = g::syntax_kind::extended}));
	std::mt19937 random{7};
	std::string text;
	std::vector<std::string> expected;
	for (int i = 0; i < 3000; ++i) {
		std::string line;
		for (int n = 0; n < 60; ++n)
			line += (random() & 1) != 0 ? 'a' : 'b';
		line += 'c';
		if (line[line.size() - 17] == 'a')
			expected.push_back(line);
		text += line + '\n';
	}
	EXPECT_EQ(lines_of(re, text), expected);
	EXPECT_GT(re.flushes(), 0U);
	EXPECT_LT(re.bytes_held(), 3 * g::regex::kMaxTable);
}

TEST(LeshniciGrepRegex, WhatIsNotSureIsRefused) {
	for (const std::string_view pattern :
	     {"(a)\\1", "a{1,999}", "a**", "*a", "a|", "(a", "[a", "[[.a.]]", "[[:nosuch:]]", "a\\",
	      "((((a{200}){200}){200}){200})", "(^a)?b"}) {
		g::regex re;
		EXPECT_FALSE(compile(re, pattern,
		                     {.real = g::flavour::gnu, .syntax = g::syntax_kind::extended}))
			<< pattern;
	}
}

class LeshniciGrepTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;
	std::string text = scratch.file("text");

	void SetUp() override {
		lesh::leshnici::install_builtins(state);
		std::ofstream{text} << "one\ntwo\none two\n";
		(void)run("set -o leshnici");
	}
	int run(const std::string& source) {
		tree_walking_executor ex{pool, state};
		return ex.run(lesh::syntax::parse(pool, source));
	}
	std::string capture(const std::string& source) {
		const std::string path = scratch.file("out");
		(void)run("{ " + source + "\n} >" + path);
		std::ifstream in{path};
		std::ostringstream all;
		all << in.rdbuf();
		return all.str();
	}
	// The places a command is classified in.
	std::vector<std::string> places(const std::string& command) const {
		return {command, "command " + command, command + " | cat", ": | " + command,
		        "x=$(" + command + "); echo \"$x\"", command + " & wait",
		        "( " + command + " )", "x=$(: | " + command + "); echo \"$x\""};
	}
};

TEST_F(LeshniciGrepTest, AGrepItDoesNotKnowIsRunEverywhere) {
	const std::string bin = scratch.file("bin");
	ASSERT_EQ(::mkdir(bin.c_str(), 0755), 0);
	std::ofstream{bin + "/grep"} << "#!/bin/sh\necho another\n";
	ASSERT_EQ(::chmod((bin + "/grep").c_str(), 0755), 0);
	(void)run("PATH=" + bin + ":/usr/bin:/bin");
	for (const std::string& line : places("grep one " + text))
		EXPECT_EQ(capture(line), "another\n") << line;
	(void)run("set +o leshnici");
	EXPECT_EQ(capture("grep one " + text), "another\n");
}

TEST_F(LeshniciGrepTest, OneAnswerEverywhereAndWordsAreExpandedOnce) {
	// A status only the real one can have, for what is left to it.
	(void)run("PATH=/usr/bin:/bin; export LC_ALL=C");
	for (const std::string& line : places("grep -c one " + text))
		EXPECT_EQ(capture(line), "2\n") << line;
	for (const std::string& line : places("grep -c '\\(one\\) two\\|\\(t\\)\\2' " + text))
		EXPECT_EQ(capture(line), "1\n") << line;
	(void)run("i=0");
	EXPECT_EQ(capture("grep -c \"one$((i += 1))*\" " + text + "; echo $i"), "2\n1\n");
	EXPECT_EQ(capture("grep -c \"\\(o\\)\\1\\|one$((i += 1))*\" " + text + "; echo $i"), "2\n2\n");
}

#if defined(__APPLE__)
TEST_F(LeshniciGrepTest, WhatItAnswersStartsNoProgram) {
	(void)run("PATH=/usr/bin:/bin; export LC_ALL=C");
	(void)run("hash -r");
	EXPECT_EQ(capture("grep -n two " + text), "2:two\n3:one two\n");
	EXPECT_EQ(state.commands().find("grep", state.search_path()), nullptr);
	(void)run("grep -z two " + text + " >/dev/null");
	EXPECT_NE(state.commands().find("grep", state.search_path()), nullptr);
	// And now that the path is known, still.
	EXPECT_EQ(capture("grep -c two " + text), "2\n");
}
#endif

} // namespace
