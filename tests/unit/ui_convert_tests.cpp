#include "ui/convert.h"

#include "leshnici/leshnici.h"
#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "runtime/zle.h"
#include "runtime/zsh_options.h"
#include "ui/consoles.h"
#include "ui/lua_check.h"

#include "interactive_signal_guard.h"
#include "leshtl_print.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

// `leshper convert` (#412). THE CHECK IS THE ROUND TRIP: a shell that sources the
// original and one that runs the converted files print the same aliases,
// variables, options, keys, functions, styles, PATH and prompt.

namespace {

using lesh::tl::small_string;

std::string read_all(const std::string& path) {
	std::ifstream in{path, std::ios::binary};
	std::ostringstream out;
	out << in.rdbuf();
	return out.str();
}

void write_all(const std::string& path, std::string_view text) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream{path, std::ios::binary} << text;
}

// What an interactive session hands its config: the shell, the editor's keymaps
// and Lua over both.
struct world {
	std::filesystem::path started = std::filesystem::current_path();
	mode_t mask = ::umask(022);
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::leshper::state editor;
	lesh::ui::buffer_console line;
	lesh::ui::leshper_binding_console keys{lesh::leshper::context_of(editor)};
	lesh::lua::runtime lua;

	explicit world(const std::string& home)
		: lua{shell, executor, lesh::lua::locations{small_string{home + "/.config/lesh"}, small_string{}}} {
		shell.set_interactive(true);
		EXPECT_TRUE(shell.set_exported("HOME", home));
		EXPECT_TRUE(shell.set_exported("PATH", "/usr/bin:/bin"));
		for (const char* const name : lesh::ui::session_action_names)
			(void)lesh_action_register(
				&lesh::leshper::context_of(editor).actions(), name,
				[](lesh_editor*, const lesh_invocation*, void*) -> std::int32_t { return LESH_OK; },
				nullptr);
		keys.read_shell(shell);
		keys.tell(line);
		shell.set_binding_console(&keys);
		lua.attach_editor(&lesh::leshper::context_of(editor).actions(), nullptr);
	}
	~world() {
		shell.set_binding_console(nullptr);
		std::filesystem::current_path(started);
		::umask(mask);
	}

	// Everything the owner's rule names, as text.
	std::string dump(const std::string& scratch) {
		constexpr std::string_view all =
			"{ \\builtin \\alias -L; \\builtin \\print -- ---; \\builtin \\alias -gL; \\builtin \\print -- ---; \\builtin \\alias -sL; \\builtin \\print -- ---\n"
			"\\builtin \\typeset -p; \\builtin \\print -- ---; \\builtin \\typeset -xp; \\builtin \\print -- ---; \\builtin \\setopt; \\builtin \\print -- ---; \\builtin \\set -o\n"
			"\\builtin \\print -- ---; for m in main emacs viins vicmd viopp visual isearch menuselect mine; do\n"
			"\\builtin \\print -r -- \"[$m]\"; \\builtin \\bindkey -M $m -L 2>/dev/null; done; \\builtin \\zle -lL; \\builtin \\print -- ---\n"
			"\\builtin \\umask; \\builtin \\hash -d; \\builtin \\functions; \\builtin \\print -- ---; \\builtin \\zstyle -L; \\builtin \\print -- ---\n"
			"\\builtin \\print -rl -- \"$PATH\" \"$path[@]\" \"$fpath[@]\" \"$PROMPT\" \"$PS1\" \"$RPROMPT\"\n"
			// Whose key it is after a plugin takes the widgets.
			"for w in up-line-or-history history-search-backward beginning-of-line \\\n"
			"  vi-beginning-of-line backward-delete-char vi-backward-delete-char end-of-line \\\n"
			"  vi-end-of-line forward-word emacs-forward-word up-line-or-search; do \\builtin \\zle -N $w taker; done\n"
			"for m in emacs viins vicmd; do \\builtin \\print -r -- \"[$m]\"; \\builtin \\bindkey -M $m -L; done\n"
			"} >| ";
		(void)lua.run_command(std::string{all} + "'" + scratch + "' 2>&1");
		std::istringstream in{read_all(scratch)};
		std::string kept;
		// What no two shells agree on.
		for (std::string line; std::getline(in, line);) {
			bool moves = false;
			for (const char* const name :
			     {" RANDOM=", " SECONDS=", " EPOCHREALTIME=", " EPOCHSECONDS=", " LINENO=", " _=",
			      " TTYIDLE=", " HISTCMD=", " epochtime=", " m=", " !=", " w=", " ?=", " status=", " pipestatus="})
				moves = moves || line.find(name) != std::string::npos;
			if (!moves)
				kept += line + "\n";
		}
		return kept;
	}
};

// The lines two dumps differ in.
std::string difference(const std::string& a, const std::string& b) {
	std::istringstream left{a};
	std::istringstream right{b};
	std::string out;
	std::string x;
	std::string y;
	for (int shown = 0; shown < 12;) {
		const bool l = static_cast<bool>(std::getline(left, x));
		const bool r = static_cast<bool>(std::getline(right, y));
		if (!l && !r)
			break;
		if (l != r || x != y) {
			out += "  original:  " + (l ? x : "<end>") + "\n  converted: " + (r ? y : "<end>") + "\n";
			++shown;
		}
	}
	return out;
}

class UiConvert : public ::testing::Test {
protected:
	lesh::testing::interactive_disposition_guard signals;
	char* nothing[1] = {nullptr};
	char** inherited = environ;
	lesh::testing::temp_path dir;
	std::string home = dir.file("home");
	std::string config = dir.file("home/.config/lesh");

	small_string out;
	small_string report;
	small_string error;

	void SetUp() override {
		std::filesystem::create_directories(home);
		// The shells start with no environment: a difference is printed, and the
		// caller's own is nobody's to print.
		environ = nothing;
	}
	void TearDown() override {
		environ = inherited;
		// The jobs of `&` lines: a zombie left here holds up a later test's wait
		// with SIGCHLD ignored, which on macOS is over when no child is left.
		while (::waitpid(-1, nullptr, 0) > 0) {
		}
	}

	bool convert(std::string_view source, bool to_stdout = false) {
		write_all(home + "/.zshrc", source);
		std::filesystem::remove_all(config);
		return again(to_stdout);
	}
	bool again(bool to_stdout = false) {
		lesh::runtime::shell_state shell;
		EXPECT_TRUE(shell.set("HOME", home));
		out.clear();
		report.clear();
		error.clear();
		return lesh::ui::convert_config_file(shell, {}, config, to_stdout, out, report, error);
	}
	std::string file(const std::string& name) { return read_all(config + "/" + name); }
	std::string files() {
		std::string all;
		std::vector<std::string> names;
		for (const auto& one : std::filesystem::directory_iterator{config})
			names.push_back(one.path().filename().string());
		std::sort(names.begin(), names.end());
		for (const std::string& name : names)
			all += "==> " + name + " <==\n" + file(name);
		return all;
	}

	// Converts, runs both, compares. The converted init.lua may print nothing of
	// its own.
	void round_trip(std::string_view source) {
		ASSERT_TRUE(convert(source)) << error << "\n" << source;
		std::string left;
		std::string right;
		std::string wrong;
		std::string said;
		{
			world original{home};
			::testing::internal::CaptureStderr();
			::testing::internal::CaptureStdout();
			(void)original.lua.run_string("lesh.source('~/.zshrc')", "t");
			left = original.dump(dir.file("left"));
			(void)::testing::internal::GetCapturedStdout();
			wrong = ::testing::internal::GetCapturedStderr();
		}
		{
			world converted{home};
			::testing::internal::CaptureStderr();
			::testing::internal::CaptureStdout();
			(void)converted.lua.run_file(small_string{config + "/init.lua"}, "init.lua");
			right = converted.dump(dir.file("right"));
			(void)::testing::internal::GetCapturedStdout();
			said = ::testing::internal::GetCapturedStderr();
		}
		EXPECT_GT(left.size(), 2000U) << "the dump is not one";
		EXPECT_TRUE(left == right) << source << "\n" << files() << report << difference(left, right);
		if (wrong.empty()) {
			EXPECT_EQ(said.find("init.lua:"), std::string::npos) << said << files();
		}
	}

