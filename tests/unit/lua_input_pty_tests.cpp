#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#include <utmp.h>
#endif

// #388: a Lua builtin that reads the terminal, and #423: Ctrl-C in Lua that never
// ends, in the real binary on a pty and in both execution modes. A small harness of its own: ui_pty_tests.cpp has the
// large one.

namespace {

class shell_on_a_pty {
public:
	shell_on_a_pty(const std::string& home, const char* execution) {
		struct winsize size{.ws_row = 24, .ws_col = 300, .ws_xpixel = 0, .ws_ypixel = 0};
		int slave = -1;
		if (::openpty(&_master, &slave, nullptr, nullptr, &size) != 0)
			return;
		(void)::fcntl(_master, F_SETFD, FD_CLOEXEC);
		_child = ::fork();
		if (_child == 0) {
			if (::login_tty(slave) != 0)
				::_exit(120);
			(void)::setenv("HOME", home.c_str(), 1);
			(void)::setenv("TERM", "xterm-256color", 1);
			for (const char* name : {"ENV", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "PWD",
			                         "LESH_EXECUTION", "LESH_TYPEAHEAD", "LESH_SPAWN", "REX_SERVER"})
				(void)::unsetenv(name);
			if (execution != nullptr)
				(void)::setenv("LESH_EXECUTION", execution, 1);
			// A loop that nothing stops ends here.
			const struct rlimit five_seconds {5, 5};
			(void)::setrlimit(RLIMIT_CPU, &five_seconds);
			for (const int signo : {SIGINT, SIGPIPE, SIGTSTP})
				(void)::signal(signo, SIG_DFL);
			::execl(LESH_BINARY, "lesh", static_cast<char*>(nullptr));
			::_exit(121);
		}
		lesh::testing::session_watcher::note(_child, true);
		::close(slave);
		(void)::fcntl(_master, F_SETFL, O_NONBLOCK);
	}
	~shell_on_a_pty() {
		if (_child > 0)
			for (const pid_t pid : lesh::testing::session_members(_child))
				(void)::kill(pid, SIGKILL);
		// Before the wait: a child that exits waits for its output to be read.
		if (_master >= 0)
			::close(_master);
		if (_child > 0) {
			(void)::waitpid(_child, nullptr, 0);
			lesh::testing::session_watcher::note(_child, false);
		}
	}
	shell_on_a_pty(const shell_on_a_pty&) = delete;
	shell_on_a_pty& operator=(const shell_on_a_pty&) = delete;

	void type(std::string_view keys) const { ASSERT_EQ(::write(_master, keys.data(), keys.size()), ssize_t(keys.size())); }

