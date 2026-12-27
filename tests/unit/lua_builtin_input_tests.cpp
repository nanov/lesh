#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "leshtl_print.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>

// #388: a Lua builtin's standard input, over real files, pipes and here-strings.
// The terminal's part is lua_input_pty_tests.cpp's.

namespace {

class LuaBuiltinInput : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};

	void SetUp() override {
		lua.set_reporting(false);
		ASSERT_TRUE(lua.run_string(R"lua(
			lesh.builtin('line', function(argv)
			  for _ = 1, tonumber(argv[2] or 1) do
			    local l = io.read()
			    if not l then return 1 end
			    print('<' .. l .. '>')
			  end
			end)
			lesh.builtin('all', function() io.write('[', io.read('*a'), ']\n') end)
			lesh.builtin('each', function() for l in io.lines() do print('(' .. l .. ')') end end)
			lesh.builtin('first', function() for l in io.lines() do print(l) return 0 end return 1 end)
			lesh.builtin('count', function()
			  local n, bytes = 0, 0
			  for l in io.lines() do n = n + 1; bytes = bytes + #l + 1 end
			  print(n, bytes)
			end)
			lesh.builtin('why', function()
			  local v, m, code = io.read()
			  print(tostring(v), tostring(m), tostring(code), select(2, pcall(function()
			    for l in io.lines() do end
			  end)))
			end)
			lesh.builtin('nested', function(argv)
			  print('outer ' .. tostring(io.read()))
			  lesh.cmd(argv[2])
			  print('outer ' .. tostring(io.read()))
			end)
		)lua", "t")) << lua.last_error();
		(void)executor.run_input("set -o leshnici");
		std::ofstream{dir.file("three")} << "a\nb\nc\n";
		(void)executor.run_input("F='" + dir.file("three") + "'");
	}

	// What `line` writes to fds 1 and 2.
	std::string out(std::string_view line) {
		(void)executor.run_input("{ " + std::string{line} + "\n} > '" + dir.file("out") + "' 2>&1");
		std::ifstream in{dir.file("out")};
		std::ostringstream all;
		all << in.rdbuf();
		return all.str();
	}
};

TEST_F(LuaBuiltinInput, ReadsAFileAPipeAHereStringAndAHereDocument) {
	EXPECT_EQ(out("each < $F"), "(a)\n(b)\n(c)\n");
	EXPECT_EQ(out("cat $F | each"), "(a)\n(b)\n(c)\n");
	EXPECT_EQ(out("cat $F | each | cat"), "(a)\n(b)\n(c)\n");
	EXPECT_EQ(out("each <<< 'x y'"), "(x y)\n");
	EXPECT_EQ(out("each <<E\n1\n2\nE"), "(1)\n(2)\n");
	EXPECT_EQ(out("echo $(all < $F) $(cat $F | all)"), "[a b c ] [a b c ]\n");
	EXPECT_EQ(out("each < /dev/null; echo $?"), "0\n");
}

TEST_F(LuaBuiltinInput, LeavesTheNextCommandWhatItDidNotRead) {
	for (const std::string reader : {"line", "first >/dev/null"}) {
		EXPECT_TRUE(out("{ " + reader + "; cat; } < $F").ends_with("b\nc\n")) << reader;
		EXPECT_TRUE(out("cat $F | { " + reader + "; cat; }").ends_with("b\nc\n")) << reader;
		EXPECT_TRUE(out("cat $F | { " + reader + "; cat; } | cat").ends_with("b\nc\n")) << reader;
		EXPECT_TRUE(out("f() { " + reader + "; cat; }; cat $F | f").ends_with("b\nc\n")) << reader;
		EXPECT_TRUE(out("{ " + reader + "; read v; echo $v; } < $F").ends_with("b\n")) << reader;
	}
	EXPECT_EQ(out("cat $F | { line; line; cat; }"), "<a>\n<b>\nc\n");
	EXPECT_EQ(out("exec 3< $F; line <&3; cat <&3; exec 3<&-"), "<a>\nb\nc\n");
	// A stage that reads another pipe than its own, which is not its alone.
	EXPECT_EQ(out("setopt nomultios; mkfifo $F.p; cat $F > $F.p & exec 3< $F.p; "
	              "cat $F | first <&3; cat <&3; exec 3<&-; wait; setopt multios"),
	          "a\nb\nc\n");
}

TEST_F(LuaBuiltinInput, NestedCallsShareWhatWasNotRead) {
	EXPECT_EQ(out("nested line < $F"), "outer a\n<b>\nouter c\n");
	EXPECT_EQ(out("cat $F | nested line"), "outer a\n<b>\nouter c\n");
	EXPECT_EQ(out("cat $F | nested 'line <<< in'"), "outer a\n<in>\nouter b\n");
	EXPECT_EQ(out("nested 'echo x | all' < $F"), "outer a\n[x\n]\nouter b\n");
	EXPECT_EQ(out("nested 'cat' < $F"), "outer a\nb\nc\nouter nil\n");
	ASSERT_TRUE(lua.run_string("lesh.builtin('program', function()\n"
	                           "  print(io.read(), lesh.run({ '/bin/sh', '-c', 'read x; echo $x' }, { tty = true }).stdout, io.read())\n"
	                           "end)", "t"));
	EXPECT_EQ(out("program < $F"), "a\tb\n\tc\n");
	EXPECT_EQ(out("cat $F | nested 'cat | cat'"), "outer a\nb\nc\nouter nil\n");
}

