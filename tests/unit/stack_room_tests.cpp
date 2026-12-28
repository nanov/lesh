// Whatever a script nests, it ends in an error and not in a crash (#485).
//
// `StackRoom` runs the real binary on a stack of a known size: ctest raises the
// limit to 64 MB, where nothing overflows, so each case lowers it again in the
// child that execs lesh. 8176 KB is what a user has on macOS. No shape here
// forks inside its recursion, because a chain of forked sanitized shells can
// take the machine down. The prompt's side, on the execution fiber's stack, is
// in ui_pty_tests.cpp.

#include "temp_path.h"

#include "fiber/scheduler.h"
#include "fiber/stack.h"
#include "syntax/parser.h"
#include "substrate/stack_room.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

struct outcome {
	std::string out;
	int status = -1;
};

std::string times(std::string_view text, int count) {
	std::string all;
	for (int i = 0; i < count; ++i)
		all += text;
	return all;
}

std::string nested(std::string_view open, std::string_view middle, std::string_view close,
                   int count) {
	return times(open, count) + std::string{middle} + times(close, count);
}

class StackRoom : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;

	// The script, on a stack of `stack` KB. The shell leads a session of its
	// own, which is killed when it is over, and has a limit on CPU time so that
	// it ends when nobody is left to kill it.
	outcome run(const std::string& text, std::size_t stack,
	            const std::vector<std::string>& options = {}) const {
		const std::string script = scratch.file("script");
		std::ofstream{script} << text << '\n';
		std::vector<std::string> words{LESH_BINARY};
		words.insert(words.end(), options.begin(), options.end());
		words.push_back(script);
		std::vector<char*> argv;
		for (std::string& word : words)
			argv.push_back(word.data());
		argv.push_back(nullptr);

		outcome result;
		int ends[2];
		if (::pipe(ends) != 0)
			return result;
		const pid_t child = ::fork();
		if (child == 0) {
			::setsid();
			const int null_fd = ::open("/dev/null", O_RDONLY);
			::dup2(null_fd, STDIN_FILENO);
			::dup2(ends[1], STDOUT_FILENO);
			::dup2(ends[1], STDERR_FILENO);
			::close(ends[0]);
			::close(ends[1]);
			::setenv("HOME", scratch.dir().c_str(), 1);
			struct rlimit limit{};
			::getrlimit(RLIMIT_STACK, &limit);
			limit.rlim_cur = stack * 1024;
			const struct rlimit cpu{600, 600};
			if (::setrlimit(RLIMIT_STACK, &limit) != 0 || ::setrlimit(RLIMIT_CPU, &cpu) != 0)
				::_exit(121);
			::execv(LESH_BINARY, argv.data());
			::_exit(122);
		}
		::close(ends[1]);
		char chunk[4096];
		for (;;) {
			const ssize_t got = ::read(ends[0], chunk, sizeof chunk);
			if (got < 0 && errno == EINTR)
				continue;
			if (got <= 0)
				break;
			result.out.append(chunk, static_cast<std::size_t>(got));
		}
		::close(ends[0]);
		int raw = 0;
		while (::waitpid(child, &raw, 0) < 0 && errno == EINTR) {
		}
		if (child > 0)
			::kill(-child, SIGKILL);
		result.status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
		return result;
	}

	std::string file(const std::string& name, const std::string& text) const {
		const std::string path = scratch.file(name);
		std::ofstream{path} << text << '\n';
		return path;
	}
};

// Any of the messages a limit has. Which one comes first depends on the build
// and on the stack, and that is the point: one of them always does.
bool says_so(std::string_view out) {
	for (const std::string_view message :
	     {"nested too deeply", "maximum nested function level reached",
	      "recursion limit exceeded", "too many levels"})
		if (out.find(message) != std::string_view::npos)
			return true;
	return false;
}

struct shape {
	const char* name;
	std::string text;
	std::vector<std::string> options{};
};

const std::string kLoops = "for i in 1; do { case x in x) while :; do @; break; done;; esac; }; done";