	template <typename Done>
	[[nodiscard]] bool until(Done done, std::chrono::milliseconds patience = std::chrono::seconds{20}) {
		const auto limit = std::chrono::steady_clock::now() + patience;
		for (;;) {
			char block[4096];
			for (ssize_t n; (n = ::read(_master, block, sizeof block)) > 0;)
				_seen.append(block, static_cast<std::size_t>(n));
			if (done())
				return true;
			if (std::chrono::steady_clock::now() > limit)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
	}
	// `text`, behind what was waited for before.
	[[nodiscard]] bool sees(std::string_view text) {
		return until([&] {
			const std::size_t at = _seen.find(text, _from);
			if (at != std::string::npos)
				_from = at + text.size();
			return at != std::string::npos;
		});
	}
	// The editor has the terminal in raw mode, a command in the line mode.
	[[nodiscard]] bool editing(bool raw = true, std::chrono::milliseconds patience = std::chrono::seconds{20}) {
		return until([&] {
			struct termios now {};
			return ::tcgetattr(_master, &now) == 0 && ((now.c_lflag & ICANON) == 0) == raw;
		}, patience);
	}
	// Ctrl-C, and again each second the prompt has not come back, `presses` times
	// at most. A press that comes late finds an empty line at the prompt.
	void interrupt(int presses) {
		do
			type("\x03");
		while (--presses > 0 && !editing(true, std::chrono::seconds{1}));
	}
	// Runs `line` at a prompt, and waits for `text`, which the line must not hold.
	[[nodiscard]] bool run(std::string_view line, std::string_view text) {
		if (!editing())
			return false;
		type(std::string{line} + "\r");
		return sees(text);
	}
	[[nodiscard]] const std::string& seen() const { return _seen; }

private:
	int _master = -1;
	pid_t _child = -1;
	std::string _seen;
	std::size_t _from = 0;
};

constexpr const char* kModes[] = {nullptr, "inline"};

struct lua_home {
	lua_home() {
		std::ofstream{dir.file(".leshrc")} << "PS1='lesh-test>'\n";
		std::filesystem::create_directories(dir.file(".config/lesh"));
		std::ofstream{dir.file(".config/lesh/init.lua")} << R"lua(
			lesh.builtin('ask', function()
			  io.write('na', 'me? ')
			  print('hel' .. 'lo ' .. tostring(io.read()))
			  return 7
			end)
			lesh.builtin('sum', function()
			  io.write('num', 'bers? ')
			  local all = 0
			  for l in io.lines() do all = all + tonumber(l) end
			  print('sum' .. '=' .. all)
			end)
			lesh.builtin('stubborn', function()
			  io.write('stub', 'born ')
			  local ok, why = pcall(io.read)
			  print('cau' .. 'ght', ok, why)
			  io.read()
			  print('not' .. ' here')
			end)
			lesh.builtin('nested', function()
			  print('one' .. '=' .. io.read())
			  lesh.cmd('read v; echo tw""o=$v')
			  print('three' .. '=' .. io.read())
			end)
			lesh.builtin('drain', function()
			  io.write('dra', 'in ')
			  for l in io.lines() do print('got' .. ' ' .. l) end
			  return 3
			end)
		)lua";
	}
	lesh::testing::temp_path dir;
};

TEST(LuaInputPty, ReadsTheTerminalAndCtrlDEndsIt) {
	const lua_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		ASSERT_TRUE(shell.run("ask; echo st$?", "name? ")) << shell.seen();
		shell.type("Ada\r");
		ASSERT_TRUE(shell.sees("hello Ada")) << shell.seen();
		ASSERT_TRUE(shell.sees("st7")) << shell.seen();
		ASSERT_TRUE(shell.run("ask; echo en$((1+1))", "name? ")) << shell.seen();
		shell.type("\x04");
		ASSERT_TRUE(shell.sees("hello nil")) << shell.seen();
		ASSERT_TRUE(shell.sees("en2")) << shell.seen();
		ASSERT_TRUE(shell.run("sum", "numbers? ")) << shell.seen();
		shell.type("20\r22\r\x04");
		ASSERT_TRUE(shell.sees("sum=42")) << shell.seen();
		ASSERT_TRUE(shell.run("nested", "\x1b[?2004l")) << shell.seen();
		ASSERT_TRUE(shell.editing(false)) << shell.seen();
		shell.type("1\r2\r3\r");
		ASSERT_TRUE(shell.sees("one=1")) << shell.seen();
		ASSERT_TRUE(shell.sees("two=2")) << shell.seen();
		ASSERT_TRUE(shell.sees("three=3")) << shell.seen();
	}
}

TEST(LuaInputPty, CtrlCEndsTheReadAndTheBuiltinAndNotTheShell) {
	const lua_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		for (const std::string line : {"ask", "x=$(ask >&2)", "(ask)"}) {
			SCOPED_TRACE(line);
			const std::string tag = "after" + std::to_string(line.size()) + "=";
			ASSERT_TRUE(shell.run(line + "; echo not''-reached", "name? ")) << shell.seen();
			shell.type("half\x03");
			ASSERT_TRUE(shell.run("echo aft''er" + std::to_string(line.size()) + "=$?", tag + "130")) << shell.seen();
		}
		// A `pcall` hears of it, and no later read waits for the terminal.
		ASSERT_TRUE(shell.run("stubborn; echo not''-reached", "stubborn ")) << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.sees("caught")) << shell.seen();
		ASSERT_TRUE(shell.run("echo aft''er=$?", "after=130")) << shell.seen();
		EXPECT_NE(shell.seen().find("interrupted"), std::string::npos) << shell.seen();
		EXPECT_EQ(shell.seen().find("not here"), std::string::npos) << shell.seen();
		EXPECT_EQ(shell.seen().find("not-reached"), std::string::npos) << shell.seen();
	}
}