TEST_F(LuaBuiltinInput, TheFormats) {
	ASSERT_TRUE(lua.run_string(R"lua(
		lesh.builtin('formats', function()
		  assert(io.read(0) == '')
		  local n, m, h, rest = io.read('*n', 'n', '*n', '*l')
		  assert(n == 12 and m == -0.5e2 and h == 0x1f and rest == ' tail', tostring(rest))
		  local l, two, none, after = io.read('L', 2, 0, 'l')
		  assert(l == 'keep\n' and two == 'by' and none == '' and after == 'tes')
		  local bad, never = io.read('*n', '*l')
		  assert(bad == nil and never == nil)
		  assert(io.stdin:read() == 'word')
		  assert(io.type(io.stdin) == 'file' and tostring(io.stdin) == 'file (stdin)')
		  local ok, why = io.stdin:close()
		  assert(ok == nil and why == 'cannot close standard file')
		  assert(select(2, io.stdin:write('x')) == 'Bad file descriptor')
		  assert(io.stdin.nothing == nil and not pcall(io.read, 'q') and not pcall(io.lines, nil, 'n'))
		  local s = io.read('*a')
		  assert(s == 'nul\0byte\nlast', #s)
		  assert(io.read('*a') == '' and io.read(0) == nil and io.read(1) == nil)
		  assert(io.read() == nil and io.read('*n') == nil)
		  print('ok')
		end)
	)lua", "t")) << lua.last_error();
	std::ofstream{dir.file("f"), std::ios::binary}
		<< " 12\n -.5e2 0x1f tail\nkeep\nbytes\nword\n" << std::string_view{"nul\0byte\nlast", 13};
	(void)executor.run_input("G='" + dir.file("f") + "'");
	EXPECT_EQ(out("formats < $G"), "ok\n");
	EXPECT_EQ(out("cat $G | formats"), "ok\n");
	EXPECT_EQ(out("cat $G | { formats; }"), "ok\n");
}

// Lines longer than a block, and many of them.
TEST_F(LuaBuiltinInput, LongLinesAndLargeInputs) {
	{
		std::ofstream big{dir.file("big")};
		big << std::string(200000, 'x') << '\n';
		for (int i = 0; i < 20000; ++i)
			big << i << '\n';
		big << std::string(65536, 'y');
	}
	(void)executor.run_input("B='" + dir.file("big") + "'");
	const std::string expected = out("wc -c < $B");
	for (const char* line : {"count < $B", "cat $B | count", "cat $B | { count; }"})
		EXPECT_EQ(out(line), "20002\t374428\n") << line << expected;
	EXPECT_EQ(out("cat $B | all | wc -c | tr -d ' '"), "374430\n");
	EXPECT_EQ(out("{ line >/dev/null; line 2; } < $B"), "<0>\n<1>\n");
}

TEST_F(LuaBuiltinInput, AClosedOrUnreadableDescriptorIsAnErrorValue) {
	EXPECT_EQ(out("why <&-"), "nil\tBad file descriptor\t9\tt:20: Bad file descriptor\n");
	EXPECT_EQ(out("why < /"), "nil\tIs a directory\t21\tt:20: Is a directory\n");
	EXPECT_EQ(out("echo a | why <&-"), "nil\tBad file descriptor\t9\tt:20: Bad file descriptor\n");
}

TEST_F(LuaBuiltinInput, ANonblockingPipeIsWaitedFor) {
	int ends[2];
	ASSERT_EQ(::pipe(ends), 0);
	(void)::fcntl(ends[0], F_SETFL, O_NONBLOCK);
	const std::string in = std::to_string(ends[0]), to = std::to_string(ends[1]);
	EXPECT_EQ(out("( sleep 0.2; echo late >&" + to + " ) & line <&" + in + "; wait"), "<late>\n");
	::close(ends[0]);
	::close(ends[1]);
}

TEST_F(LuaBuiltinInput, TheProducerOfAReaderThatLeavesEnds) {
	EXPECT_EQ(out("i=0; while (( i < 40000 )); do echo $((i++)); done | first; echo done"),
	          "0\ndone\n");
	EXPECT_EQ(out("seq 1 200000 | line | cat; echo done"), "<1>\ndone\n");
}

TEST_F(LuaBuiltinInput, InTheBackgroundItReadsNothing) {
	EXPECT_EQ(out("all & wait"), "[]\n");
	EXPECT_EQ(out("all < $F & wait"), "[a\nb\nc\n]\n");
}

TEST_F(LuaBuiltinInput, ATrapRunsAtOnceAndTheReadGoesOn) {
	EXPECT_EQ(out("trap 'echo trap' USR1; { sleep 0.2; kill -USR1 $$; sleep 0.2; echo late; } | line; trap - USR1"),
	          "trap\n<late>\n");
}

// What ends the shell's `read` ends the builtin, with `read`'s status.
TEST_F(LuaBuiltinInput, ATrapThatEndsTheWaitEndsTheBuiltin) {
	const auto returned = [&](const std::string& reader) {
		return out("f() { trap 'return 4' USR1; { sleep 0.2; kill -USR1 $$; sleep 0.2; } | " + reader +
		           "; echo no; }; f; echo $?; trap - USR1");
	};
	EXPECT_EQ(returned("line"), returned("read v"));
	EXPECT_EQ(returned("line").find("no"), std::string::npos);
	(void)executor.run_input("emulate sh; set -o leshnici; mkfifo '" + dir.file("p") + "'");
	EXPECT_EQ(out("trap 'echo trap' USR1; { sleep 0.2; kill -USR1 $$; sleep 0.2; echo late; } > '" +
	              dir.file("p") + "' & line < '" + dir.file("p") + "'; echo $?; trap - USR1; wait"),
	          "trap\n1\n");
}

// The same answers in every preset, with the last stage in the shell, in a layer
// of it or in a child.
TEST_F(LuaBuiltinInput, InEveryPresetAndLane) {
	for (const bool layered : {true, false})
		for (const std::string preset : {"sh", "bash", "zsh"}) {
			(void)executor.run_input("emulate " + preset + "; set -o leshnici");
			shell.set_subshells_in_layer(layered);
			SCOPED_TRACE(preset + (layered ? " layered" : " forked"));
			EXPECT_EQ(out("cat $F | each"), "(a)\n(b)\n(c)\n");
			EXPECT_EQ(out("cat $F | { first; cat; }"), "a\nb\nc\n");
			EXPECT_EQ(out("( first; cat ) < $F"), "a\nb\nc\n");
			EXPECT_EQ(out("echo $(cat $F | { first; cat; }) $(cat $F | first)"), "a b c a\n");
			EXPECT_EQ(out("cat $F | nested line"), "outer a\n<b>\nouter c\n");
			EXPECT_EQ(out("all & wait"), "[]\n");
			EXPECT_EQ(out("line <&-; echo $?"), "1\n");
		}
	shell.set_subshells_in_layer(true);
}

// WHICH CALL IS RUNNING decides, not where a function was made or which
// coroutine it runs in.
TEST_F(LuaBuiltinInput, OutsideABuiltinItRaisesAsItDid) {
	const std::string words =
		"reading stdin is not available in lesh: it is the terminal the editor owns";
	for (const char* code : {"io.read()", "io.read('*a')", "io.lines()", "io.stdin:read()", "io.stdin:lines()",
	                         "io.stdin:close()", "io.stdin:anything()", "io.stdin.x()", "io.stdin()"}) {
		EXPECT_FALSE(lua.run_string(code, "t")) << code;
		EXPECT_EQ(lua.last_error(), "t:1: " + words) << code;
	}
	ASSERT_TRUE(lua.run_string(R"lua(
		early_read, early_method = io.read, io.stdin.read
		lesh.builtin('kept', function()
		  print(early_read(), early_method(io.stdin), coroutine.wrap(function() return io.read() end)())
		  iterator, late_read = io.lines(), function() return io.read() end
		end)
		lesh.builtin('reloads', function()
		  assert(lesh.reload())
		  print(CONFIG, io.read())
		end)
	)lua", "t")) << lua.last_error();
	EXPECT_EQ(out("kept < $F"), "a\tb\tc\n");
	for (const char* code : {"iterator()", "late_read()", "early_read()", "early_method(io.stdin)"}) {
		EXPECT_FALSE(lua.run_string(code, "t")) << code;
		EXPECT_NE(lua.last_error().find(words), std::string::npos) << code << lua.last_error();
	}
	// A config load inside the call is a config load.
	std::filesystem::create_directories(dir.file("config/lesh"));
	std::ofstream{dir.file("config/lesh/init.lua")} << "CONFIG = select(2, pcall(io.read))\n";
	EXPECT_EQ(out("reloads < $F"), words + "\ta\n");
}

// A LAZY COMMAND in a pipeline: the forked child loads its module each time.
TEST_F(LuaBuiltinInput, ALazyCommandReadsOnItsFirstCall) {
	std::filesystem::create_directories(dir.file("config/lesh/lua"));
	std::ofstream{dir.file("config/lesh/lua/late.lua")}
		<< "lesh.builtin('late', function() for l in io.lines() do print('late ' .. l) end end)\n";
	std::ofstream{dir.file("config/lesh/init.lua")}
		<< "lesh.lazy{ module = 'late', commands = { 'late' } }\n";
	ASSERT_TRUE(lua.run_init());
	EXPECT_EQ(lua.last_error(), "");
	EXPECT_EQ(out("cat $F | late | cat"), "late a\nlate b\nlate c\n");
	EXPECT_EQ(out("cat $F | late"), "late a\nlate b\nlate c\n");
	EXPECT_EQ(out("cat $F | late"), "late a\nlate b\nlate c\n");
}

} // namespace
