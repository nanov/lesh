// The limit on what one shell holds (#493): the arithmetic in this process, and
// each way to meet it in a shell of its own.
//
// NO PRODUCER HERE IS ENDLESS. Each writes 40 MB against a limit of 8, so a lane
// that stopped asking fails its test and does not fill the machine.

#include "leshtl/heap.h"
#include "leshtl/memory_limit.h"
#include "leshtl/small_string.h"

#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>

namespace limit = lesh::tl::memory_limit;

namespace {

constexpr std::size_t kMiB = std::size_t{1} << 20;
constexpr std::size_t kGiB = std::size_t{1} << 30;

class MemoryLimit : public ::testing::Test {
protected:
	void SetUp() override { limit::set_for_test(8 * kMiB); }
	void TearDown() override { limit::set_for_test(0); }
};

TEST(MemoryLimitShare, IsAQuarterOfTheMachineAndASixteenthWhenMemoryIsShort) {
	EXPECT_EQ(limit::share_of(24 * kGiB, false), 6 * kGiB);
	EXPECT_EQ(limit::share_of(24 * kGiB, true), 3 * kGiB / 2);
	EXPECT_EQ(limit::share_of(8 * kGiB, false), 2 * kGiB);
	EXPECT_EQ(limit::share_of(8 * kGiB, true), kGiB / 2);
}

TEST(MemoryLimitShare, OfThisMachineRefusesWhatNoMachineHas) {
	limit::set_for_test(0);
	EXPECT_FALSE(limit::has_room(std::size_t{1} << 50));
	// A refusal is the caller's to report: nothing was passed.
	EXPECT_FALSE(limit::passed());
}

TEST_F(MemoryLimit, SmallBlocksAreNeverAskedAbout) {
	limit::pass();
	EXPECT_TRUE(limit::has_room(limit::kCounted - 1));
	EXPECT_FALSE(limit::has_room(limit::kCounted));
	EXPECT_TRUE(limit::take());
	EXPECT_FALSE(limit::take());
	EXPECT_TRUE(limit::has_room(limit::kCounted));
}

TEST_F(MemoryLimit, CountsWhatIsHeldAndNotWhatWasFreed) {
	EXPECT_TRUE(limit::has_room(6 * kMiB));
	void* const held = lesh::tl::alloc(5 * kMiB);
	std::memset(held, 1, 5 * kMiB);
	EXPECT_FALSE(limit::has_room(6 * kMiB));
	lesh::tl::free(held);
	EXPECT_TRUE(limit::has_room(6 * kMiB));
	EXPECT_FALSE(limit::passed());
}

TEST_F(MemoryLimit, AllocServesTheBlockAndNotesTheLimit) {
	void* const block = lesh::tl::alloc(9 * kMiB);
	ASSERT_NE(block, nullptr);
	std::memset(block, 1, 9 * kMiB);
	EXPECT_TRUE(limit::passed());
	lesh::tl::free(block);
}

// A block that gets smaller asks for nothing, and passes no limit.
TEST_F(MemoryLimit, ABlockThatShrinksIsNoGrowth) {
	void* block = lesh::tl::alloc(5 * kMiB);
	std::memset(block, 1, 5 * kMiB);
	block = lesh::tl::realloc(block, 4 * kMiB);
	EXPECT_FALSE(limit::passed());
	EXPECT_TRUE(limit::has_room(3 * kMiB));
	lesh::tl::free(block);
}

// What the parent holds is not the child's, and what the child takes is.
TEST_F(MemoryLimit, AForkedChildHasAWholeOneAndNothingToReport) {
	// Larger than what malloc keeps from the cases before.
	limit::set_for_test(24 * kMiB);
	void* const inherited = lesh::tl::alloc(15 * kMiB);
	std::memset(inherited, 1, 15 * kMiB);
	EXPECT_FALSE(limit::has_room(18 * kMiB));
	limit::pass();
	limit::forked();
	EXPECT_FALSE(limit::passed());
	EXPECT_TRUE(limit::has_room(18 * kMiB));
	void* const own = lesh::tl::alloc(15 * kMiB);
	std::memset(own, 1, 15 * kMiB);
	EXPECT_FALSE(limit::has_room(18 * kMiB));
	lesh::tl::free(own);
	lesh::tl::free(inherited);
}

TEST_F(MemoryLimit, AStringSaysWhetherItCanHold) {
	const lesh::tl::small_string s{"abc"};
	EXPECT_TRUE(s.can_hold(100));
	EXPECT_TRUE(s.can_hold(kMiB));
	EXPECT_FALSE(s.can_hold(9 * kMiB));
}

// Blocks of 8 MB and more are mappings of their own on macOS.
TEST(MemoryLimitBlocks, KeepTheirBytesAcrossEveryKindOfRealloc) {
	limit::set_for_test(400 * kMiB);
	auto* block = static_cast<unsigned char*>(lesh::tl::alloc(100));
	std::size_t have = 100;
	std::memset(block, 7, have);
	for (const std::size_t size : {std::size_t{100} * 1024, 9 * kMiB, 20 * kMiB, 10 * kMiB, kMiB,
	                               12 * kMiB, std::size_t{50}}) {
		block = static_cast<unsigned char*>(lesh::tl::realloc(block, size));
		ASSERT_NE(block, nullptr);
		const std::size_t kept = std::min(have, size);
		for (std::size_t i = 0; i < kept; i += kept / 50)
			ASSERT_EQ(block[i], 7) << size << " at " << i;
		ASSERT_EQ(block[kept - 1], 7) << size;
		std::memset(block, 7, size);
		have = size;
	}
	lesh::tl::free(block);
	// More of them than the table has places for; never touched, so never held.
	void* many[40];
	for (void*& one : many) {
		one = lesh::tl::alloc(8 * kMiB);
		ASSERT_NE(one, nullptr);
	}
	for (void* const one : many)
		lesh::tl::free(one);
	EXPECT_EQ(limit::g_mapped, 0u);
	limit::set_for_test(0);
}

// --- in a shell ---------------------------------------------------------------------

constexpr const char* kProducer = "head -c 40000000 /dev/zero | tr '\\0' a";
constexpr const char* kZeros = "head -c 40000000 /dev/zero";
constexpr const char* kLimited = "LESH_MEMORY_LIMIT=8388608 " LESH_BINARY " ";

struct lane {
	const char* name;
	const char* variable;
};
constexpr lane kLanes[] = {
	{"the default", ""},
	{"LESH_SPAWN=fork", "LESH_SPAWN=fork "},
	{"LESH_SUBSHELL=fork", "LESH_SUBSHELL=fork "},
};

lesh::testing::session_output run_limited(const std::string& preset, const std::string& script,
                                          const std::string& variable = "") {
	const lesh::testing::temp_path scratch;
	const std::string file = scratch.file("script");
	std::ofstream{file} << script;
	return lesh::testing::run_in_session(variable + kLimited + "--emulate " + preset +
	                                     " " + file + " 2>&1");
}

std::string filled(std::string text, std::string_view from, const std::string& to) {
	for (std::size_t at = 0; (at = text.find(from, at)) != text.npos; at += to.size())
		text.replace(at, from.size(), to);
	return text;
}

// A file larger than the limit.
std::string big_file(const lesh::testing::temp_path& scratch) {
	const std::string big = scratch.file("big");
	EXPECT_EQ(lesh::testing::run_in_session(std::string{kProducer} + " > " + big).status, 0);
	return big;
}

// `script` fails with the message, said once, as an expansion error does in that
// preset: the shell ends with 1 in zsh's and with 2 in sh's, and in bash's the
// line is abandoned and the next one runs.
void expect_ends(const std::string& script, const std::string& what, bool in_sh = true) {
	for (const lane& l : kLanes) {
		for (const std::string preset : {"zsh", "bash", "sh"}) {
			if (preset == "sh" && !in_sh)
				continue;
			SCOPED_TRACE(preset + ", " + l.name + ": " + script);
			const auto r = run_limited(preset, script + "; echo went-on\necho next=$?\n", l.variable);
			EXPECT_EQ(r.status, preset == "sh" ? 2 : preset == "zsh" ? 1 : 0) << r.out;
			EXPECT_EQ(r.out.find("next=1") != std::string::npos, preset == "bash") << r.out;
			EXPECT_NE(r.out.find(what + "too large: the shell may hold 8 MiB of memory"),
			          std::string::npos)
				<< r.out;
			EXPECT_EQ(r.out.find("too large"), r.out.rfind("too large")) << r.out;
			EXPECT_EQ(r.out.find("went-on"), std::string::npos) << r.out;
		}
	}
}

TEST(MemoryLimitShell, ACommandSubstitutionEndsInEveryLane) {
	const std::string what = "command substitution: ";
	for (const char* body : {
			 "$(ZEROS)",  // one external
			 "`ZEROS`",
			 "$(PRODUCER)",                                // a pipeline
			 "$(echo a; ZEROS; echo b)",                   // a layer that spawns
			 "$(echo a; ( trap '' USR1; ZEROS ) & wait)",  // a layer that forks
			 "$(ZEROS | { cat; })",
			 "$(printf %40000000d 1)",  // a builtin into the sink
			 "$(echo a; printf %40000000d 1)",
			 "$(i=0; while [ $i -lt 40 ]; do printf %1000000d 1; i=$((i+1)); done)",
		 })
		expect_ends("x=" + filled(filled(body, "ZEROS", kZeros), "PRODUCER", kProducer), what);
	expect_ends(std::string{": \"$("} + kProducer + ")\"", what);
	expect_ends(std::string{"for i in $("} + kProducer + "); do :; done", what);
}

TEST(MemoryLimitShell, AFileReadByTheShellEnds) {
	const lesh::testing::temp_path scratch;
	const std::string big = big_file(scratch);
	expect_ends("x=$(<" + big + ")", "command substitution: ", false);
	expect_ends("read x < " + big, "input: ");
	for (const std::string preset : {"zsh", "bash", "sh"}) {
		const auto r = run_limited(preset, ". " + big + "\necho next=$?\n");
		EXPECT_NE(r.out.find(".: too large"), std::string::npos) << preset << r.out;
		EXPECT_EQ(r.out.find("next=1") != std::string::npos, preset == "bash") << preset << r.out;
	}
}

TEST(MemoryLimitShell, WhatTheShellGrowsItselfEnds) {
	expect_ends("x=aaaaaaaaaaaaaaaa; while :; do x=$x$x; done", "");
	expect_ends("x=aaaaaaaaaaaaaaaa; while :; do x+=$x; done", "x: ", false);
	expect_ends("a=(a b c d); while :; do a+=(\"${a[@]}\"); done", "", false);
	for (const char* script :
	     {"x=${(l:40000000:)x}", "x=${(r:40000000::ab:)x}",
	      "y=${(l:1000000::a:)y}; x=${y//a/bbbbbbbbbbbbbbbbbbbb}",
	      "y=${(l:2000000::a :)y}; x=(${(s: :)y} ${(s: :)y} ${(s: :)y} ${(s: :)y})",
	      // `:f` and `:F` have no other end (#505).
	      "x=a; x=${x:fgs/a/aaaaaaaa/}", "x=\"a'b\"; x=${x:fq}", "x=a; x=${x:F(99999999999)gs/a/&&/}",
	      "x=${(l:200000::a:)}; x=${x:gs/a/&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&/}",
	      "setopt histsubstpattern extendedglob; x=ab; x=${x:fs/(#b)(?)(?)/$match[2]$match[1]/}",
	      "x='ab ab'; x=${x:wfs/ab/ba/}${x:wfs/b/ab/}",
	      "typeset -A h; n=0; v=${(l:900::a:)v}; while :; do h[$((++n))]=$v; done"}) {
		const auto r = run_limited("zsh", std::string{script} + "\necho went-on\n");
		EXPECT_EQ(r.status, 1) << script << "\n" << r.out;
		EXPECT_NE(r.out.find("too large: the shell may hold 8 MiB"), std::string::npos)
			<< script << "\n" << r.out;
		EXPECT_EQ(r.out.find("went-on"), std::string::npos) << script << "\n" << r.out;
	}
}

// A Ctrl-C ends what neither grows nor settles (#505). It is sent again until the
// shell is gone: the first may come before the expansion has begun.
TEST(MemoryLimitShell, AnInterruptEndsAModifierThatNeverSettles) {
	for (const char* modifier : {"x:F(99999999999)s/a/ab/", "x:fs/b/ab/", "x:fs/ab/abab/"}) {
		const auto r = run_limited("zsh", std::string{"trap 'echo trapped' INT; x=ab\n"
			"(for i in {1..100}; do sleep .1; kill -INT $$ || exit; done) 2>/dev/null &\n"
			"y=${"} + modifier + "}; echo went-on\n");
		EXPECT_EQ(r.status, 1) << r.out;
		EXPECT_NE(r.out.find("expansion: interrupted"), std::string::npos) << r.out;
		EXPECT_NE(r.out.find("trapped"), std::string::npos) << r.out;
		EXPECT_EQ(r.out.find("went-on"), std::string::npos) << r.out;
	}
}

// `eval` contains the failure in the zsh and bash presets, so what the variable
// holds afterwards can be asked - and so can whether the memory came back.
TEST(MemoryLimitShell, TheVariableKeepsItsValueAndTheNextOneWorks) {
	const lesh::testing::temp_path scratch;
	const std::string big = big_file(scratch);
	for (const lane& l : kLanes) {
		for (const std::string preset : {"zsh", "bash"}) {
			for (std::string script :
			     {"x=$(ZEROS)", "x+=$(ZEROS)", "x=$(echo a; ZEROS)", "x=$(<BIG)", "read x < BIG",
			      "read -d \"\" x < BIG", "printf -v x %40000000d 1", "x=(1 $(PRODUCER))",
			      "x=$x$(PRODUCER)"}) {
				SCOPED_TRACE(preset + ", " + l.name + ": " + script);
				script = filled(filled(filled(script, "ZEROS", kZeros), "PRODUCER", kProducer),
				                "BIG", big);
				const auto r = run_limited(preset,
				                           "x=old\neval '" + filled(script, "'", "'\\''") +
				                               "'\necho \"$? $x\"\n"
				                               "y=$(head -c 1000000 /dev/zero | tr '\\0' a)\n"
				                               "echo ${#y}\n",
				                           l.variable);
				EXPECT_NE(r.out.find("\n1 old\n1000000\n"), std::string::npos) << r.out;
			}
		}
	}
}

TEST(MemoryLimitShell, MapfileKeepsItsArray) {
	const auto r = run_limited("bash", std::string{"x=(1 2)\neval 'mapfile x < <("} + kZeros +
	                                       " | tr \"\\0\" \"\\n\")'\necho \"$? ${x[*]}\"\n");
	EXPECT_NE(r.out.find("input: too large"), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("\n1 1 2\n"), std::string::npos) << r.out;
}

// What nobody reads any more is ended and reaped, and a child of the shell's that
// has gone quiet too: the script ends long before the sleep would.
// With SIGPIPE ignored on entry, as below a Python parent, the producer ignores it
// too; with SIGTERM as well, nothing but SIGKILL is left.
TEST(MemoryLimitShell, TheProducerIsGone) {
	for (const char* const ignored : {"trap - PIPE TERM; ", "trap '' PIPE; ", "trap '' PIPE TERM; "}) {
		for (const lane& l : kLanes) {
			for (const std::string body : {"$(PRODUCES)", "$(echo a; PRODUCES)", "$(PRODUCES | cat)"}) {
				SCOPED_TRACE(std::string{ignored} + l.name + ": " + body);
				const lesh::testing::temp_path scratch;
				const std::string pid = scratch.file("pid");
				// In a pipeline it can be a grandchild, which only its next write ends.
				const char* const then =
					body.find('|') == body.npos ? "head -c 20000000 /dev/zero; exec sleep 60"
												: "exec head -c 40000000 /dev/zero";
				const std::string producer = "/bin/sh -c 'echo $$ > " + pid + "; " + then + "'";
				const auto started = std::chrono::steady_clock::now();
				const auto r = run_limited("zsh",
				                           "trap 'kill -0 $(<" + pid +
				                               ") 2>/dev/null && echo alive || echo gone' EXIT\nx=" +
				                               filled(body, "PRODUCES", producer) + "\n",
				                           std::string{ignored} + l.variable);
				EXPECT_NE(r.out.find("gone"), std::string::npos) << r.out;
				EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds{40});
			}
		}
	}
}