// Behind a command that is still running, in the shell and in a stage's child.
TEST(LuaInputPty, CtrlCInAPipelineLeavesTheShell) {
	const lua_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		int n = 0;
		for (const std::string line :
		     {"{ echo o; sleep 30; } | drain", "/bin/sh -c 'echo o; exec sleep 30' | drain | cat"}) {
			SCOPED_TRACE(line);
			ASSERT_TRUE(shell.run(line, line.ends_with("cat") ? "\x1b[?2004l" : "got o")) << shell.seen();
			ASSERT_TRUE(shell.editing(false)) << shell.seen();
			std::this_thread::sleep_for(std::chrono::milliseconds{300});
			shell.type("\x03");
			const std::string tag = "after" + std::to_string(++n);
			EXPECT_TRUE(shell.run("echo aft''er" + std::to_string(n), tag)) << shell.seen();
		}
	}
}

// --- Lua that never ends (#423) -------------------------------------------------
//
// Each loop says that it runs and then spins without allocating. Where it is
// compiled, `TRACES` says so.

struct loop_home {
	loop_home() {
		std::ofstream{dir.file(".leshrc")} << "PS1='lesh-test>'\n";
		std::filesystem::create_directories(dir.file(".config/lesh/lua"));
		std::ofstream{dir.file(".config/lesh/lua/spin.lua")} << R"lua(
			return function() while true do end end
		)lua";
		std::ofstream{dir.file(".config/lesh/init.lua")} << R"lua(
			TRACES = 0
			jit.attach(function(what) if what == 'stop' then TRACES = TRACES + 1 end end, 'trace')
			local spin = require('spin')
			local function say(what) io.write(what, 'ning ') io.flush() end
			lesh.builtin('spin', function() say('spin') spin() end)
			lesh.builtin('traces', function() print('tra' .. 'ces', TRACES > 0) end)
			local off = function() say('spin') while true do end end
			jit.off(off)
			lesh.builtin('off', off)
			lesh.builtin('stubborn', function()
			  say('spin')
			  while true do pcall(function() while true do end end) end
			end)
			lesh.builtin('co', function()
			  say('spin')
			  while true do coroutine.wrap(function() pcall(spin) end)() end
			end)
			lesh.builtin('runs', function()
			  say('spin')
			  while true do pcall(lesh.run, { 'sleep', '30' }) end
			end)
			lesh.builtin('inner', function() for i = 1, 1000 do end end)
			lesh.builtin('commands', function()
			  say('spin')
			  while true do pcall(lesh.cmd, lesh.var.command) end
			end)
			lesh.builtin('hooked', function()
			  lesh.on(lesh.var.where, function()
			    if lesh.var.once == '1' then lesh.var.once = '' say('spin') spin() end
			  end)
			end)
			lesh.keymap.set('emacs', 'ctrl+g', function() say('spin') spin() end)
			lesh.reactor{ name = 'busy', events = { 'buffer_changed' },
			  run = function() local s = 0 for i = 1, 1000 do s = s + i end end }
		)lua";
	}
	lesh::testing::temp_path dir;
};

TEST(LuaLoopPty, CtrlCEndsABuiltin) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		int n = 0;
		for (const std::string line : {"spin", "off", "stubborn", "co", "runs", "command='sleep 30'; commands",
		                               "command=inner; commands", "command='sh -c :'; commands", "x=$(spin >&2)", "(spin)"}) {
			SCOPED_TRACE(line);
			ASSERT_TRUE(shell.run(line + "; echo not''-reached", "spinning ")) << shell.seen();
			ASSERT_TRUE(shell.editing(false)) << shell.seen();
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
			// ONE PRESS ENDS A LINE, but for the one that starts a command after another.
			// Each has the terminal in a group of its own, and a Ctrl-C between its
			// exit and the shell's taking the terminal back is sent to that group,
			// where only a zombie is left: nobody gets it. zsh loses about as many in
			// `while true; do sh -c :; done`, 4 in 100.
			shell.interrupt(line == "command='sh -c :'; commands" ? 5 : 1);
			const std::string tag = std::to_string(++n) + "=";
			ASSERT_TRUE(shell.run("echo aft''er" + tag + "$?", "after" + tag + "130")) << shell.seen();
		}
		EXPECT_EQ(shell.seen().find("not-reached"), std::string::npos) << shell.seen();
		EXPECT_EQ(shell.seen().find("interrupted"), std::string::npos) << shell.seen();
		ASSERT_TRUE(shell.run("traces", "traces\ttrue")) << "no loop was compiled: " << shell.seen();
	}
}

