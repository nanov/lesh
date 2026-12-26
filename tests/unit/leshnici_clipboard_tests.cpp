// `clipcopy`, `clippaste`, `copyfile` and `copypath` (#418).
//
// NOTHING HERE MAY REACH THE REAL CLIPBOARD. PATH is one scratch folder with
// stand-ins for the clipboard programs and links to the three tools the
// functions use, so the machine's pbcopy is not in it. And every shell runs in a
// session of its own: with no terminal, or with a pty the test reads, so OSC 52
// cannot reach the terminal the tests were started from.

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {

class LeshniciClipboard : public ::testing::Test {
protected:
	void SetUp() override {
		char name[] = "/tmp/lesh-clipboard.XXXXXX";
		ASSERT_NE(::mkdtemp(name), nullptr);
		_dir = std::filesystem::canonical(name).string();
		for (const char* folder : {"home", "bin", "w", "w/sub"})
			std::filesystem::create_directory(_dir + "/" + folder);
		// atos is the sanitizers', which say so when PATH has none.
		for (const char* tool : {"cat", "head", "base64", "atos"})
			for (const char* folder : {"/bin/", "/usr/bin/"})
				if (std::filesystem::exists(std::string{folder} + tool)) {
					std::filesystem::create_symlink(std::string{folder} + tool, _dir + "/bin/" + tool);
					break;
				}
		file("w/text", "one\ntwo");
	}
	void TearDown() override { std::filesystem::remove_all(_dir); }

	void file(const std::string& name, const std::string& text) {
		std::ofstream{_dir + "/" + name, std::ios::binary} << text;
	}
	[[nodiscard]] std::string text_of(const std::string& name) const {
		std::ifstream from{_dir + "/" + name, std::ios::binary};
		return {std::istreambuf_iterator<char>{from}, {}};
	}
	// Programs that write their name and arguments, and what they were given.
	void stand_ins(std::initializer_list<const char*> names) {
		for (const char* name : names) {
			file(std::string{"bin/"} + name,
			     "#!/bin/sh\necho \"${0##*/} $*\" >>'" + _dir + "/calls'\n"
			     "case \"$0 $*\" in\n"
			     "*paste*|*-out*|*--output*|*save-buffer*) printf 'on it\\n\\n' ;;\n"
			     "*) cat >'" + _dir + "/clipboard' ;;\nesac\n");
			::chmod((_dir + "/bin/" + name).c_str(), 0755);
		}
	}
	// What was called since the last time, and what the clipboard has.
	std::string clipboard() {
		std::string got = text_of("calls") + text_of("clipboard");
		std::filesystem::remove(_dir + "/calls");
		std::filesystem::remove(_dir + "/clipboard");
		return got;
	}

	// What `script` writes, both streams, in `w`, with the terminal's own bytes
	// in it when it has one.
	std::string run(const std::string& script, bool terminal = false) {
		file("script", script);
		int ends[2] = {-1, -1};
		std::string tty;
		if (terminal) {
			ends[0] = ::posix_openpt(O_RDWR | O_NOCTTY);
			if (ends[0] < 0 || ::grantpt(ends[0]) != 0 || ::unlockpt(ends[0]) != 0)
				return "no pty";
			tty = ::ptsname(ends[0]);
		} else if (::pipe(ends) != 0) {
			return "no pipe";
		}
		const pid_t child = ::fork();
		if (child == 0) {
			if (::setsid() < 0 || ::chdir((_dir + "/w").c_str()) != 0)
				::_exit(121);
			if (terminal) {
				ends[1] = ::open(tty.c_str(), O_RDWR);
				struct termios raw{};
				if (ends[1] < 0 || ::ioctl(ends[1], TIOCSCTTY, 0) != 0 || ::tcgetattr(ends[1], &raw) != 0)
					::_exit(122);
				::cfmakeraw(&raw);
				::tcsetattr(ends[1], TCSANOW, &raw);
			}
			const int null_fd = ::open("/dev/null", O_RDONLY);
			::dup2(null_fd, STDIN_FILENO);
			::dup2(ends[1], STDOUT_FILENO);
			::dup2(ends[1], STDERR_FILENO);
			::close(ends[0]);
			::close(ends[1]);
			const std::string home = "HOME=" + _dir + "/home";
			const std::string path = "PATH=" + _dir + "/bin";
			const std::string file = _dir + "/script";
			char* const environment[] = {const_cast<char*>(home.c_str()),
			                             const_cast<char*>(path.c_str()), nullptr};
			::execle(LESH_BINARY, "lesh", "-o", "leshnici", file.c_str(),
			         static_cast<char*>(nullptr), environment);
			::_exit(123);
		}
		if (!terminal)
			::close(ends[1]);
		std::string out;
		char block[4096];
		// A pty's master ends with an error once the shell is gone.
		for (ssize_t got; (got = ::read(ends[0], block, sizeof block)) > 0;)
			out.append(block, static_cast<std::size_t>(got));
		::close(ends[0]);
		::waitpid(child, nullptr, 0);
		return out;
	}

	std::string _dir;
};

} // namespace