std::string in_loops(std::string_view body) {
	std::string text = kLoops;
	text.replace(text.find('@'), 1, body);
	return text;
}

// Shapes that never end by themselves.
std::vector<shape> endless(const std::string& dot, const std::string& dot_to_f) {
	return {
		{"function", "f() { f; }; f"},
		{"function without a list", "f() f; f"},
		{"eval", "e='eval \"$e\"'; eval \"$e\"; echo after $?; exit 1"},
		{"function and eval", "f() { eval f; }; f"},
		{"function in loops", "f() { " + in_loops("f") + "; }; f"},
		{"eval in loops", "e='" + in_loops("eval \"$e\"") + "'; eval \"$e\"; exit 1"},
		{"dot script", ". " + dot + "; exit 1"},
		{"function and eval in loops", "f() { " + in_loops("eval f") + "; }; f"},
		{"function and eval, both in loops",
		 "e='" + in_loops("f") + "'; f() { " + in_loops("eval \"$e\"") + "; }; f"},
		{"function and dot script, both in loops",
		 "f() { " + in_loops(". " + dot_to_f) + "; }; f"},
		{"function in ninety groups", "f() { " + nested("{ ", "f; ", "} ", 90) + "}; f"},
		{"function in nine hundred groups", "f() { " + nested("{ ", "f; ", "} ", 900) + "}; f"},
		{"eval of nine hundred groups",
		 "f() { eval '" + nested("{ ", "f; ", "} ", 900) + "'; }; f"},
		{"short loops", "FUNCNEST=-1; f() { " + times("for i (1) ", 300) + "f; }; f"},
		{"negations", "FUNCNEST=-1; f() { " + times("! ", 301) + "f; }; f"},
		{"conditions", "f() { if f; then :; elif f; then :; fi; }; f"},
		{"always", "f() { { f } always { : } }; f"},
		{"and-or", "f() { : && { f || :; }; }; f"},
		{"redirected", "f() { { x=1 f; } 2>&1; }; f"},
		{"exit trap", "f() { eval f; }; trap f EXIT; exit 1"},
		{"function's exit trap", "FUNCNEST=-1; f() { trap 'f' EXIT; }; f; exit 1"},
		{"substitution", "f() { eval f; }; x=$(f); echo after $?; f"},
		{"arithmetic", "f() { return $((g(1))); }; functions -M g 1 1 f; : $((g(1))); exit 1"},
		{"expansions", "f() { : " + nested("${x-", "a", "}", 100) + "; eval f; }; f"},
		{"no limit on functions", "FUNCNEST=-1; f() { f; }; f"},
		{"a condition at the end of the stack",
		 "FUNCNEST=-1; f() { [[ " + nested("( ", "a", " )", 900) + " ]]; f; }; f"},
		{"arithmetic at the end of the stack",
		 "FUNCNEST=-1; x='" + nested("(", "1", ")", 900) + "'; f() { : $((x)); f; }; f"},
		{"a listing at the end of the stack",
		 "g() { " + nested("{ ", "true; ", "} ", 300) +
		     "}; FUNCNEST=-1; f() { functions g >/dev/null; f; }; f"},
		{"a pattern at the end of the stack",
		 "setopt extendedglob; FUNCNEST=-1; p='" + nested("(", "a", "|b)", 60) +
		     "'; f() { [[ a == ${~p} ]]; f; }; f"},
		{"formats at the end of the stack",
		 "FUNCNEST=-1; f() { printf -v s '%s %.3f' $PWD 1.5; [[ $s =~ '(b|/)+' ]]; f; }; f"},
		{"bash's eval", "f() { eval f; }; f", {"--emulate", "bash"}},
		{"bash's eval in loops", "f() { " + in_loops("eval f") + "; }; f", {"--emulate", "bash"}},
		{"sh's eval in loops", "f() { " + in_loops("eval f") + "; }; f", {"--emulate", "sh"}},
	};
}

} // namespace