TEST(LuaLoopPty, AnIntTrapRunsWhenCtrlCEndedTheBuiltin) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		ASSERT_TRUE(shell.run("trap 'echo tr''apped' INT; spin", "spinning ")) << shell.seen();
		ASSERT_TRUE(shell.editing(false)) << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.sees("trapped")) << shell.seen();
		ASSERT_TRUE(shell.run("echo aft''er", "after")) << shell.seen();
	}
}

TEST(LuaLoopPty, CtrlCEndsAKeyBindingAndTheLineStays) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		ASSERT_TRUE(shell.run("echo re''ady", "ready")) << shell.seen();
		ASSERT_TRUE(shell.editing()) << shell.seen();
		shell.type("echo ki''\x07");
		ASSERT_TRUE(shell.sees("spinning ")) << shell.seen();
		shell.type("\x03");
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		shell.type("ng\r");
		ASSERT_TRUE(shell.sees("king")) << shell.seen();
		ASSERT_TRUE(shell.run("traces", "traces\ttrue")) << shell.seen();
	}
}

// Under the kitty protocol Ctrl-C is a key, and nobody reads keys while a binding
// runs: the shell asks for the signal back.
TEST(LuaLoopPty, UnderTheKittyProtocolTheTerminalIsAskedForTheSignal) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		ASSERT_TRUE(shell.sees("\x1b[?u")) << shell.seen();
		shell.type("\x1b[?0u\x1b[?62c");
		ASSERT_TRUE(shell.run("echo re''ady", "ready")) << shell.seen();
		ASSERT_TRUE(shell.editing()) << shell.seen();
		ASSERT_TRUE(shell.sees("\x1b[>5u")) << shell.seen();
		shell.type("echo ki''\x1b[103;5u");
		ASSERT_TRUE(shell.sees("spinning ")) << shell.seen();
		ASSERT_TRUE(shell.sees("\x1b[<")) << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.sees("\x1b[>5u")) << "the protocol was not turned on again: " << shell.seen();
		shell.type("ng\r");
		ASSERT_TRUE(shell.sees("king")) << shell.seen();
	}
}

TEST(LuaLoopPty, CtrlCEndsAHook) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		for (const std::string where : {"preexec", "precmd", "chpwd"}) {
			SCOPED_TRACE(where);
			shell_on_a_pty shell{home.dir.dir(), mode};
			ASSERT_TRUE(shell.run("once=; where=" + where + "; hooked; echo re''ady", "ready")) << shell.seen();
			ASSERT_TRUE(shell.run("once=1", where == "precmd" ? "spinning " : "\x1b[?2004l")) << shell.seen();
			if (where != "precmd")
				ASSERT_TRUE(shell.run("cd /; echo not''-reached", "spinning ")) << shell.seen();
			shell.type("\x03");
			ASSERT_TRUE(shell.run("echo aft''er", "after")) << shell.seen();
			// The others run when the line is over.
			if (where == "preexec")
				EXPECT_EQ(shell.seen().find("not-reached"), std::string::npos) << shell.seen();
		}
	}
}

// The CPU tick of a reactor's slice survives an exec, and would kill what the
// shell becomes: it is stopped first.
TEST(LuaLoopPty, AnExecedProgramGetsNoCpuTick) {
	const loop_home home;
	for (const char* mode : kModes) {
		SCOPED_TRACE(mode == nullptr ? "fiber" : mode);
		shell_on_a_pty shell{home.dir.dir(), mode};
		ASSERT_TRUE(shell.run("exec /bin/sh -c 'i=0; while [ $i -lt 20000 ]; do i=$((i+1)); done; "
		                      "echo li\"\"ves'",
		                      "lives"))
			<< shell.seen();
	}
}

} // namespace