TEST_F(LeshniciClipboard, EachPlatformsProgramIsAsked) {
	stand_ins({"pbcopy", "pbpaste", "wl-copy", "wl-paste", "xclip", "xsel", "tmux"});
	const struct {
		const char* where;
		const char* copy;
		const char* paste;
	} cases[] = {
		{"OSTYPE=darwin27.0", "pbcopy ", "pbpaste "},
		{"OSTYPE=darwin27.0 DISPLAY=:0", "pbcopy ", "pbpaste "},
		{"OSTYPE=linux-gnu WAYLAND_DISPLAY=w DISPLAY=:0", "wl-copy ", "wl-paste --no-newline"},
		{"OSTYPE=linux-gnu DISPLAY=:0 TMUX=t", "xclip -selection clipboard -in",
		 "xclip -selection clipboard -out"},
		{"OSTYPE=linux-gnu TMUX=t", "tmux load-buffer -w -", "tmux save-buffer -"},
		// Over ssh a Mac's own clipboard is not the user's.
		{"OSTYPE=darwin27.0 SSH_TTY=/dev/x TMUX=t", "tmux load-buffer -w -", "tmux save-buffer -"},
		{"OSTYPE=linux-gnu SSH_CONNECTION=c DISPLAY=:10", "xclip -selection clipboard -in",
		 "xclip -selection clipboard -out"},
	};
	for (const auto& one : cases) {
		const std::string where = std::string{one.where} + "\n";
		EXPECT_EQ(run(where + "clipcopy text; echo $?"), "0\n") << one.where;
		EXPECT_EQ(clipboard(), std::string{one.copy} + "\none\ntwo") << one.where;
		EXPECT_EQ(run(where + "clippaste; echo $?"), "on it\n\n0\n") << one.where;
		EXPECT_EQ(clipboard(), std::string{one.paste} + "\n") << one.where;
	}
	std::filesystem::remove(_dir + "/bin/xclip");
	EXPECT_EQ(run("OSTYPE=linux-gnu DISPLAY=:0\nclipcopy text; clippaste"), "on it\n\n");
	EXPECT_EQ(clipboard(), "xsel --clipboard --input\nxsel --clipboard --output\none\ntwo");
}

TEST_F(LeshniciClipboard, WhatIsCopiedIsCopiedByteForByte) {
	stand_ins({"pbcopy"});
	const std::string bytes{"a\0b\xff\r\n\n\n", 8};
	file("w/raw", bytes);
	file("w/-n", "dash");
	EXPECT_EQ(run("OSTYPE=darwin\nclipcopy raw"), "");
	EXPECT_EQ(clipboard(), "pbcopy \n" + bytes);
	EXPECT_EQ(run("OSTYPE=darwin\nclipcopy < raw"), "");
	EXPECT_EQ(clipboard(), "pbcopy \n" + bytes);
	EXPECT_EQ(run("OSTYPE=darwin\nprintf 'p q' | clipcopy; x=$(echo r | clipcopy); echo \"[$x]\""), "[]\n");
	EXPECT_EQ(clipboard(), "pbcopy \npbcopy \nr\n");
	EXPECT_EQ(run("OSTYPE=darwin\nclipcopy -- -n text"), "");
	EXPECT_EQ(clipboard(), "pbcopy \ndashone\ntwo");
}

// The old clipboard stays when one of the files is no good.
TEST_F(LeshniciClipboard, NothingIsCopiedWhenAFileIsMissing) {
	stand_ins({"pbcopy"});
	EXPECT_EQ(run("OSTYPE=darwin\nclipcopy text nope; echo $?; clipcopy sub; echo $?; copyfile nope; echo $?"),
	          "clipcopy: nope: cannot be read\n1\nclipcopy: sub: is a directory\n1\n"
	          "clipcopy: nope: cannot be read\n1\n");
	EXPECT_EQ(clipboard(), "");
	file("bin/pbcopy", "#!/bin/sh\ncat >/dev/null; echo broken >&2; exit 3\n");
	EXPECT_EQ(run("OSTYPE=darwin\ncopyfile text; echo $?"), "clipcopy: pbcopy failed\n3\n");
}