TEST_F(StackRoom, EveryMixOfNestingEndsInAnErrorOnAUsersStackAndOnSmallOnes) {
	const std::string dot = scratch.file("dot");
	file("dot", ". " + dot);
	const std::string dot_to_f = file("dot_to_f", in_loops("f"));
	for (const std::size_t stack : {8176u, 2048u, 1024u})
		for (const shape& one : endless(dot, dot_to_f)) {
			// THE SHELL IS ALIVE: the EXIT trap runs, and sees the status. The
			// shapes with a trap of their own keep it. The status is 1, or the 2
			// that a failed expansion has inside a function.
			const bool traps = one.text.find("EXIT") != std::string::npos;
			const outcome r =
				run((traps ? "" : "trap 'echo left with $?' EXIT\n") + one.text + "\necho not here",
			        stack, one.options);
			SCOPED_TRACE(std::string{one.name} + " on " + std::to_string(stack) + " KB: " +
			             r.out.substr(0, 400));
			EXPECT_TRUE(r.status == 1 || r.status == 2) << r.status;
			EXPECT_TRUE(says_so(r.out));
			EXPECT_EQ(r.out.find("not here"), std::string::npos);
			if (!traps)
				EXPECT_NE(r.out.find("left with " + std::to_string(r.status)), std::string::npos);
		}
}

TEST_F(StackRoom, TheCountedLimitsComeFirstOnAUsersStack) {
	// What a script can see of the limits does not change with the check: the
	// plain shapes reach zsh's numbers, in the sanitized build as well.
	const outcome functions = run("f() { n=$((n + 1)); f; }; trap 'echo at $n' EXIT; f", 8176);
	EXPECT_NE(functions.out.find("maximum nested function level reached"), std::string::npos)
		<< functions.out;
	EXPECT_NE(functions.out.find("at 500\n"), std::string::npos) << functions.out;
	const outcome evals =
		run("n=0; e='n=$((n + 1)); eval \"$e\"'; eval \"$e\"; echo at $n with $?", 8176);
	EXPECT_NE(evals.out.find("recursion limit exceeded"), std::string::npos) << evals.out;
	EXPECT_NE(evals.out.find("at 500 with 1\n"), std::string::npos) << evals.out;
	const std::string dot = scratch.file("dot");
	file("dot", "n=$((n + 1)); . " + dot);
	const outcome dots = run("n=0; . " + dot + "; echo at $n with $?", 8176);
	EXPECT_NE(dots.out.find("at 500 with 1\n"), std::string::npos) << dots.out;
}

TEST_F(StackRoom, TheErrorEndsASubstitutionAndNotTheShellAroundIt) {
	const outcome r = run("FUNCNEST=-1; f() { eval f; }\nx=$(f 2>&1); echo \"got $? [${x##*: }]\"\n"
	                      "FUNCNEST=9; g() { h=$1; }; g fine; echo $h",
	                      8176);
	EXPECT_EQ(r.status, 0);
	EXPECT_NE(r.out.find("got 1 ["), std::string::npos) << r.out;
	EXPECT_NE(r.out.find("fine\n"), std::string::npos) << r.out;
}

TEST_F(StackRoom, OneDiagnosticAndNoRetriesOnTheWayOut) {
	// Two calls a level would come back to the end of the stack from every one.
	// The stack is too small for the 500 levels of `eval` in both builds.
	const outcome r = run("FUNCNEST=-1; f() { eval f; eval f; f; }; f", 768);
	EXPECT_EQ(r.status, 1);
	const std::size_t first = r.out.find("nested too deeply: no stack left");
	ASSERT_NE(first, std::string::npos) << r.out;
	EXPECT_EQ(r.out.find("nested too deeply", first + 1), std::string::npos) << r.out;
}