	[[nodiscard]] int count(std::string_view what) const {
		int n = 0;
		for (std::size_t at = report.view().find(what); at != std::string_view::npos;
		     at = report.view().find(what, at + 1))
			++n;
		return n;
	}
	// The round trip, and that every line became Lua.
	void all_lua(std::string_view source) {
		round_trip(source);
		EXPECT_NE(report.find(" 0 passed through"), std::string_view::npos) << source << report;
	}
	void all_shell(std::string_view source) {
		round_trip(source);
		EXPECT_NE(report.find("\n0 converted"), std::string_view::npos) << source << report;
	}
};

constexpr std::string_view kTypical = R"rc(#!/bin/zsh
# If not running interactively, stop.
[[ $- != *i* ]] && return

# Where my programs are.
export PATH="$HOME/bin:/usr/local/bin:$PATH"
export GOPATH=$HOME/go
path+=(~/.local/bin $HOME/.cargo/bin)   # rust

export EDITOR=vim VISUAL=vim
export OPENROUTER_API_KEY='sk-or-0123'

HISTFILE=~/.zsh_history
HISTSIZE=50000
SAVEHIST=50000
setopt hist_ignore_dups HIST_REDUCE_BLANKS # tidy
setopt NO_BEEP
unsetopt flow_control

# Aliases
alias ll='ls -la' la='ls -A'
alias gs="git status"
# up
alias ..='cd ..'

mkcd() {
	mkdir -p "$1" && cd "$1"   # both
}

alias -g G='| grep'
if [[ -d /usr/share/nothing ]]; then
	export NOTHING=1
fi

bindkey -e
bindkey '^A' beginning-of-line
bindkey '^E' end-of-line '^[b' backward-word
bindkey '^[[3~' delete-char
bindkey -r '^K'
zstyle ':completion:*' menu select
PROMPT='%F{cyan}%~%f %# '
)rc";

// #383: a line that loads zsh-abbr becomes `lesh.abbr` with what the plugin's file has.
TEST_F(UiConvert, ZshAbbrIsReadFromItsFile) {
	const auto convert_of = [&](std::string_view source) {
		EXPECT_TRUE(convert(source)) << error;
		return file("init.lua");
	};
	const std::string_view kept = "abbr \"gco\"=\"git checkout\"\nabbr -g \"L\"=\"| less -R \\\"\\$X\\\"\"\n"
	                              "abbr \"git p\"=\"git push\"\nabbr git \"co\"=\"checkout\"\n";
	const std::string there = home + "/.config/zsh-abbr/user-abbreviations";
	write_all(there, kept);
	const std::string_view table = "lesh.abbr{\n  gco = \"git checkout\",\n"
	                               "  L = { '| less -R \"$X\"', position = \"anywhere\" },\n"
	                               "  co = \"git checkout\",\n";
	for (const char* const line :
	     {"source ~/plugins/zsh-abbr/zsh-abbr.zsh", "zinit light olets/zsh-abbr", "antigen bundle olets/zsh-abbr",
	      "zplug \"olets/zsh-abbr\"", "source $(brew --prefix)/share/zsh-abbr/zsh-abbr.zsh"}) {
		const std::string lua = convert_of(std::string{line} + "\nabbr -S x=\"echo x\"\n");
		EXPECT_NE(lua.find(table), std::string::npos) << line << "\n" << files();
		EXPECT_NE(lua.find("  x = \"echo x\",\n}\n"), std::string::npos) << files();
		EXPECT_EQ(lua.find("lesh.source"), std::string::npos) << files();
		EXPECT_NE(report.view().find("zsh-abbr, whose work lesh.abbr does; the abbreviations of "
		                             "~/.config/zsh-abbr/user-abbreviations, but for \"git p\", \"git co\": a name is one word\n"),
		          std::string_view::npos) << report;
	}
	EXPECT_EQ(read_all(there), kept);

	// Nothing loads it, so the file is not looked at.
	EXPECT_EQ(convert_of("A=1\n").find("lesh.abbr"), std::string::npos);
	EXPECT_EQ(report.view().find("abbr"), std::string_view::npos) << report;

	// It is loaded by a line that does more, or by oh-my-zsh: a comment there.
	for (const char* const line : {"[[ -f ~/x/zsh-abbr.zsh ]] && source ~/x/zsh-abbr.zsh", "zinit for olets/zsh-abbr a/b",
	                               "plugins=(git zsh-abbr)\nsource $ZSH/oh-my-zsh.sh"}) {
		const std::string lua = convert_of(std::string{line} + "\n");
		EXPECT_NE(lua.find(" loads zsh-abbr. Without it, lesh does the work itself:\n-- lesh.abbr{\n--   gco = \"git checkout\",\n"),
		          std::string::npos) << line << "\n" << files();
		EXPECT_EQ(lua.find("\nlesh.abbr"), std::string::npos) << files();
		EXPECT_NE(report.view().find("lesh.abbr: not used, because line "), std::string_view::npos) << report;
	}

	// The variable names another file; and one that is worked out is not read.
	write_all(home + "/mine", "abbr a=b\n");
	EXPECT_NE(convert_of("ABBR_USER_ABBREVIATIONS_FILE=~/mine\nzinit light olets/zsh-abbr\n").find("lesh.abbr.a = \"b\""),
	          std::string::npos) << files();
	EXPECT_NE(report.view().find("the abbreviations of ~/mine\n"), std::string_view::npos) << report;
	EXPECT_EQ(convert_of("export ABBR_USER_ABBREVIATIONS_FILE=$(echo x)\nzinit light olets/zsh-abbr\n").find("lesh.abbr"),
	          std::string::npos) << files();
	EXPECT_NE(report.view().find("a line above names its file"), std::string_view::npos) << report;
	std::filesystem::remove(there);
	(void)convert_of("zinit light olets/zsh-abbr\n");
	EXPECT_NE(report.view().find("there is no ~/.config/zsh-abbr/user-abbreviations\n"), std::string_view::npos) << report;
	// The place it had before.
	write_all(home + "/.config/zsh/abbreviations", "abbr old=one\n");
	EXPECT_NE(convert_of("zinit light olets/zsh-abbr\n").find("lesh.abbr.old = \"one\""), std::string::npos) << files();
}

} // namespace

// --- what it writes -------------------------------------------------------------------

TEST_F(UiConvert, ATypicalConfigReadsAsIfWrittenByHand) {
	round_trip(kTypical);
	EXPECT_EQ(file("init.lua"), R"lua(-- Written by `leshper convert` from ~/.zshrc.
-- It runs from top to bottom as that file did. The .zsh files hold the lines that
-- stay shell code; one that stops at an error ends this file there, as it ended
-- that one.

-- If not running interactively, stop.

-- Where my programs are.
lesh.env{
  PATH = lesh.var.HOME .. "/bin:/usr/local/bin:" .. lesh.var.PATH,
  GOPATH = lesh.var.HOME .. "/go",
}
lesh.var.PATH = lesh.var.PATH .. ":" .. lesh.var.HOME .. "/.local/bin:" .. lesh.var.HOME .. "/.cargo/bin"  -- rust

lesh.env{
  EDITOR = "vim",
  VISUAL = "vim",
  OPENROUTER_API_KEY = "sk-or-0123",
}

lesh.var{
  HISTFILE = lesh.var.HOME .. "/.zsh_history",
  HISTSIZE = 50000,
  SAVEHIST = 50000,
}
-- tidy
lesh.opt{
  hist_ignore_dups = true,
  hist_reduce_blanks = true,
  beep = false,
  flow_control = false,
}

-- Aliases
lesh.alias{
  ll = "ls -la",
  la = "ls -A",
  gs = "git status",
  -- up
  [".."] = "cd ..",
}

-- ~/.zshrc, lines 26-33
if not lesh.source("~/.config/lesh/init.zsh") then return end

lesh.opt.emacs = true
lesh.keymap{
  emacs = {
    ["ctrl+a"] = "beginning_of_line",
    ["ctrl+e"] = "accept_suggestion_or_end_of_line",
    ["alt+b"] = "backward_word",
    ["delete"] = "delete_char",
    ["ctrl+k"] = false,
  },
}
lesh.cmd [[zstyle ':completion:*' menu select]]
lesh.var.PROMPT = "%F{cyan}%~%f %# "
)lua");
}