TEST(MemoryLimitShell, AScriptOnStandardInputIsRefused) {
	const auto r = lesh::testing::run_in_session(std::string{kProducer} + " | " + kLimited + "2>&1");
	EXPECT_EQ(r.status, 2);
	EXPECT_NE(r.out.find("lesh: input: too large"), std::string::npos) << r.out;
}

TEST(MemoryLimitShell, TheUtilitiesInTheShellEnd) {
	for (const char* utility : {
#if defined(__APPLE__)
			 "grep b",  // elsewhere it is the system's that runs, a process of its own
#endif
			 "tail -n 2", "head -n -1", "tail -c 30000000"}) {
		const auto r = run_limited("zsh", std::string{"set -o leshnici\n"} + kProducer + " | " +
		                                      utility + " >/dev/null\necho went-on\n");
		EXPECT_EQ(r.status, 1) << utility << "\n" << r.out;
		EXPECT_NE(r.out.find("too large"), std::string::npos) << utility << "\n" << r.out;
	}
}

// The shell holds most of what it may, and each child has room for as much again:
// a subshell, a job, a layer that forks, a script run in place and an exec'd one.
TEST(MemoryLimitShell, AChildHasALimitOfItsOwn) {
	const lesh::testing::temp_path scratch;
	const std::string script = scratch.file("child");
	const std::string value = "$(head -c 1900000 /dev/zero | tr '\\0' a)";
	std::ofstream{script} << "x=" << value << "; y=" << value << "; echo $? ${#x} ${#y}\n";
	ASSERT_EQ(lesh::testing::run_in_session("chmod +x " + script).status, 0);
	const std::string fill = "x=" + value + "; y=" + value + "\n";
	const std::string again = "v=" + value + "; w=" + value + "; echo $? ${#v} ${#w}";
	// `ulimit` is what a layer cannot carry: without it there is no child.
	for (const char* variable : {"", "LESH_SCRIPT=exec ", "LESH_SUBSHELL=fork ", "LESH_SPAWN=fork "}) {
		for (const std::string& child :
		     {"( ulimit -c 0; " + again + " ); :", "{ " + again + "; } & wait", "{ " + again + "; } | cat",
		      "echo $(ulimit -c 0; " + again + ")", script}) {
			SCOPED_TRACE(std::string{variable} + child);
			const auto r = run_limited("zsh", fill + child + "\n", variable);
			EXPECT_EQ(r.out, "0 1900000 1900000\n");
			EXPECT_EQ(r.status, 0);
		}
	}
	// And one that is a limit.
	const auto r = run_limited("zsh", fill + "( x=$(" + kProducer + "); echo went-on ); echo $?\n");
	EXPECT_NE(r.out.find("too large"), std::string::npos) << r.out;
	EXPECT_EQ(r.out.find("went-on"), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("\n1\n"), std::string::npos) << r.out;
}

TEST(MemoryLimitShell, WhatFitsIsUntouched) {
	const auto r = run_limited("zsh", "x=$(head -c 1500000 /dev/zero | tr '\\0' a)\necho ${#x}\n");
	EXPECT_EQ(r.out, "1500000\n");
	EXPECT_EQ(r.status, 0);
}

} // namespace