TEST_F(StackRoom, AnExpansionThatFindsTheEndEndsMoreThanAnEval) {
	// The level the stack ends at differs with the frames above, so sizes are
	// tried until every check has been the one to find it.
	for (std::size_t stack = 768; stack < 784; ++stack) {
		const outcome r = run("FUNCNEST=-1; f() { eval 'f ${1-$((1))}'; eval ': $((2)); f $((3))'; }; f",
		                      stack);
		EXPECT_EQ(r.status, 1) << r.out;
		EXPECT_TRUE(says_so(r.out)) << r.out;
		EXPECT_LT(r.out.size(), 600u) << "one error: " << r.out.substr(0, 1000);
	}
}

TEST_F(StackRoom, ARaisedLimitGivesTheShellMoreRoom) {
	// `ulimit -s` moves the end of the running shell's own stack, up on every
	// platform. Down is for the programs it starts: the shell goes on.
	const std::string count = "FUNCNEST=-1; f() { n=$((n + 1)); f; }; trap 'echo at $n' EXIT; ";
	const auto depth = [&](const std::string& before) {
		const outcome r = run(count + before + "f", 1024);
		EXPECT_EQ(r.status, 1) << r.out;
		const std::size_t at = r.out.find("at ");
		return at == std::string::npos ? 0 : std::atoi(r.out.c_str() + at + 3);
	};
	const int usual = depth("");
	EXPECT_GT(usual, 0);
	EXPECT_GT(depth("ulimit -S -s 4096; "), 3 * usual);
#if defined(__APPLE__)
	// One level either way: the kernel puts random hex strings of its own above
	// the stack, a leading zero makes one shorter, and where a level ends just
	// there the same script gets one more or one less.
	EXPECT_NEAR(depth("ulimit -S -s 512; "), usual, 1);
#endif
}

TEST_F(StackRoom, ATextThatNestsInItselfIsDrawnOrRefusedToTheEndOfTheStack) {
	// No count bounds these: the depth is the text's.
	const outcome drawn =
		run("p='" + times("%(?.", 100000) + "'; print -rP -- $p >/dev/null; echo alive", 8176);
	EXPECT_EQ(drawn.out, "alive\n");
	const outcome format = run("zmodload zsh/zutil; x='" + times("%(a.", 100000) +
	                               "'; zformat -f y $x a:0; echo alive",
	                           8176);
	EXPECT_NE(format.out.find("format nested too deeply"), std::string::npos) << format.out;
	EXPECT_NE(format.out.find("alive\n"), std::string::npos) << format.out;
	// A list is long and not deep, printed too.
	const outcome list = run("f() { true" + times(" && true", 100000) +
	                             "; }; functions f >/dev/null; echo alive",
	                         1024);
	EXPECT_EQ(list.out, "alive\n");
}

TEST(StackRoomFiber, AFiberHasItsOwnEndAndTheHostGetsItsBack) {
	char* const host = lesh::stack_room::g_floor;
	ASSERT_NE(host, nullptr) << "test_main says where the main stack ends";
	struct seen {
		char* floor = nullptr;
		bool deep_parse_ran_out = false;
	} got;
	lesh::fiber::scheduler sched;
	lesh::fiber::fiber& f = sched.spawn(
		[](lesh::fiber::scheduler&, void* to) {
			seen& out = *static_cast<seen*>(to);
			out.floor = lesh::stack_room::g_floor;
			// An execution parse of a legal text on a stack too small for it.
			const std::string text = nested("{ ", "true; ", "} ", 900);
			lesh::tl::buffer_pool pool{1 << 16};
			const lesh::syntax::tree t = lesh::syntax::parse(pool, text);
			out.deep_parse_ran_out = t.has_errors() && t.out_of_stack() && t.too_deep();
		},
		&got, "stack-room", 0, 2 * lesh::stack_room::kReserve);
	const lesh::fiber::stack_extents where = f.stack();
	(void)sched.tick();
	EXPECT_TRUE(f.finished());
	EXPECT_EQ(got.floor, reinterpret_cast<const char*>(where.stack_base) +
	                         lesh::stack_room::kReserve);
	EXPECT_TRUE(got.deep_parse_ran_out);
	EXPECT_EQ(lesh::stack_room::g_floor, host);
}