TEST_F(UiConvert, TheReportSaysWhatBecameOfEveryLine) {
	ASSERT_TRUE(convert("# mine\nexport A=1 B=2\nalias ll='ls -la'\nsetopt autocd\nbindkey '^A' "
	                    "beginning-of-line\n\nmkcd() {\n  cd \"$1\"\n}\nsource ~/x\n[[ -o interactive ]] || "
	                    "return\nHISTSIZE=5\n"));
	EXPECT_EQ(report.view(), R"(No file named, so this reads ~/.zshrc.
~/.zshrc:
        1  comment
        2  converted       export A, B (values hidden)
        3  converted       alias ll (value hidden)
        4  converted       setopt autocd
        5  passed through  bindkey -> init.zsh: a widget that lesh's action does not stand for alone
      7-9  passed through  function mkcd -> init.zsh: functions stay shell code
       10  passed through  source -> init.zsh: runs other shell code
       11  dropped         return unless interactive: init.lua only runs in an interactive shell
       12  converted       variable HISTSIZE (value hidden)
4 converted, 3 passed through, 1 dropped.
Written to ~/.config/lesh: init.lua init.zsh.
A new lesh reads init.lua by itself.
Scripts and `lesh -c` do not read init.lua. The PATH and the exports they need go, as shell code, into the file `env` in ~/.config/lesh.
)");
}

TEST_F(UiConvert, CommentsBlankLinesAndContinuations) {
	all_lua("# a\n\n\n#b\nalias x=1 # c\n  # -- d\nalias \\\n  y=2\nFOO=a\\\nb # ]] e\n\n# last");
	all_lua("alias a=1 b=2 # two\n");
	all_lua("# only comments\n\n#\n");
	round_trip("f() { :; } # c\n# between\ng() { :; }\n\n# end\n");
	round_trip("alias a=1\n\tf() { :; }\n  alias b=2");
	round_trip("f() { :; }");
	EXPECT_EQ(file("init.zsh"), "f() { :; }");
}

// --- aliases ----------------------------------------------------------------------------