TEST_F(LeshniciClipboard, CopypathGivesTheWholePathAndCopyfileTheText) {
	stand_ins({"pbcopy"});
	const std::string w = _dir + "/w";
	const auto path = [&](const std::string& words, const std::string& expected) {
		EXPECT_EQ(run("OSTYPE=darwin\n" + words), "copied: " + expected + "\n") << words;
		EXPECT_EQ(clipboard(), "pbcopy \n" + expected) << words;
	};
	std::filesystem::create_symlink("text", w + "/link");
	path("copypath", w);
	path("copypath text", w + "/text");
	path("copypath ./sub/../link", w + "/link");
	path("copypath 'not there'", w + "/not there");
	path("copypath -- -x", w + "/-x");
	path("copypath /a/./b/", "/a/b");
	path("setopt ksharrays shwordsplit nounset errexit; cd sub; copypath", w + "/sub");
	file("w/-t", "dash");
	EXPECT_EQ(run("OSTYPE=darwin\ncopyfile -- -t"), "copied: what is in -t\n");
	EXPECT_EQ(clipboard(), "pbcopy \ndash");
	EXPECT_EQ(run("OSTYPE=darwin\ncopyfile text"), "copied: what is in text\n");
	EXPECT_EQ(clipboard(), "pbcopy \none\ntwo");
	EXPECT_EQ(run("copypath a b; echo $?; copyfile; echo $?; clippaste x; echo $?; copypath -h; echo $?"),
	          "usage: copypath [path]\n1\nusage: copyfile file\n1\nusage: clippaste\n1\n"
	          "usage: copypath [path]\n0\n");
}

// OSC 52: `one\ntwo` is b25lCnR3bw== in base64.
TEST_F(LeshniciClipboard, ATerminalIsAskedWhereThereIsNoProgram) {
	EXPECT_EQ(run("OSTYPE=linux-gnu\nclipcopy text; echo $?", true),
	          "\x1b]52;c;b25lCnR3bw==\x1b\\0\n");
	stand_ins({"pbcopy", "pbpaste"});
	EXPECT_EQ(run("OSTYPE=darwin SSH_TTY=/dev/x\nx=$(clipcopy text); echo \"[$x]\"", true),
	          "\x1b]52;c;b25lCnR3bw==\x1b\\[]\n");
	EXPECT_EQ(run("OSTYPE=darwin SSH_TTY=/dev/x\nclippaste; echo $?", true),
	          "clippaste: over ssh the clipboard can be written, not read\n1\n");
	EXPECT_EQ(clipboard(), "") << "the far machine's clipboard is left alone";

	file("w/most", std::string(75000, 'a'));
	file("w/more", std::string(75001, 'a'));
	std::string most;
	for (int i = 0; i < 25000; ++i)
		most += "YWFh";
	EXPECT_EQ(run("OSTYPE=linux-gnu\nclipcopy most", true), "\x1b]52;c;" + most + "\x1b\\");
	EXPECT_EQ(run("OSTYPE=linux-gnu\nclipcopy more; echo $?", true),
	          "clipcopy: more than the 75000 bytes a terminal takes; nothing is copied\n1\n");
}

TEST_F(LeshniciClipboard, WithNeitherItSaysSo) {
	EXPECT_EQ(run("OSTYPE=linux-gnu\ncopypath; echo $?; clippaste; echo $?"),
	          "clipcopy: no clipboard: found no program for one, and no terminal to ask\n1\n"
	          "clippaste: no clipboard: found no program for one\n1\n");
}

TEST_F(LeshniciClipboard, TheUsersOwnComesFirst) {
	stand_ins({"pbcopy", "copypath"});
	EXPECT_EQ(run("copypath x"), "");
	EXPECT_EQ(clipboard(), "copypath x\n");
	EXPECT_EQ(run("copyfile() { echo mine $1; }; copyfile x\nalias clippaste='echo alias'\nclippaste x"),
	          "mine x\nalias x\n");
	std::filesystem::remove(_dir + "/bin/copypath");
	// And a clipcopy of the user's is the one the other two use.
	EXPECT_EQ(run("clipcopy() { cat \"${1:--}\"; echo; }; copyfile text; copypath sub"),
	          "one\ntwo\ncopied: what is in text\n" + _dir + "/w/sub\ncopied: " + _dir + "/w/sub\n");
	EXPECT_EQ(clipboard(), "");
}