TEST_F(UiConvert, EveryByteOfAnAliasIsKept) {
	for (int c = 1; c < 256; ++c) {
		if (c == '\'')
			continue;
		const std::string byte(1, static_cast<char>(c));
		const std::string source = "alias q" + std::to_string(c) + "='a" + byte + "1 " + byte + "'\n";
		round_trip(source);
		if (HasFailure())
			FAIL() << "byte " << c;
	}
	all_lua(R"(alias a="it's" b='say "x"' c='x'\''y' d="a\$b\`c\"d\\e\f" e=a\ b f=\' g=$'x y')");
	all_lua("alias a='\xe2\x82\xac \xff\xc3' b=\xc3\xa4\n");
}

TEST_F(UiConvert, AliasesOfEveryKind) {
	all_lua("alias a=b c=d\nalias -- -='cd -' --=x\n");
	all_lua("alias a=1\nalias a=2 b=3 a=4\nalias a-b=1 a.b=2 goto=3 1=4 '..'=5 e= and=6\n");
	all_lua("alias 'x=y z' \"w=$HOME/a ${HOME}\"\n");
	all_shell("alias -g G='| grep' H='| head'\n");
	all_shell("alias -s txt=cat md=less\n");
	all_shell("alias ll\nalias\nalias -L\nalias -m 'a*'\nalias +g\n");
	all_shell("alias a=$HOME b=`date` c=$(date) d=~/x e=*.c f={a,b} g==ls\n");
	round_trip("alias m='a\nb'\nalias n='x\n'\necho m\n");
	round_trip("alias ls='ls -G'\nalias l=ls\nls /nothing\nalias l='ls -l'\n");
	round_trip("alias g=git\nf() { g status; }\nalias g=got\nh() { g; }\n");
	round_trip("alias x=1\nunalias x\nalias x=2\nunalias -a\nalias z=3\n");
	// A global alias made regular again, and an alias of a word lines use.
	round_trip("alias -g x=1\nalias x=2\n");
	round_trip("alias -g one=two\nalias y=one\nalias one=3\nexport one=1\n");
	round_trip("alias alias='alias -g'\nalias x=1\n");
	round_trip("alias export=setopt\nexport autocd\n");
	round_trip("alias if=echo\nif true; then alias a=1; fi\n");
	round_trip("alias open='f() {'\nopen :; }\nalias b=1\n");
	round_trip("alias q=\"x='\"\nalias r=1\nq y'\nalias s=2\n");
}

// --- variables --------------------------------------------------------------------------

TEST_F(UiConvert, VariablesAndExports) {
	all_lua("A=1 B=$A\nC=$B$A/x D=\nE=\"$C ${D}x\"\nexport F=$E G='a b'\n");
	all_lua("export A=~ B=~/x C=~/a:~/b D=x:~/c E=\"~/x\" F='$HOME'\n");
	round_trip("export G=a=~/x\n");
	all_lua("typeset -x A=1\ntypeset -gx B=2\ndeclare -xg C=3 D=4\nPATH+=:/x\nA+=2\n");
	all_lua("A=\"a\nb\"\nB='c\nd'\n");
	round_trip("A=1\nexport A=2 B=$A\n");
	EXPECT_NE(report.find("reads a variable the same line sets"), std::string_view::npos) << report;
	round_trip("A=1\nexport A\nexport A=3\nA=4\nexport -n A\n");
	round_trip("B=$NOT_SET.x\nC=${NOT_SET}\nf() { :; }\nD=$B\nunset HOME\nE=$HOME/x\nPATH=$PATH:/y\n");
	all_shell("A=${B:-c}\nA=$(echo x)\nA=`echo x`\nA=$((1+2))\nA=$B[1]\nA=$HOME:h\nA=(a b)\nA[1]=x\n"
	          "A=${HOME%/*}\nA=~root/x\nA=\"${(U)HOME}\"\nA=$RANDOM$SECONDS.x\nA=b*\n");
	round_trip("A=*\nB=?x\nC={a,b}\nD==ls\nE=a==ls\nF=#x\nG=^x\nH=a\\*b\\\\\nI=a'*'b\n");
	round_trip("typeset -i N=5\nN=3+4\nN+=2\nM=1\nM+=2\ntypeset -a L\nL=x\nL+=y\ntypeset -r R=1\n");
	round_trip("typeset -u U\nU=abc\nexport U=def\ntypeset -T FOO foo\nFOO=a:b\nfoo+=(c)\nexport FOO=x\n");
	round_trip("HISTSIZE=10\nSAVEHIST=$HISTSIZE\nHISTFILE=~/h\n");
	round_trip("HISTSIZE=1000 SAVEHIST=2000\nHISTSIZE=007\nLINES=30\nCOLUMNS=70\nIFS=x\nFPATH=/x\n");
	round_trip("export LANG=C LC_ALL=C\nWORDCHARS=\nREPORTTIME=3\nTMOUT=9999\nKEYTIMEOUT=1\n");
	round_trip("readonly X=1\nlocal Y=2\ninteger Z=3\nX=5\nW=6\n");
	round_trip("HOME=/tmp/elsewhere\nf() { :; }\nA=~/x\nB=$HOME\ng() { :; }\nC=1\n");
	all_lua("PROMPT='%~ %# '\nRPROMPT='%T'\nPS1=x\nPROMPT2=y PS2=z\n");
}

TEST_F(UiConvert, PathEdits) {
	all_lua("PATH=$PATH:/a\nexport PATH=\"/b:$PATH\"\nPATH=\"$HOME/c:${PATH}\"\npath+=(/d ~/e '/f g' \"$HOME/h\")\n");
	round_trip("path=(/a $path)\npath+=(/b)\nfpath+=(~/f)\nfpath=(~/g $fpath)\npath[1]=/z\n");
	round_trip("typeset -U path\npath+=(/a /a /bin)\nPATH=/a:$PATH:/a\n");
	round_trip("typeset -U PATH path\nexport PATH=/x:/x:$PATH\npath+=(/x ~/y)\n");
	round_trip("path+=(/a:/b)\npath+=('')\npath+=($HOME)\npath+=()\npath+=($NOT_SET)\npath+=(/x*)\n");
	round_trip("PATH=\npath+=(/a)\nPATH=/a:\npath+=(/b)\nPATH=:$PATH\npath+=(/c)\n");
	round_trip("unset PATH\npath+=(/a)\n");
	round_trip("PATH=/a:$PATH\nunset path\nPATH=/b:$PATH\n");
}

// --- options ----------------------------------------------------------------------------

TEST_F(UiConvert, OptionsKeepTheirSpelling) {
	all_lua("setopt hist_ignore_dups AUTO_CD noBeep\nunsetopt Flow_Control no_match\nset -o vi\nset +o "
	        "notify\n");
	EXPECT_NE(file("init.lua").find("hist_ignore_dups = true"), std::string::npos) << file("init.lua");
	EXPECT_NE(file("init.lua").find("beep = false"), std::string::npos) << file("init.lua");
	all_lua("setopt no_beep\nsetopt beep nobeep\nsetopt vi emacs\nsetopt nonotify\nunsetopt nonotify\n");
	all_shell("setopt nosuchoption\nsetopt\nsetopt -m 'hist*'\nset -- a b\nsetopt -g\n");
	round_trip("setopt nosuchoption autocd\nsetopt noglob\nalias a=1\n");
	round_trip("setopt rcquotes\nalias a='it''s'\nA='it''s'\n");
	round_trip("setopt allexport\nA=1\nunsetopt allexport\nB=2\n");
	round_trip("setopt shwordsplit extendedglob\nf() { setopt localoptions rcquotes; }\nalias a='x''y'\n");
	round_trip("emulate sh\nalias a=1\nA=~/x\n");
	round_trip("if true; then setopt nounset; fi\nA=$NOT_SET\nB=1\n");
	round_trip("setopt err_return\nfalse\nA=1\n");
	round_trip("setopt noaliases\nalias a=1\na\nB=1\n");
}

TEST_F(UiConvert, EveryOptionEitherWay) {
	for (const char* const verb : {"setopt ", "unsetopt "})
		for (std::size_t row = 0; row < lesh::runtime::zsh_opt::kRowCount; ++row) {
			const std::string name{lesh::runtime::zsh_opt::at(row).name};
			// These change what the test itself runs, or cannot be set here.
			if (name == "exec" || name == "singlecommand" || name == "privileged" || name == "restricted")
				continue;
			round_trip(verb + name + "\nA=\"x y\"\nalias a='b c'\n");
			if (HasFailure())
				FAIL() << verb << name;
		}
}

// --- keys -------------------------------------------------------------------------------

TEST_F(UiConvert, KeysInEveryKeymap) {
	all_lua("bindkey -e\nbindkey '^A' end-of-line '^Xe' beginning-of-line\nbindkey \"\\e[1;5C\" "
	        "forward-word\nbindkey '^[OH' beginning-of-line '^[[3~' delete-char '^?' "
	        "backward-delete-char\nbindkey '^@' forward-word\n");
	all_lua("bindkey -v\nbindkey '^A' vi-beginning-of-line\nbindkey -M vicmd 'k' "
	        "vi-backward-char\nbindkey -a gg vi-beginning-of-line\nbindkey -M viins jk "
	        "vi-cmd-mode\n");
	round_trip("bindkey '^P' up-history\nbindkey '^R' history-incremental-search-backward\n");
	all_lua("bindkey -r '^K'\nbindkey -M emacs -r '^U' '^W'\nbindkey '^T' undefined-key\n");
	all_shell("bindkey -s '^X^L' 'ls\\n'\n");
	all_shell("bindkey '^X^Y' my-widget\nbindkey '^A' .beginning-of-line\nbindkey\nbindkey '^A'\n"
	          "bindkey -L\nbindkey -M nomap '^A' end-of-line\nbindkey -A emacs main\nbindkey -N mine emacs\n"
	          "bindkey -d\nbindkey -R a-c self-insert\n");
	round_trip("zle -N mine f\nbindkey '^A' mine\nbindkey '^A' end-of-line\nbindkey '^B' mine\n");
	round_trip("bindkey '^A' up-line-or-search\nbindkey -M menuselect '^M' accept-line\n");
	round_trip("bindkey -v\nbindkey '^A' beginning-of-line\nbindkey -e\nbindkey '^A' vi-end-of-line\n");
	round_trip("set -o vi\nbindkey '^E' vi-end-of-line\nf() { :; }\nbindkey '^A' end-of-line\nbindkey -v\n"
	           "bindkey '^A' vi-end-of-line\n");
	round_trip("f() { bindkey -v; }\nf\nbindkey '^G' beginning-of-line # c\nbindkey '^K' kill-line\n");
	round_trip("bindkey '\xc3\xa4' end-of-line\nbindkey '^[^[[C' forward-word\nbindkey '' end-of-line\n");
}

TEST_F(UiConvert, EveryWidgetInEachKeymap) {
	namespace zle = lesh::runtime::zle;
	std::vector<std::string_view> widgets;
	for (const zle::family in : {zle::family::line, zle::family::isearch, zle::family::menu}) {
		const zle::widget_row* rows = nullptr;
		for (std::size_t i = 0, n = zle::widget_rows(in, rows); i < n; ++i)
			widgets.push_back(rows[i].widget);
	}
	const std::string_view* known = nullptr;
	const std::size_t names = zle::known_widgets(known);
	widgets.insert(widgets.end(), known, known + names);
	std::string all;
	for (const char* const map : {"emacs", "viins", "vicmd", "menuselect", "isearch"}) {
		int nth = 0;
		for (const std::string_view name : widgets) {
			all += std::string{"bindkey -M "} + map + " '^X" + static_cast<char>('a' + nth / 26 % 26) +
			       static_cast<char>('a' + nth % 26) + "' " + std::string{name} + "\n";
			++nth;
		}
	}
	round_trip(all);
	EXPECT_GT(count(" converted  "), 100) << report;
}

TEST_F(UiConvert, EveryControlAndEscapedKey) {
	std::string all;
	for (int c = 0; c < 128; ++c) {
		char octal[8];
		std::snprintf(octal, sizeof octal, "\\%03o", static_cast<unsigned>(c));
		all += std::string{"bindkey -M emacs '"} + octal + "' end-of-line\nbindkey -M emacs '\\e" + octal +
		       "' beginning-of-line\n";
	}
	round_trip(all);
	EXPECT_GT(count(" converted  "), 150) << report;
}

// --- order ------------------------------------------------------------------------------

TEST_F(UiConvert, NothingCrossesALineItCouldDependOn) {
	round_trip("export T=1\neval \"export U=$T\"\nexport T=2\nV=$U\neval 'U=9'\nW=$U$T\n");
	round_trip("A=1\nif [ $A = 1 ]; then A=2; fi\nB=$A\nA=3\n");
	round_trip("true\nA=$?\nfalse\nB=1\necho $? >/dev/null\nC=1\nD=2; E=$?\n");
	round_trip("export A=x\nR=$_\nalias a=1\nprint -r -- $_ $? > /dev/null\n");
	round_trip("A=1\nreturn 0\nB=2\nf() { :; }\n");
	round_trip("[[ -n $NOPE ]] || return\nB=2\n");
	round_trip("A=1\ncase $- in\n  *i*) ;;\n  *) return;;\nesac\nB=2\n");
	round_trip("f() { return 1; }\nf\nA=1\n");
	// An error that ends the original ends the conversion.
	round_trip("typeset -r X=1\nA=1\nf() { :; }\nX=2\nB=1\nf() { : ${NOPE?no}; }\nf\nC=1\n");
	round_trip("A=1\n: ${NOPE?gone}\nB=2\ng() { :; }\n");
	round_trip("export() { :; }\nexport A=1\nalias a=1\n");
	round_trip("disable alias\nalias a=1\nB=1\n");
	round_trip("trap 'N=$((N+1))' DEBUG\nA=1\nB=2\ntrap - DEBUG\nC=3\n");
	round_trip("TRAPZERR() { E=1; }\nA=1\nfalse\n");
	round_trip("A=1; f() { :; }; B=2\nalias a=1; alias b=2\nA=1 && B=2\n{ C=3; } &\n");
	round_trip("autoload -Uz add-zsh-hook compinit\ncompinit -u -d ~/dump\ncompdef g=git\nalias g=git\n");
	round_trip("zstyle ':completion:*' menu select\nzstyle ':x' y a b\nzstyle -d ':x' y\nA=1\n");
}

TEST_F(UiConvert, HereDocumentsStayWithTheirLine) {
	round_trip("A=1\ncat <<EOF >/dev/null\nalias not=one $A\n  # no\nEOF\nB=2\n"
	           "cat <<'E' > /dev/null; C=3\n$0 `\nE\nD=4\n");
}

TEST_F(UiConvert, CarriageReturnsAndOddBytes) {
	round_trip("# c\r\nA=1\r\nexport B='x'\r\nalias a='b'\r\nsetopt autocd\r\n\r\nC=\"$A\"\r\n");
	round_trip("A=\xff\xfe\nexport B='\xc3('\nalias \xc3\xa4=x\nC=\"\x01\x7f\"\n");
}

// Small lines in any order: what the ordering gets wrong shows here. More cases with
// LESH_CONVERT_CASES.
TEST_F(UiConvert, RandomConfigs) {
	constexpr std::string_view lines[] = {
		"alias a=b", "alias a='c d'", "alias b='a x' c=d", "alias -g a=z", "alias -g G='| cat'",
		"alias -s txt=cat", "unalias a", "setopt nointeractivecomments", "unalias nope # c", "unalias -m 'b*'", "alias f=g", "alias echo='print -r'",
		"alias '=x'", "alias \"h=$A\"", "alias q='return 4'", "q", "alias q='$L; x'", "L=return", "alias setopt=unsetopt", "alias do='x('",
		"A=1", "A=2 B=$A", "B=\"$A$B\"", "export A=3", "export A=4 B=$A", "export B", "A+=5", "C=$HOME/x",
		"C=~/y:~/z", "unset A", "unset HOME", "A=$(print -r -- $B)", "A=${B:-q}", "typeset -i A", "typeset -u B",
		"typeset -gx C=\"$B\"", "A=(x y)", "A=$?", "B=$_", "export -n A", "A=\"p q\"", "readonly D=1", "D=2",
		"PATH=/p:$PATH", "path+=(/q ~/r)", "path=(/s $path)", "typeset -U path", "PATH=", "export PATH=/t:/t:$PATH",
		"fpath+=(/u)", "HISTSIZE=5", "SAVEHIST=7 HISTSIZE=8", "HISTFILE=~/hist",
		"setopt autocd", "setopt no_auto_cd", "unsetopt beep", "setopt nosuch", "setopt rcquotes",
		"setopt shwordsplit", "set -o vi", "set -o emacs", "setopt allexport", "setopt extended_glob nomatch",
		"emulate zsh", "emulate sh", "setopt ksharrays",
		"bindkey -e", "bindkey -v", "bindkey '^A' end-of-line", "bindkey '^A' vi-end-of-line",
		"bindkey -M vicmd '^A' beginning-of-line", "bindkey -r '^A'", "bindkey -s '^A' xx", "bindkey '^A' mine",
		"bindkey -a 'gg' end-of-line", "zle -N mine f", "zle -N end-of-line f", "bindkey '^X^E' up-line-or-search",
		"f() { A=6; alias a=in; }", "f", "g() { a; }", "if [[ $A == 1 ]]; then alias a=yes; else B=no; fi",
		"eval 'A=7; alias b=$A'", "for i in 1 2; do B+=$i; done", "[[ -n $A ]] && export E=$A", "false",
		"PROMPT='%~ '", "PS1='$ '", "PROMPT=\"$PROMPT$A\"", "RPROMPT=x", "RPS1=y",
		"zstyle ':a' b c", "alias a", "echo $? >/dev/null", "[[ $- != *i* ]] && return",
		"[[ -n $A ]] || return", "return", "# a comment", "", "A='x''y'", "alias j='x''y'",
		"alias k='l\nm'", "cat <<X >/dev/null\nalias n=o\nX", "A=1; B=2", "alias p=1; f; A=9", "disable alias",
		"alias() { :; }", "trap 'T=$T.' DEBUG", "A=1 f", "source ~/plugin", ". ~/plugin", "IFS=:", "IFS=", "L=\"$path\"",
		"cdpath+=(/v)", "CDPATH=/w:$CDPATH", "typeset -T T t", "t+=(z)", "T=a:b", "A=${A}x", "PS1+=x", "PROMPT+=y",
		"HISTSIZE=abc", "HISTSIZE=\"$SAVEHIST\"", "bindkey -M emacs '^A' beginning-of-line", "bindkey '^A' undefined-key",
		"zle -N up-line-or-history f", "bindkey '^A' up-line-or-history", "bindkey -M viins '^A' vi-cmd-mode", "bindkey -A vicmd main",
		"setopt vi", "unsetopt emacs", "setopt noemacs", "echo() { A=e; }", "echo x", "alias print=echo", "alias -g A=q",
		"UID=7", "A=1 export B=2", "path[1]=/y", "alias -- -a=b", "export PATH", "A=$B\\\nx", "chpwd() { A=c; }", "cd /",
		"setopt globsubst", "unfunction f", "eval return",
		"typeset -r A", "unset path", "export A", "export NEW", "path=(~/l $path)", "typeset -U path PATH", "plugins=(a b)",
		"plugins+=(c)", "zmodload zsh/datetime", "autoload -Uz nosuch", "autoload -Uz compinit && compinit", "compdef a=b",
		"zstyle ':q' r ']]' ']'", "bindkey -s '^X^X' 'x]'", "zstyle ':q' s 'p\nq' x*", "typeset -A M", "M=(a b)", "M=(a)",
		"local LO=1", "hash -d w=~/w", "umask 027", "A=*", "zstyle ':a' z $A", "typeset -x K=\"$A\"", "$B", "builtin $L",
		"export C=\"$(print hi)\"", "unset B C", "alias -g W='x y' V=z", "unset NEW", "NEW=1", "NEW=(1 2)", ": ${NOPE?x}",
		"zle nosuch", "path=($A)", "export NEW=\"$A\"", "fpath=(~/fp $fpath)", "# note\n", "PATH=~/k:$PATH:$HOME", "alias n='n -v' o='n n'", "set -o noclobber", "KEYTIMEOUT=5",
		"export Q='it is' R=\"a\\$b\""};
	const auto short_ones = static_cast<std::size_t>(
		std::find(std::begin(lines), std::end(lines), "typeset -r A") - std::begin(lines));
	environ = inherited;
	const char* const asked = std::getenv("LESH_CONVERT_CASES");
	const char* const start = std::getenv("LESH_CONVERT_SEED");
	const int cases = asked != nullptr ? std::atoi(asked) : 150;
	const int first = start != nullptr ? std::atoi(start) : 1;
	environ = nothing;
	write_all(home + "/plugin", "typeset -gU path\nA=pl\nalias a=plugin\nbindkey -e\nB=(m n)\n"
	                            "setopt no_beep\nzle -N end-of-line f\nPROMPT='> '\n");
	int lua = 0;
	int inlined = 0;
	for (int seed = first; seed < first + cases; ++seed) {
		std::mt19937 random{static_cast<unsigned>(seed)};
		std::string source;
		const std::size_t length = 3 + random() % 14;
		// Every other one of the lines that mostly stand in init.lua.
		const std::size_t from = seed % 2 == 0 ? short_ones : 0;
		for (std::size_t i = 0; i < length; ++i)
			source += std::string{lines[from + random() % (std::size(lines) - from)]} + (random() % 9 == 0 ? " # c\n" : "\n");
		round_trip(source);
		lua += count(" converted  ");
		inlined += count("-> init.lua:");
		if (HasFailure())
			FAIL() << "seed " << seed;
	}
	RecordProperty("inlined", inlined);
	EXPECT_GT(inlined, cases) << "too little stands in init.lua to prove anything";
	EXPECT_GT(lua, cases) << "too little is converted to prove anything";
}

// --- shell text in init.lua -------------------------------------------------------------

TEST_F(UiConvert, AFewLinesStandInPlace) {
	const auto inlined = [&](std::string_view source, std::string_view lua) {
		round_trip(source);
		EXPECT_NE(file("init.lua").find(lua), std::string::npos) << lua << "\n" << files();
		EXPECT_FALSE(std::filesystem::exists(config + "/init.zsh")) << files();
	};
	inlined("unalias l\nA=1\n", "\nlesh.cmd [[unalias l]]\nlesh.var.A");
	inlined("# why\nunalias l # c\nA=1\n", "\n-- why\nlesh.cmd [[unalias l # c]]\n");
	inlined("alias -g a=1\n# two\n\nalias -s b=2\nA=1\n",
	        "\nlesh.cmd [[\nalias -g a=1\n# two\n\nalias -s b=2\n]]\n");
	// Brackets of the text's own, and a bracket at its end.
	inlined("bindkey -s '^X' ']]'\nA=1\n", "\nlesh.cmd [=[bindkey -s '^X' ']]']=]\n");
	inlined("A=1\nbindkey -s '^X' ]\n", "\nlesh.cmd [=[bindkey -s '^X' ]]=]\n");
	inlined("A=1\nzstyle a b ']]' ']=]'\nzstyle a c ]=\n", "\nlesh.cmd [==[\nzstyle a b");
	inlined("zstyle a b '[[' x\\\ny 'p\nq' '\\n' \xc3\xa4\nA=1\n", "\nlesh.cmd [[\nzstyle a b");
	inlined("export N\npath=(~/b $path \"$HOME/$X\")\ntypeset -U path\nplugins=(a b)\nA=1\n", "lesh.cmd [[");
	inlined("export B=$(echo hi) C=\"${X} $(echo ${X?no})\"\nA=1\n", "lesh.cmd [[");
	// The last lines may be anything: nothing comes after an error in them.
	inlined("A=1\nsource ~/none\nB=*\n", "\nlesh.cmd [[\nsource ~/none\nB=*\n]]\n");
	inlined("A=1\ncat >/dev/null <<E\n]]\nE\n", "\nlesh.cmd [=[\ncat >");
	inlined("A=1\nX=${NOPE?gone}\nY=*", "\nlesh.cmd [[\nX=${NOPE?gone}\nY=*]]\n");
	inlined("alias -g G='| cat'\nalias l='echo $HOME; ls'\nunalias l\nA=1\n", "\nlesh.cmd [[unalias l]]\nlesh.var.A");
	round_trip("A=1\nX=*\n[[ $- != *i* ]] && return\nalias -g l=2\n");
	// A keymap that stays the same is asked for once.
	inlined("bindkey '^X' forward-char\nbindkey -s '^G' x\nbindkey '^Y' forward-char\n", "local main");
	EXPECT_EQ(file("init.lua").find("main = "), file("init.lua").rfind("main = "));

	for (const std::string_view source :
	     {"f() { :; }\nA=1\n", "A=1\nf() { :; }\n", "source ~/none\nA=1\n", "zstyle a b '\r'\nA=1\n",
	      "zstyle a b '\xff'\nA=1\n", "zstyle a b c\n\n\n\n\nzstyle d e f\nA=1\n", "A=1\neval return\n",
	      "A=1\n[[ -n $A ]] || return\nemulate zsh\n", "zstyle() { :; }\nB=1\nzstyle a b\nA=1\n"}) {
		round_trip(source);
		EXPECT_EQ(file("init.lua").find("lesh.cmd"), std::string::npos) << files();
	}
}

// #519: oh-my-zsh stays loaded, so its plugins make their aliases and no pack does.
// What could stand there instead is a comment, and the report has a line for the rest.
TEST_F(UiConvert, TheLineThatLoadsOhMyZshIsToldItsAliasPacks) {
	// A stand-in whose aliases a pack would put in twice.
	write_all(home + "/omz/oh-my-zsh.sh", "alias gst='from omz'\n");
	const std::string head = "export ZSH=\"$HOME/omz\"\nZSH_THEME=x\n";
	const auto converted = [&](std::string_view source) {
		round_trip(source);
		for (std::size_t at = 0; (at = file("init.lua").find("lesh.plugins{", at)) != std::string::npos; ++at)
			EXPECT_EQ(file("init.lua").substr(at - 3, 3), "-- ") << files();
	};
	converted(head + "plugins=(git docker z sudo foo)\nplugins+=(npm git 'extract')\n"
	                 "source $ZSH/oh-my-zsh.sh\nunalias gst\nalias gco=mine\n");
	EXPECT_NE(file("init.lua").find(R"(
-- Line 5 loads oh-my-zsh. Without it, lesh does the work of these itself:
-- lesh.plugins{ "git", "docker", "sudo", "npm" }
)"), std::string::npos) << files();
	EXPECT_NE(report.view().find(R"(
lesh.plugins: none is turned on, because line 5 still loads oh-my-zsh. In its place, write lesh.plugins{ "git", "docker", "sudo", "npm" }.
Other plugins: built into lesh: z, extract; nothing in lesh for: foo.
)"), std::string_view::npos) << report;

	// Quotes, `.`, a test before it, and a function in the way of the inline form.
	for (const std::string& line : std::vector<std::string>{". \"$ZSH/oh-my-zsh.sh\"", "[[ -r $ZSH/oh-my-zsh.sh ]] && source \"$ZSH\"/oh-my-zsh.sh",
	                               "if true; then source '" + home + "/omz/oh-my-zsh.sh'; fi", "f() { :; }; source $ZSH/oh-my-zsh.sh"}) {
		converted(head + "plugins=(\n\tgit # mine\n\tdocker-compose\n)\n" + line + "\nB=1\n");
		EXPECT_NE(file("init.lua").find("-- lesh.plugins{ \"git\", \"docker-compose\" }\n"), std::string::npos) << files();
	}
	// What it reads is what was there: the last list, and no line behind it. A word the
	// shell works out is no name.
	converted(head + "plugins=(npm)\nplugins=(git $MORE \"x$Y\" d*)\nsource $ZSH/oh-my-zsh.sh\nplugins+=(brew)\n");
	EXPECT_NE(file("init.lua").find("-- lesh.plugins{ \"git\" }\n"), std::string::npos) << files();
	EXPECT_EQ(report.view().find("Other plugins"), std::string_view::npos) << report;

	// Nothing to say in init.lua, or nothing loads it.
	converted(head + "plugins=(z colorize)\nsource $ZSH/oh-my-zsh.sh\nB=1\n");
	EXPECT_EQ(file("init.lua").find("lesh.plugins"), std::string::npos) << files();
	EXPECT_NE(report.view().find("\nOther plugins: built into lesh: z; nothing in lesh for: colorize.\n"),
	          std::string_view::npos) << report;
	converted(head + "source $ZSH/oh-my-zsh.sh\nB=1\n");
	EXPECT_EQ(report.view().find("lugins: "), std::string_view::npos) << report;
	converted("plugins=(git)\nf() { source $ZSH/oh-my-zsh.sh; }\nB=1\n");
	EXPECT_EQ(file("init.lua").find("lesh.plugins"), std::string::npos) << files();
	EXPECT_NE(report.view().find("because no line here loads oh-my-zsh. For its plugins, write lesh.plugins{ \"git\" }.\n"),
	          std::string_view::npos) << report;
}

// Each of these with a line after it: the converted file ends where the original does.
TEST_F(UiConvert, AnErrorEndsTheConvertedFileToo) {
	constexpr std::string_view lines[] = {
		R"x(unalias nope)x", R"x(bindkey -M nomap x y)x", R"x(bindkey '')x", R"x(bindkey -Z)x",
		R"x(zstyle -Q a)x", R"x(zstyle : a b)x", R"x(autoload -Uz nosuch)x", R"x(autoload -Q x)x",
		R"x(compdef a=b)x", R"x(export NOPE)x", R"x(A=(x y); export A)x", R"x(A=(x y); export A=3)x",
		R"x(A=(x y); typeset -i A)x", R"x(typeset -i A; A=(x y))x", R"x(typeset -i A=3x)x",
		R"x(typeset -U nosuch path PATH)x", R"x(typeset -Q x)x", R"x(typeset -T PATH foo)x",
		R"x(typeset -U path; path=($HOME/bin $path))x", R"x(path=(/x*))x", R"x(echo /nope*)x",
		R"x(path=(~nouser/x))x", R"x(unset -Q)x", R"x(unset path; path=(a b))x",
		R"x(fpath=(~/x $fpath))x", R"x(path[0]=x)x", R"x(A=1; A[5]=x)x", R"x(unset PATH)x",
		R"x(setopt nosuch)x", R"x(alias -Q)x", R"x(alias -g A='x y')x", R"x(alias =b)x",
		R"x(alias -s a=b)x", R"x(export 1A=3)x", R"x(export A-B=3)x", R"x(unset 1A)x",
		R"x(zmodload zsh/nosuch)x", R"x(zle -N a b)x", R"x(zle -Q)x", R"x(zle nosuch)x",
		R"x(nosuchcommand)x", R"x(disable nosuch)x", R"x(umask 999)x", R"x(ulimit -Q)x",
		R"x(trap foo NOSIG)x", R"x(unfunction nope)x", R"x([[ -n $X ]] && export B=2)x",
		R"x([[ -o nosuch ]])x", R"x(A=${X:-q})x", R"x(A="$(false)")x", R"x(A="$(echo ${X?bad})")x",
		R"x(A=$((1/0)))x", R"x(A=~nouser)x", R"x(A==nosuch)x", R"x(A=x*)x", R"x(echo ${X:?no})x",
		R"x(integer n=5)x", R"x(float f=1.5)x", R"x(local z=3)x", R"x(typeset -A m; m=(a b c))x",
		R"x(typeset -A m; m[a]=b)x", R"x(bindkey -N mine nomap)x", R"x(bindkey -A nomap main)x",
		R"x(bindkey -R a self-insert)x", R"x(if true; then export X=1; fi)x", R"x(export A=$B)x",
		R"x(shift 5)x", R"x(set -o nosuch)x", R"x(printf %Q x)x", R"x(cd /nosuch)x",
		R"x(autoload -Uz compinit && compinit)x", R"x(autoload -Uz compinit; compinit -Q)x",
		R"x(A=1; path=(a "$A" b))x", R"x(export TOKEN; export TOKEN)x",
		R"x(typeset -r A=1; export A)x", R"x(typeset -r A=1; typeset -U A)x",
		R"x(typeset -r A=1; unset A)x", R"x(setopt nounset; zstyle a b $NOPE)x",
		R"x(set -u; export N=$NOPE)x", R"x(unsetopt unset; N="$NOPE")x", R"x(setopt err_return; unalias nope)x",
		R"x(emulate ksh; N='/nope*'; zstyle a b $N)x", R"x(alias q='return 3'; q)x", R"x(eval 'return 3')x", R"x(N=return; $N)x",
		R"x(builtin return 3)x", R"x(alias q=w w=return
q)x", R"x(alias -g W=return
W)x", R"x(N=return; alias q='builtin $N'
q)x", R"x(N=return; alias q=": x; \$N"
q)x", R"x(alias q="$HOME; ret""urn"
q)x",
		R"x(alias q='return 3'
q)x", R"x(setopt nointeractivecomments
unalias nope # c)x", R"x(alias zstyle='A=*; zstyle'
zstyle a b c)x", R"x(HISTSIZE=(a))x", R"x(PS1=(a))x", R"x(HOME=(a))x",
		R"x(export "A=*")x", R"x(export A==nosuch)x", R"x(A=1$[1/0])x", R"x(zstyle a b x*)x",
		R"x(zstyle a b "${X?no}")x", R"x(zstyle a b $X[1/0])x", R"x(zstyle a b =nosuch)x",
		R"x(zstyle a b "$X:h")x", R"x(setopt globsubst; X='/nope*'; zstyle a b $X)x",
		R"x(unset "A[1")x", R"x(typeset -r Q=1; export Q=2)x", R"x(readonly Q; path=(a))x",
		R"x(typeset -r path; path=(a))x", R"x(alias mk='A=(x y)'; mk)x", R"x(hash -d x=~nouser)x",
		R"x(hash -d x=~/p)x", R"x(umask zz)x", R"x(umask 027)x", R"x(PATH=(a b))x", R"x(TERM=(a))x",
		R"x(path=a)x", R"x(A=(x); A=y)x", R"x(typeset -i SECONDS; export SECONDS=q)x"};
	for (const std::string_view line : lines)
		for (const char* const after : {"\nB=1\n", "\nexport A=3\nB=1\n", "\nA=(p q)\nB=1\n", "\n"}) {
			round_trip("alias z=1\n" + std::string{line} + after);
			if (HasFailure())
				FAIL() << line;
		}
}

// --- files ------------------------------------------------------------------------------

TEST_F(UiConvert, FilesAreNewAndTheOwnersAlone) {
	const mode_t mask = ::umask(0);
	ASSERT_TRUE(convert("A=1\nf() { :; }\n"));
	::umask(mask);
	for (const char* const name : {"init.lua", "init.zsh"}) {
		struct stat st{};
		ASSERT_EQ(::stat((config + "/" + name).c_str(), &st), 0) << name;
		EXPECT_EQ(st.st_mode & 0777, 0600U) << name;
	}
	EXPECT_NE(report.find("No file named, so this reads ~/.zshrc."), std::string_view::npos);
}

TEST_F(UiConvert, AnInitLuaThatIsThereIsLeftAlone) {
	ASSERT_TRUE(convert("A=1\nf() { :; }\n"));
	write_all(config + "/init.lua", "-- mine\nlesh.source('~/.zshrc')\n");
	std::filesystem::remove(config + "/init.zsh");
	ASSERT_TRUE(again()) << error;
	EXPECT_EQ(file("init.lua"), "-- mine\nlesh.source('~/.zshrc')\n");
	EXPECT_NE(file("converted.lua").find("lesh.source(\"~/.config/lesh/converted.zsh\")"), std::string::npos)
		<< files();
	EXPECT_NE(report.find("put `dofile(\"" + config + "/converted.lua\")` in it"), std::string_view::npos)
		<< report;
	ASSERT_TRUE(again()) << error;
	EXPECT_TRUE(std::filesystem::exists(config + "/converted.2.lua"));
	// A companion alone is not written over either, a dangling link included.
	std::filesystem::remove_all(config);
	std::filesystem::create_directories(config);
	std::filesystem::create_symlink(home + "/nowhere", config + "/init.zsh");
	ASSERT_TRUE(again()) << error;
	EXPECT_FALSE(std::filesystem::exists(home + "/nowhere"));
	EXPECT_TRUE(std::filesystem::exists(config + "/converted.lua"));
}

TEST_F(UiConvert, StdoutWritesNoFile) {
	ASSERT_TRUE(convert("A=1\nf() { :; }\n", true));
	EXPECT_FALSE(std::filesystem::exists(config));
	EXPECT_NE(out.find("==> init.lua <==\n"), std::string_view::npos) << out;
	EXPECT_NE(out.find("==> init.zsh <==\nf() { :; }\n"), std::string_view::npos) << out;
}

TEST_F(UiConvert, NothingIsWrittenForAFileThatCannotBe) {
	for (const std::string_view source :
	     {"A=1\nif true\nB=2\n", "A=1\n\necho 'SECRET\n", "A=1\nf() {\n", "A=1\n)\n"}) {
		EXPECT_FALSE(convert(source)) << source;
		EXPECT_FALSE(std::filesystem::exists(config));
		EXPECT_NE(error.find(": line "), std::string_view::npos) << error;
		EXPECT_EQ(error.find("SECRET"), std::string_view::npos) << error;
	}
	for (const std::string_view source :
	     {"A=1\nx=$0\n", "A=1\nsource ${0:A:h}/x\n", "A=1\nD=${${(%):-%x}:h}\n", "A=1\nprint \"$LINENO\"\n",
	      "A=1\nf() { x=${(%):-%x}; }\n", "A=1\ncat <<E\n$0\nE\n"}) {
		EXPECT_FALSE(convert(source)) << source;
		EXPECT_NE(error.find("line 2: asks for its own file's name"), std::string_view::npos) << error;
	}
	for (const std::string_view source :
	     {"awk '{print $0}' /dev/null\n", "f() { print $0 $LINENO; }\n", "x=1 # $0\n", "cat <<'E' >/dev/null\n$0\nE\n"})
		EXPECT_TRUE(convert(source)) << error << source;
	EXPECT_TRUE(convert(""));
	EXPECT_FALSE(std::filesystem::exists(config));
	EXPECT_NE(report.find("is empty; nothing is written"), std::string_view::npos);
	std::filesystem::remove(home + "/.zshrc");
	EXPECT_FALSE(again());
	std::filesystem::create_directories(home + "/.zshrc");
	EXPECT_FALSE(again());
}

TEST_F(UiConvert, TheCommandTakesAFileADirectoryAndStdout) {
	write_all(home + "/rc", "A=1\n");
	world w{home};
	lesh::ui::lua_check_console console{
		w.shell, lesh::lua::locations{small_string{config}, small_string{}}, nullptr};
	w.shell.set_lua_console(&console);
	const auto run = [&](const std::string& line, int status) {
		::testing::internal::CaptureStdout();
		::testing::internal::CaptureStderr();
		EXPECT_EQ(w.lua.run_command(line), status) << line;
		std::fflush(stdout);
		const std::string printed = ::testing::internal::GetCapturedStdout();
		return printed + "|" + ::testing::internal::GetCapturedStderr();
	};
	EXPECT_NE(run("leshper convert ~/rc --stdout", 0).find("lesh.var.A = \"1\"\n\n|~/rc:\n"),
	          std::string::npos);
	EXPECT_NE(run("cd ~; leshper convert -o new/lua rc", 0).find("Written to ~/new/lua: init.lua."),
	          std::string::npos);
	EXPECT_EQ(read_all(home + "/new/lua/init.lua"),
	          "-- Written by `leshper convert` from rc.\n\nlesh.var.A = \"1\"\n");
	EXPECT_NE(run("leshper convert -o", 2).find("missing directory"), std::string::npos);
	EXPECT_NE(run("leshper convert --nope", 2).find("--nope"), std::string::npos);
	EXPECT_NE(run("leshper convert a b", 2).find("too many"), std::string::npos);
	EXPECT_NE(run("leshper convert ~/none", 1).find("No such file"), std::string::npos);
	w.shell.set_lua_console(nullptr);
}

// The same for abbreviations (#383), in .zshrc and in zsh-abbr's file: they end where an
// alias does, in files that only the owner reads, and the report has names alone.
TEST_F(UiConvert, NoTextOfAnAbbreviationIsEverPrinted) {
	constexpr std::string_view secret = "skliveSECRETvalue";
	const std::string curl = "curl -H 'Authorization: Bearer skliveSECRETvalue=='";
	const std::string there = home + "/.config/zsh-abbr/user-abbreviations";
	const mode_t mask = ::umask(0);
	for (const std::string& line :
	     {"abbr \"x\"=\"" + curl + "\"", "abbr -g \"x\"=\"" + curl + "\"", "abbr git \"x\"=\"" + curl + "\"",
	      "abbr \"a b\"=\"" + curl + "\"", "abbr \"x=" + curl + "\"", "abbr \"" + curl + "\"",
	      "abbr git \"" + curl + "\"", "abbr x " + curl, "abbr x=$(" + curl + ")", "abbr \"x\"=\"" + curl, curl})
		for (const char* const load : {"zinit light olets/zsh-abbr\n", "plugins=(zsh-abbr)\nsource $ZSH/oh-my-zsh.sh\n",
		                               "[[ -f x ]] && source ~/x/zsh-abbr.zsh\n", ""})
			for (const bool in_rc : {false, true}) {
				write_all(there, in_rc ? "" : line + "\n");
				(void)convert(load + (in_rc ? line + "\n" : std::string{}) + "A=1\n");
				EXPECT_EQ(report.view().find(secret), std::string_view::npos) << load << line << "\n" << report;
				EXPECT_EQ(error.view().find(secret), std::string_view::npos) << load << line << "\n" << error;
				if (error.empty())
					for (const auto& one : std::filesystem::directory_iterator{config}) {
						struct stat st{};
						ASSERT_EQ(::stat(one.path().c_str(), &st), 0);
						EXPECT_EQ(st.st_mode & 0777, 0600U) << one.path();
					}
			}
	::umask(mask);
	// The usual one is converted, wherever it was.
	write_all(there, "abbr \"x\"=\"" + curl + "\"\nabbr \"a b\"=\"c\"\n");
	ASSERT_TRUE(convert("zinit light olets/zsh-abbr\nabbr -S y=\"" + curl + "\"\n")) << error;
	EXPECT_NE(file("init.lua").find("  x = \"" + curl + "\",  -- In place of zsh-abbr.\n  y = \"" + curl + "\",\n"), std::string::npos) << files();
	EXPECT_NE(report.view().find("but for \"a b\""), std::string_view::npos) << report;
}

// A secret in every kind of line: in the files, never in what is printed.
TEST_F(UiConvert, NoValueIsEverPrinted) {
	constexpr std::string_view shapes[] = {
		"export K=@", "export K='@'", "export K= @", "export K =@", "export K=a @", "K=@", "K=@ L=\"@\"", "K=(@ b)",
		"K+=@", "K[1]=@", "K=$(echo @)", "typeset -x K=@", "typeset -r K=@", "typeset @", "export @", "alias a='@'",
		"alias a=b @", "alias -g a=@", "alias '@'", "alias -s a=@", "setopt @", "setopt autocd @", "set -o @", "set -- @",
		"bindkey @ @", "bindkey -s '^A' '@'", "bindkey '^A' @", "zstyle ':@' @ @", "PROMPT='@'", "path+=(/@)", "PATH=/@:$PATH",
		"source /@", ". /@", "eval '@'", "eval \"$(@ init)\"", "@", "@ x", "x=1 @", "f() { @; }", "if @; then @; fi",
		"for i in @; do :; done", "case @ in @) ;; esac", "[[ @ == @ ]]", "(( 1 )) # @", "# @", "a=1 # @", "cat <<E\n@\nE",
		"cat <<@\nx\n@", "echo x > /@", "@ | @", "@ && @", "@ &", "function 'x @' { :; }", "export K=\"@", "K=${@", "echo $(@",
		"if @", "@ )", "alias a=\"@'", "print $0 @", "print @ $LINENO", "export K-@=1", "'@'", "\\@", "HISTSIZE=@",
		"trap '@' DEBUG", "emulate @", "return @", "autoload @", "compdef @=@", "zle -N @"};
	constexpr std::string_view secret = "skliveSECRETvalue";
	for (const std::string_view shape : shapes)
		for (const char* const around : {"", "alias z=1\n"}) {
			std::string source = around;
			for (const char c : shape)
				source += c == '@' ? std::string{secret} : std::string{c};
			(void)convert(source + "\n");
			EXPECT_EQ(report.find(secret), std::string_view::npos) << source << "\n" << report;
			EXPECT_EQ(error.find(secret), std::string_view::npos) << source << "\n" << error;
			if (error.empty()) {
				EXPECT_NE(files().find(secret), std::string::npos) << source;
			}
		}
}
