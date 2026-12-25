// The `bind` builtin, and the link boundary it reaches across (#117 decision 7,
// #118).
//
// THE HOST'S SIDE OF THE KEYMAP, and that is why it is not in
// `leshper_keymap_tests.cpp`. Everything here needs `runtime/` - the builtin
// table, a `shell_state`, and a redirection of the process's real stdout to read
// what the builtin printed. The editor's own tests include nothing outside
// `leshper/` and `substrate/`, which is the link rule #168 made structural,
// stated once more in test form.
//
// What is under test is the ADAPTER as much as the builtin: `binding_console` is
// the narrow interface the runtime declares and something that links both sides
// implements, and the class below is that implementation.

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "runtime/zle.h"
#include "ui/consoles.h"
#include "leshtl/arena.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace lesh::leshper;

namespace {

// Named for what a user does, so a test reads as a session. The keymap file has
// its own copies; these are the two the `bind` tests need.
void press(state& s, char32_t codepoint, key_modifiers modifiers = {}) {
	(void)step(s, key_event::of(codepoint, modifiers));
}
void press(state& s, named_key key, key_modifiers modifiers = {}) {
	(void)step(s, key_event::of(key, modifiers));
}

void type(state& s, std::string_view text) {
	for (const char byte : text)
		press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

std::size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

// THE ADAPTER IS THE REAL ONE since #186. This file kept a copy of it - "the
// same twenty lines the loop will need" - from before the loop existed; `-x`
// would have made the copy a second implementation of `bind -x`, so the tests
// drive `ui/consoles.h`'s class instead.
using lesh::ui::leshper_binding_console;

// Runs one `bind` command line and answers what it wrote and what it returned.
//
// A redirection of the real descriptors rather than a stub stream, because the
// builtin writes with printf and the point is to test the builtin.
struct bind_run {
	int status = 0;
	std::string output;
};

// The console the next `run_bind` hands its shell. A file-scope pointer HERE
// rather than in the shell (#134 moved the real seam onto `shell_state`) only
// because `run_bind` builds its own shell per call: the guard below installs
// one for the duration of a test and the shell picks it up.
lesh::runtime::binding_console* g_test_console = nullptr;

bind_run run_bind(const std::vector<std::string>& words) {
	std::vector<char*> argv;
	std::vector<std::string> owned = words;
	for (std::string& one : owned)
		argv.push_back(one.data());
	argv.push_back(nullptr);

	const lesh::testing::temp_path scratch;
	const std::string path = scratch.file("out");
	std::fflush(stdout);
	std::fflush(stderr);
	const int saved_out = ::dup(STDOUT_FILENO);
	const int saved_err = ::dup(STDERR_FILENO);
	const int into = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	EXPECT_GE(into, 0);
	::dup2(into, STDOUT_FILENO);
	::dup2(into, STDERR_FILENO);
	::close(into);

	lesh::runtime::shell_state shell;
	shell.set_binding_console(g_test_console);
	lesh::runtime::builtin_result result;
	const bool ran = lesh::runtime::try_run_builtin(shell, argv.data(), result, false);

	std::fflush(stdout);
	std::fflush(stderr);
	::dup2(saved_out, STDOUT_FILENO);
	::dup2(saved_err, STDERR_FILENO);
	::close(saved_out);
	::close(saved_err);

	EXPECT_TRUE(ran) << "bind is not in the handler table";
	std::ifstream in{path};
	std::ostringstream text;
	text << in.rdbuf();
	return bind_run{result.status, text.str()};
}

// Installs a console for the duration of one test and takes it away afterwards,
// so a test that leaves one behind cannot make the next test's `bind` succeed.
class console_guard {
public:
	explicit console_guard(editing_context& context) : _console(context) {
		g_test_console = &_console;
	}
	~console_guard() { g_test_console = nullptr; }

	console_guard(const console_guard&) = delete;
	console_guard& operator=(const console_guard&) = delete;

private:
	leshper_binding_console _console;
};

} // namespace

TEST(UiBind, WithNoLineEditorItSaysSoRatherThanPretending) {
	// A non-interactive shell has no keymaps to mutate, and `bind` in an rc file
	// guarded for both kinds of shell must not end the script - so this is an
	// OPERATIONAL failure and not a usage error.
	g_test_console = nullptr;
	const bind_run ran = run_bind({"bind", "-l"});
	EXPECT_EQ(ran.status, 1);
	EXPECT_NE(ran.output.find("no line editor"), std::string::npos);
}

TEST(UiBind, ListsTheKeymapsItHas) {
	state s;
	const console_guard guard{context_of(s)};
	const bind_run ran = run_bind({"bind", "-l"});
	EXPECT_EQ(ran.status, 0);
	EXPECT_EQ(ran.output,
	          "emacs\nhistory\npager\npager_auto\npicker\nvi_command\nvi_find_char\nvi_insert\n"
	          "vi_operator_pending\nvi_replace_char\nvi_visual\n");
}

TEST(UiBind, BindsAndThenAnswersWhatItBound) {
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};

	EXPECT_EQ(run_bind({"bind", "<C-t>", "end_of_line"}).status, 0);
	const bind_run asked = run_bind({"bind", "<C-t>"});
	EXPECT_EQ(asked.status, 0);
	EXPECT_EQ(asked.output, "<C-t> end_of_line\n");

	// And the shell's edit really changed the editor's dispatch.
	type(s, "echo hi");
	press(s, named_key::home);
	press(s, static_cast<char32_t>(0x14));   // Ctrl-T
	EXPECT_EQ(cursor_of(s), 7u);

	// An unbound sequence prints nothing and answers 1, so it is a test.
	// `<C-q>` rather than `<C-y>`: #119 gave `<C-y>` to `yank`, the emacs side of
	// the one kill store.
	const bind_run missing = run_bind({"bind", "<C-q>"});
	EXPECT_EQ(missing.status, 1);
	EXPECT_TRUE(missing.output.empty());
}

TEST(UiBind, TheMinusMOptionSelectsWhichKeymapTheOperandsApplyTo) {
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};

	EXPECT_EQ(run_bind({"bind", "-m", "vi_command", "H", "beginning_of_line"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "-m", "vi_command", "H"}).output, "H beginning_of_line\n");
	// The default keymap is emacs, and the binding did not land there.
	EXPECT_EQ(run_bind({"bind", "H"}).status, 1);

	const bind_run nonesuch = run_bind({"bind", "-m", "nonesuch", "H", "undo"});
	EXPECT_EQ(nonesuch.status, 1);
	EXPECT_NE(nonesuch.output.find("no such keymap"), std::string::npos);
}

TEST(UiBind, MinusNCreatesAKeymapAndCopiesOneWhenAsked) {
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};

	EXPECT_EQ(run_bind({"bind", "-N", "vi_visual", "vi_command"}).status, 0);
	ASSERT_NE(context.keymaps().find("vi_visual"), nullptr);
	EXPECT_TRUE(*context.keymaps().find("vi_visual")
	            == *context.keymaps().find(keymap_registry::vi_command));

	EXPECT_EQ(run_bind({"bind", "-N", "empty"}).status, 0);
	ASSERT_NE(context.keymaps().find("empty"), nullptr);
	EXPECT_TRUE(context.keymaps().find("empty")->empty());

	const bind_run nonesuch = run_bind({"bind", "-N", "hopeless", "nonesuch"});
	EXPECT_EQ(nonesuch.status, 1);
	EXPECT_EQ(context.keymaps().find("hopeless"), nullptr);
}

TEST(UiBind, TheListingIsReInputtable) {
	// `alias`'s property, and for the same reason: `bind -m emacs > f` and reading
	// `f` back has to rebuild the same table, which is only true if every line is
	// notation the parser accepts.
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};

	const bind_run listed = run_bind({"bind"});
	ASSERT_EQ(listed.status, 0);
	ASSERT_FALSE(listed.output.empty());

	keymap rebuilt;
	std::istringstream lines{listed.output};
	std::string written;
	std::string action;
	size_t rows = 0;
	while (lines >> written >> action) {
		std::string encoded;
		ASSERT_TRUE(parse_key_notation(written, encoded)) << written;
		rebuilt.bind(encoded, action);
		++rows;
	}
	EXPECT_EQ(rows, context.keymaps().find(keymap_registry::emacs)->entries().size());
	EXPECT_TRUE(rebuilt == *context.keymaps().find(keymap_registry::emacs));
}

TEST(UiBind, ARefusedCommandLineIsAUsageErrorAndAWrongNameIsNot) {
	state s;
	const console_guard guard{context_of(s)};

	// Usage errors: status 2. A bad option is zsh's 1, the answer every builtin
	// gives for one under the lesh preset.
	EXPECT_EQ(run_bind({"bind", "-z"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "-m"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "-l", "extra"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "a", "b", "c"}).status, 2);

	// A name that does not resolve is a failure of the operation, not of the
	// command line.
	const bind_run typo = run_bind({"bind", "<C-t>", "backwrad_char"});
	EXPECT_EQ(typo.status, 1);
	EXPECT_NE(typo.output.find("no such action"), std::string::npos);
	const bind_run garbage = run_bind({"bind", "<Nonesuch>", "undo"});
	EXPECT_EQ(garbage.status, 1);
	EXPECT_NE(garbage.output.find("not a key sequence"), std::string::npos);
}

// ===========================================================================
// `bind -x KEYS FUNCTION` (#186)
// ===========================================================================

namespace {

// The `run_shell_function` effects one keystroke raised, as the names they carry.
std::vector<std::string> functions_asked(const effects& produced) {
	std::vector<std::string> names;
	for (const effect& one : produced)
		if (const auto* asked = std::get_if<run_shell_function>(&one))
			names.push_back(asked->name);
	return names;
}

} // namespace

TEST(UiBindFunction, AKeyBoundWithMinusXAsksTheHostToRunTheFunction) {
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "-x", "<C-t>", "atuin-search"}).status, 0);

	type(s, "git st");
	const generation before = s.gen;
	const effects produced = step(s, key_event::of(0x14));   // Ctrl-T
	EXPECT_EQ(functions_asked(produced), std::vector<std::string>{"atuin-search"});
	// Asking is not editing: the line is untouched until the host answers.
	EXPECT_EQ(std::string(s.buffer.text()), "git st");
	EXPECT_TRUE(s.gen == before);
}

TEST(UiBindFunction, TheFunctionIsNotLookedUpWhenTheKeyIsBound) {
	// bash's `bind -x` and zsh's `zle -N` both take a name nothing defines yet,
	// which is what lets an rc file bind before it sources the plugin. The
	// missing function is reported when the key is pressed (UiPty covers that).
	state s;
	const console_guard guard{context_of(s)};
	const bind_run ran = run_bind({"bind", "-x", "<C-o>", "defined-later"});
	EXPECT_EQ(ran.status, 0);
	EXPECT_TRUE(ran.output.empty());
}

TEST(UiBindFunction, ItListsAndAnswersAsTheOperandsThatRebuildIt) {
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "-x", "<C-t>", "atuin-search"}).status, 0);

	const bind_run asked = run_bind({"bind", "<C-t>"});
	EXPECT_EQ(asked.status, 0);
	EXPECT_EQ(asked.output, "-x <C-t> atuin-search\n");

	const bind_run listed = run_bind({"bind"});
	EXPECT_EQ(listed.status, 0);
	EXPECT_NE(listed.output.find("\n-x <C-t> atuin-search\n"), std::string::npos)
		<< listed.output;
	// And the ordinary rows are as they were.
	EXPECT_NE(listed.output.find("<C-a> beginning_of_line\n"), std::string::npos);
}

TEST(UiBindFunction, MinusMPutsItInAnotherKeymapAndOnlyThere) {
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "-m", "vi_insert", "-x", "<C-r>", "history-pick"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "-m", "vi_insert", "<C-r>"}).output, "-x <C-r> history-pick\n");
	EXPECT_NE(run_bind({"bind", "<C-r>"}).output, "-x <C-r> history-pick\n");
}

TEST(UiBindFunction, OneActionPerFunctionAndNamesThatFoldAlikeStayApart) {
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};
	ASSERT_EQ(run_bind({"bind", "-x", "<C-t>", "a-b"}).status, 0);
	ASSERT_EQ(run_bind({"bind", "-x", "<C-g>", "a-b"}).status, 0);
	// `a_b` folds to the same snake_case as `a-b`; it must get its own action.
	ASSERT_EQ(run_bind({"bind", "-x", "<C-o>", "a_b"}).status, 0);

	const keymap* emacs = context.keymaps().find(keymap_registry::emacs);
	std::string t, g, o;
	ASSERT_TRUE(parse_key_notation("<C-t>", t));
	ASSERT_TRUE(parse_key_notation("<C-g>", g));
	ASSERT_TRUE(parse_key_notation("<C-o>", o));
	ASSERT_NE(emacs->action_for(t), nullptr);
	EXPECT_EQ(*emacs->action_for(t), *emacs->action_for(g));
	EXPECT_NE(*emacs->action_for(t), *emacs->action_for(o));

	EXPECT_EQ(run_bind({"bind", "<C-g>"}).output, "-x <C-g> a-b\n");
	EXPECT_EQ(run_bind({"bind", "<C-o>"}).output, "-x <C-o> a_b\n");
	EXPECT_EQ(functions_asked(step(s, key_event::of(0x0F))), std::vector<std::string>{"a_b"});
}

TEST(UiBindFunction, ARefusedMinusXIsAUsageErrorAndAWrongNameIsNot) {
	state s;
	const console_guard guard{context_of(s)};

	// The command line is wrong: status 2, as for every usage error.
	EXPECT_EQ(run_bind({"bind", "-x", "<C-t>"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-x"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-x", "<C-t>", "f", "extra"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-x", "<C-t>", ""}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-x", "-l"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-x", "-N", "map", "<C-t>", "f"}).status, 2);

	// The command line is right and a name in it does not resolve: status 1.
	const bind_run keymap = run_bind({"bind", "-m", "nonesuch", "-x", "<C-t>", "f"});
	EXPECT_EQ(keymap.status, 1);
	EXPECT_NE(keymap.output.find("nonesuch: no such keymap"), std::string::npos);
	const bind_run notation = run_bind({"bind", "-x", "<Nonesuch>", "f"});
	EXPECT_EQ(notation.status, 1);
	EXPECT_NE(notation.output.find("not a key sequence"), std::string::npos);
}

TEST(UiBindFunction, WithNoLineEditorItSaysSoButAWrongCommandLineIsStillWrong) {
	g_test_console = nullptr;
	const bind_run ran = run_bind({"bind", "-x", "<C-t>", "f"});
	EXPECT_EQ(ran.status, 1);
	EXPECT_NE(ran.output.find("no line editor"), std::string::npos);
	EXPECT_EQ(run_bind({"bind", "-x", "<C-t>"}).status, 2);
}

// ===========================================================================
// `$BUFFER`, `$LBUFFER`, `$RBUFFER`, `$CURSOR` (#186)
// ===========================================================================
//
// The console the loop opens round a bound function, driven through a real
// executor and a real `shell_state` - the variables are resolved in
// `shell_state::lookup` and `set`, so a stub of either would test nothing.
// Every expectation marked "zsh" was measured against zsh 5.9 with the same
// assignments in a `zle -N` widget.

namespace {

class UiEditorVariables : public ::testing::Test {
protected:
	UiEditorVariables() { state.set_editor_console(&console); }
	~UiEditorVariables() override { state.set_editor_console(nullptr); }

	// Runs `src` the way the session does: through `run_input`.
	int run(std::string_view src) {
		// A copy that dies with this call: a function the snippet defines owns
		// its body (#234), so nothing may lean on the text outliving the run.
		const std::string source{src};
		lesh::runtime::tree_walking_executor ex{pool, state};
		return ex.run_input(source);
	}

	// Runs `src` and answers what it wrote on standard error.
	std::string run_for_stderr(std::string_view src, int& status) {
		const lesh::testing::temp_path scratch;
		const std::string path = scratch.file("err");
		std::fflush(stderr);
		const int saved = ::dup(STDERR_FILENO);
		const int into = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		::dup2(into, STDERR_FILENO);
		::close(into);
		status = run(src);
		std::fflush(stderr);
		::dup2(saved, STDERR_FILENO);
		::close(saved);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}

	std::string value_of(std::string_view name) {
		std::string_view value;
		return state.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;
	lesh::ui::buffer_console console;
};

// "héllo wörld" with the cursor before `rld`: eight characters, ten bytes in.
constexpr std::string_view kHello = "h\xC3\xA9llo w\xC3\xB6rld";
constexpr std::size_t kBeforeRld = 10;

} // namespace

TEST_F(UiEditorVariables, ReadsAreTheLineAndTheCursorCountsCharacters) {
	console.begin(kHello, kBeforeRld);
	ASSERT_EQ(run("b=$BUFFER l=$LBUFFER r=$RBUFFER c=$CURSOR"), 0);
	EXPECT_EQ(value_of("b"), kHello);
	EXPECT_EQ(value_of("l"), "h\xC3\xA9llo w\xC3\xB6");
	EXPECT_EQ(value_of("r"), "rld");
	EXPECT_EQ(value_of("c"), "8");   // zsh: CURSOR=8, not 10
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	EXPECT_FALSE(console.end(text, cursor)) << "nothing was written";
}

TEST_F(UiEditorVariables, LbufferMovesTheCursorToItsEndAndRbufferLeavesIt) {
	console.begin("abcdefghij", 4);
	ASSERT_EQ(run("LBUFFER=XY; b1=$BUFFER c1=$CURSOR"), 0);
	EXPECT_EQ(value_of("b1"), "XYefghij");   // zsh
	EXPECT_EQ(value_of("c1"), "2");          // zsh
	ASSERT_EQ(run("RBUFFER=__; b2=$BUFFER c2=$CURSOR"), 0);
	EXPECT_EQ(value_of("b2"), "XY__");       // zsh
	EXPECT_EQ(value_of("c2"), "2");          // zsh

	lesh::tl::small_string text;
	std::size_t cursor = 0;
	ASSERT_TRUE(console.end(text, cursor));
	EXPECT_EQ(text, "XY__");
	EXPECT_EQ(cursor, 2u);
}

TEST_F(UiEditorVariables, BufferKeepsTheCursorsCharacterOffsetClampedToTheEnd) {
	console.begin(kHello, kBeforeRld);
	ASSERT_EQ(run("BUFFER=ab; c1=$CURSOR"), 0);
	EXPECT_EQ(value_of("c1"), "2");   // zsh: 8 clamped to the new end
	ASSERT_EQ(run("BUFFER=abcdefghij; c2=$CURSOR"), 0);
	EXPECT_EQ(value_of("c2"), "2");   // zsh: it stays where the clamp put it
	ASSERT_EQ(run("CURSOR=3; BUFFER=abcdef; c3=$CURSOR"), 0);
	EXPECT_EQ(value_of("c3"), "3");   // zsh
}

TEST_F(UiEditorVariables, CursorClampsAndCountsCharactersOnAWideLine) {
	console.begin("e\xCC\x81z", 0);   // placeholder; replaced below
	ASSERT_EQ(run("BUFFER='\xC3\xA9\xE4\xB8\xADx'; CURSOR=2; l=$LBUFFER n=$CURSOR"), 0);
	EXPECT_EQ(value_of("l"), "\xC3\xA9\xE4\xB8\xAD");   // zsh: `é中`
	EXPECT_EQ(value_of("n"), "2");
	ASSERT_EQ(run("CURSOR=99; hi=$CURSOR; CURSOR=-3; lo=$CURSOR"), 0);
	EXPECT_EQ(value_of("hi"), "3");   // zsh: clamped to ${#BUFFER} in characters
	EXPECT_EQ(value_of("lo"), "0");   // zsh
	ASSERT_EQ(run("CURSOR=$((CURSOR + 1)); up=$CURSOR"), 0);
	EXPECT_EQ(value_of("up"), "1");

	lesh::tl::small_string text;
	std::size_t cursor = 0;
	ASSERT_TRUE(console.end(text, cursor));
	EXPECT_EQ(cursor, 2u) << "a byte offset: `é` is two bytes";
}

TEST_F(UiEditorVariables, MalformedBytesAreCharactersAsInTheLength) {
	// #238: one definition of a character. A stray continuation byte is one, as
	// it is to ${#BUFFER} and to zsh's CURSOR; counting only non-continuation
	// bytes made `\x80\x80a` a single character here and three in ${#BUFFER}.
	console.begin("\x80\x80" "a", 3);
	ASSERT_EQ(run("c=$CURSOR n=${#BUFFER}"), 0);
	EXPECT_EQ(value_of("c"), "3");
	EXPECT_EQ(value_of("n"), "3");
	ASSERT_EQ(run("CURSOR=1; c1=$CURSOR l1=$LBUFFER; CURSOR=2; l2=$LBUFFER"), 0);
	EXPECT_EQ(value_of("c1"), "1");
	EXPECT_EQ(value_of("l1"), "\x80");
	EXPECT_EQ(value_of("l2"), "\x80\x80");

	// Two invalid bytes BEFORE more text are two characters, though the same two
	// at the very end of a value would be one unfinished sequence: the cursor
	// counts them inside the whole line, not as a prefix cut out of it.
	console.begin("\xE3\x81" "a", 2);
	ASSERT_EQ(run("c=$CURSOR n=${#BUFFER}"), 0);
	EXPECT_EQ(value_of("c"), "2");
	EXPECT_EQ(value_of("n"), "3");
	ASSERT_EQ(run("BUFFER=xyz; c2=$CURSOR"), 0);
	EXPECT_EQ(value_of("c2"), "2") << "the character offset survives a BUFFER write";
}

TEST_F(UiEditorVariables, ACursorInsideAClusterSnapsBackToItsStart) {
	// THE ONE DIVERGENCE FROM ZSH, and it is the editor's F-3: zsh puts CURSOR=1
	// between `e` and U+0301 and answers `e` for LBUFFER; lesh's cursor never
	// splits a cluster, and the read after the write says where it really is.
	console.begin("e\xCC\x81z", 0);
	ASSERT_EQ(run("CURSOR=1; c=$CURSOR l=$LBUFFER"), 0);
	EXPECT_EQ(value_of("c"), "0");
	EXPECT_EQ(value_of("l"), "");
	ASSERT_EQ(run("CURSOR=2; c=$CURSOR"), 0);
	EXPECT_EQ(value_of("c"), "2");
}

TEST_F(UiEditorVariables, TheLastWriteWinsAndOnlyTheResultLeaves) {
	console.begin("start", 5);
	ASSERT_EQ(run("BUFFER=one; BUFFER=two; LBUFFER=x; RBUFFER=yz; CURSOR=0"), 0);
	lesh::tl::small_string text;
	std::size_t cursor = 99;
	ASSERT_TRUE(console.end(text, cursor));
	// BUFFER=two keeps the cursor at 3 (clamped from 5); LBUFFER=x replaces
	// `two` with `x`; RBUFFER=yz replaces the empty rest; CURSOR=0 moves it.
	EXPECT_EQ(text, "xyz");
	EXPECT_EQ(cursor, 0u);
}

// CURSOR is an integer in zsh: what is written is arithmetic (#488).
TEST_F(UiEditorVariables, WhatIsWrittenToCursorIsArithmetic) {
	console.begin("abcdef", 1);
	EXPECT_EQ(run("CURSOR=1+2"), 0);
	EXPECT_EQ(value_of("CURSOR"), "3");
	EXPECT_EQ(run("CURSOR+=1"), 0);
	EXPECT_EQ(value_of("CURSOR"), "4");
	EXPECT_EQ(run("CURSOR=99"), 0);
	EXPECT_EQ(value_of("CURSOR"), "6");
	EXPECT_EQ(run("BUFFER[-1]="), 0);
	EXPECT_EQ(value_of("BUFFER"), "abcde");
}

TEST_F(UiEditorVariables, OutsideABoundFunctionTheyAreUnsetAndWritesAreRefused) {
	ASSERT_EQ(run("r=${BUFFER-unset}:${LBUFFER-unset}:${RBUFFER-unset}:${CURSOR-unset}"), 0);
	EXPECT_EQ(value_of("r"), "unset:unset:unset:unset");

	int status = 0;
	const std::string err = run_for_stderr("BUFFER=x", status);
	EXPECT_NE(status, 0);
	EXPECT_NE(err.find("BUFFER: not editing"), std::string::npos) << err;
	EXPECT_EQ(err.find("read only"), std::string::npos) << err;

	// A plugin's `typeset -g BUFFER CURSOR` writes nothing (#486).
	EXPECT_EQ(run_for_stderr("typeset -g BUFFER CURSOR", status), "");
	EXPECT_EQ(status, 0);

	// And a real readonly refusal afterwards is still worded as one.
	const std::string ro = run_for_stderr("readonly k=1; k=2", status);
	EXPECT_NE(ro.find("read-only variable: k"), std::string::npos) << ro;  // zsh's words (#329)
}

TEST_F(UiEditorVariables, AWriteInASubshellDiesWithIt) {
	console.begin("abc", 3);
	ASSERT_EQ(run("(LBUFFER=zz); seen=$(printf %s \"$BUFFER\")"), 0);
	EXPECT_EQ(value_of("seen"), "abc");
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	EXPECT_FALSE(console.end(text, cursor));
}

// ===========================================================================
// `leshper VERB` (#186 step 2)
// ===========================================================================
//
// The builtin's half: inside a bound function a verb is QUEUED on the console by
// its registry name, for the loop to run after the writes land; outside one it
// is refused in the variables' own words. What the loop does with the queue is
// `UiPtyExecution`'s and `LeshperShellFunction`'s to show.

namespace {

std::vector<std::string> taken(lesh::ui::buffer_console& console) {
	lesh::tl::vector<lesh::tl::small_string> out;
	console.take_actions(out);
	return lesh::tl::as_std(out);
}

} // namespace

TEST_F(UiEditorVariables, AcceptLineQueuesTheRegistrysActionOnce) {
	console.begin("echo hi", 7);
	// Twice, with a write between and after: zsh's accept-line is a flag, and
	// the buffer it accepts is the function's final one - neither is the
	// builtin's business beyond queueing the name once.
	ASSERT_EQ(run("leshper accept-line; LBUFFER=x; leshper accept-line; LBUFFER=y"), 0);
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	ASSERT_TRUE(console.end(text, cursor));
	EXPECT_EQ(text, "y");
	EXPECT_EQ(taken(console), std::vector<std::string>{"accept_line"});
	EXPECT_TRUE(taken(console).empty()) << "taking empties the queue";
}

TEST_F(UiEditorVariables, ResetPromptIsAcceptedAndQueuesNothing) {
	// The host re-evaluates the prompt and repaints after every bound function,
	// so there is nothing left for the verb to ask for.
	console.begin("abc", 3);
	ASSERT_EQ(run("leshper reset-prompt"), 0);
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	EXPECT_FALSE(console.end(text, cursor));
	EXPECT_TRUE(taken(console).empty());
}

TEST_F(UiEditorVariables, ANewFunctionStartsWithAnEmptyQueue) {
	console.begin("abc", 3);
	ASSERT_EQ(run("leshper accept-line"), 0);
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	(void)console.end(text, cursor);
	// Nobody took it: the next function must not inherit an accept.
	console.begin("def", 3);
	(void)console.end(text, cursor);
	EXPECT_TRUE(taken(console).empty());
}

TEST_F(UiEditorVariables, LeshperOutsideABoundFunctionIsNotEditing) {
	int status = 0;
	const std::string err = run_for_stderr("leshper accept-line", status);
	EXPECT_EQ(status, 1);
	EXPECT_NE(err.find("leshper: accept-line: not editing"), std::string::npos) << err;
	EXPECT_TRUE(taken(console).empty());

	const std::string reset = run_for_stderr("leshper reset-prompt", status);
	EXPECT_EQ(status, 1);
	EXPECT_NE(reset.find("leshper: reset-prompt: not editing"), std::string::npos) << reset;
}

TEST_F(UiEditorVariables, LeshperRefusesAWrongCommandLineWithAUsageStatus) {
	console.begin("abc", 3);
	int status = 0;
	const std::string unknown = run_for_stderr("leshper self-insert", status);
	EXPECT_EQ(status, 2);
	EXPECT_NE(unknown.find("leshper: self-insert: no such verb"), std::string::npos) << unknown;
	(void)run_for_stderr("leshper", status);
	EXPECT_EQ(status, 2);
	(void)run_for_stderr("leshper accept-line reset-prompt", status);
	EXPECT_EQ(status, 2);
	// The underscore spelling is the registry's, not a verb: v1 is exactly two.
	(void)run_for_stderr("leshper accept_line", status);
	EXPECT_EQ(status, 2);
	lesh::tl::small_string text;
	std::size_t cursor = 0;
	(void)console.end(text, cursor);
	EXPECT_TRUE(taken(console).empty()) << "nothing wrong was queued";
}

TEST(UiEditorVariablesWithoutAnEditor, TheyAreOrdinaryVariables) {
	// No console is no line editor: a script's own `BUFFER` is its own.
	lesh::tl::buffer_pool pool{1024 * 64};
	const std::string source = "BUFFER=mine; CURSOR=abc";
	lesh::runtime::shell_state state;
	lesh::runtime::tree_walking_executor ex{pool, state};
	ASSERT_EQ(ex.run_input(source), 0);
	std::string_view value;
	ASSERT_TRUE(state.lookup("BUFFER", value));
	EXPECT_EQ(value, "mine");
	ASSERT_TRUE(state.lookup("CURSOR", value));
	EXPECT_EQ(value, "abc");
}

// ===========================================================================
// `bind -a` and `bind -r` (#256)
// ===========================================================================

namespace {

std::vector<std::string> lines_of(const std::string& text) {
	std::vector<std::string> lines;
	std::istringstream in{text};
	for (std::string one; std::getline(in, one);)
		lines.push_back(one);
	return lines;
}

} // namespace

TEST(UiBindActions, MinusAWritesEveryActionNameOncePerLineSorted) {
	// zsh's `zle -la`, bash's `bind -l`, fish's `bind --function-names`.
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};

	const bind_run ran = run_bind({"bind", "-a"});
	EXPECT_EQ(ran.status, 0);
	const std::vector<std::string> names = lines_of(ran.output);
	EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
	EXPECT_EQ(std::adjacent_find(names.begin(), names.end()), names.end());
	EXPECT_EQ(names.size(), context.actions().actions.size());
	for (const char* one : {"self_insert", "up_line_or_history", "up_line", "down_line",
	                        "previous_history", "vi_line_up"})
		EXPECT_NE(std::find(names.begin(), names.end(), one), names.end()) << one;
}

TEST(UiBindActions, AFunctionBoundWithMinusXListsAsTheFunctionsName) {
	// The name the user typed, as `bind`'s listing prints `-x KEYS FUNCTION`,
	// and once however many keys run it.
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "-x", "<C-t>", "atuin-search"}).status, 0);
	ASSERT_EQ(run_bind({"bind", "-x", "<C-g>", "atuin-search"}).status, 0);

	const std::vector<std::string> names = lines_of(run_bind({"bind", "-a"}).output);
	EXPECT_EQ(std::count(names.begin(), names.end(), "atuin-search"), 1);
	EXPECT_EQ(std::find(names.begin(), names.end(), "function_atuin_search"), names.end());
	EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
}

TEST(UiBindActions, MinusATakesNoOperandsAndNoOtherVerb) {
	state s;
	const console_guard guard{context_of(s)};
	EXPECT_EQ(run_bind({"bind", "-a", "extra"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-a", "-l"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-a", "-r", "<C-a>"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-a", "-N", "map"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-a", "-x", "<C-t>", "f"}).status, 2);
	// Actions belong to no keymap, so naming one is a mistake worth saying.
	EXPECT_EQ(run_bind({"bind", "-a", "-m", "emacs"}).status, 2);

	g_test_console = nullptr;
	const bind_run ran = run_bind({"bind", "-a"});
	EXPECT_EQ(ran.status, 1);
	EXPECT_NE(ran.output.find("no line editor"), std::string::npos);
}

TEST(UiBindUnbind, MinusRRemovesTheBindingAndTheListingForgetsIt) {
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_NE(run_bind({"bind"}).output.find("<C-a> beginning_of_line\n"), std::string::npos);

	const bind_run ran = run_bind({"bind", "-r", "<C-a>"});
	EXPECT_EQ(ran.status, 0);
	EXPECT_TRUE(ran.output.empty());
	EXPECT_EQ(run_bind({"bind", "<C-a>"}).status, 1);
	EXPECT_EQ(run_bind({"bind"}).output.find("<C-a> "), std::string::npos);

	// And the key is unbound: Ctrl-A is no printable, so it does nothing at all.
	type(s, "echo");
	press(s, static_cast<char32_t>(0x01));
	EXPECT_EQ(std::string(s.buffer.text()), "echo");
	EXPECT_EQ(cursor_of(s), 4u);
}

TEST(UiBindUnbind, AnUnboundPrintableInEmacsFallsThroughToSelfInsert) {
	// emacs binds no printable itself; they type through the `self_insert` floor
	// under every non-opaque keymap. Unbinding one returns it to that floor -
	// where zsh's emacs map, which binds every printable, leaves it
	// `undefined-key`.
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "q", "end_of_line"}).status, 0);
	type(s, "ab");
	press(s, named_key::home);
	press(s, U'q');
	EXPECT_EQ(std::string(s.buffer.text()), "ab");
	EXPECT_EQ(cursor_of(s), 2u);

	ASSERT_EQ(run_bind({"bind", "-r", "q"}).status, 0);
	press(s, U'q');
	EXPECT_EQ(std::string(s.buffer.text()), "abq");
}

TEST(UiBindUnbind, MinusMUnbindsInThatKeymapOnly) {
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "-m", "vi_command", "-r", "x"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "-m", "vi_command", "x"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "-m", "vi_visual", "x"}).output, "x vi_visual_delete\n");

	// vi command mode is opaque with no default: an unbound `x` is swallowed.
	type(s, "abc");
	s.keymaps.set_mode(keymap_registry::vi_command);
	s.cursor = position::from_byte_offset(1);
	press(s, U'x');
	EXPECT_EQ(std::string(s.buffer.text()), "abc");
}

TEST(UiBindUnbind, UnbindingAPrefixKeepsTheLongerBindings) {
	// zsh 5.9: `bindkey '^Y' yank; bindkey '^Y^Y' kill-line; bindkey -r '^Y'`
	// leaves `^Y^Y` bound. Only the exact sequence goes.
	state s;
	const console_guard guard{context_of(s)};
	ASSERT_EQ(run_bind({"bind", "<C-x>", "undo"}).status, 0);
	ASSERT_EQ(run_bind({"bind", "<C-x><C-e>", "end_of_line"}).status, 0);
	ASSERT_EQ(run_bind({"bind", "-r", "<C-x>"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "<C-x>"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "<C-x><C-e>"}).output, "<C-x><C-e> end_of_line\n");

	type(s, "ab");
	press(s, named_key::home);
	press(s, static_cast<char32_t>(0x18));   // Ctrl-X: still a prefix, so it holds
	press(s, static_cast<char32_t>(0x05));   // Ctrl-E
	EXPECT_EQ(cursor_of(s), 2u);
}

TEST(UiBindUnbind, AKeyThatIsNotBoundIsNotAnErrorAndSeveralMayBeNamed) {
	// zsh's `bindkey -r`, bash's `bind -r` and fish's `bind -e` all answer 0 for
	// a sequence nothing binds; zsh and fish take several.
	state s;
	const console_guard guard{context_of(s)};
	EXPECT_EQ(run_bind({"bind", "-r", "<C-q>"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "-r", "<C-a>", "<C-e>"}).status, 0);
	EXPECT_EQ(run_bind({"bind", "<C-a>"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "<C-e>"}).status, 1);
}

TEST(UiBindUnbind, ARefusedMinusRIsAUsageErrorAndAWrongNameIsNot) {
	state s;
	const console_guard guard{context_of(s)};
	// No sequence: zsh says "not enough arguments for -r", bash prints usage.
	EXPECT_EQ(run_bind({"bind", "-r"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-r", "-l"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-r", "-N", "map"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-r", "-x", "<C-t>", "f"}).status, 2);

	const bind_run keymap = run_bind({"bind", "-m", "nonesuch", "-r", "<C-a>"});
	EXPECT_EQ(keymap.status, 1);
	EXPECT_NE(keymap.output.find("nonesuch: no such keymap"), std::string::npos);

	// A bad sequence among good ones is reported and the good ones still go.
	const bind_run mixed = run_bind({"bind", "-r", "<Nonesuch>", "<C-a>"});
	EXPECT_EQ(mixed.status, 1);
	EXPECT_NE(mixed.output.find("<Nonesuch>: not a key sequence"), std::string::npos);
	EXPECT_EQ(run_bind({"bind", "<C-a>"}).status, 1);

	g_test_console = nullptr;
	EXPECT_EQ(run_bind({"bind", "-r", "<C-a>"}).status, 1);
	EXPECT_EQ(run_bind({"bind", "-r"}).status, 2);
}

// ===========================================================================
// zsh's `bindkey` and `zle` (#369), and zle's widget names in `bind` (#298)
// ===========================================================================

namespace {

std::string keys_of(std::string_view text) {
	lesh::tl::small_string bytes;
	lesh::runtime::zle::parse_keys(text, bytes);
	return std::string{bytes.view()};
}

std::string rendered(std::string_view bytes) {
	lesh::tl::small_string out;
	lesh::runtime::zle::render_keys(bytes, out);
	return std::string{out.view()};
}

std::string quoted(std::string_view text) {
	lesh::tl::small_string out;
	lesh::runtime::zle::quote(text, out);
	return std::string{out.view()};
}

// The action `notation` is bound to in `map`, or "" - read off the keymap
// itself, so a test sees what a keypress would find.
std::string bound(editing_context& context, std::string_view map, std::string_view notation) {
	lesh::tl::small_string encoded;
	EXPECT_TRUE(parse_key_notation(notation, encoded)) << notation;
	const keymap* found = context.keymaps().find(map);
	if (found == nullptr)
		return "<no keymap>";
	const auto* action = found->action_for(encoded);
	return action == nullptr ? std::string{} : std::string{action->view()};
}

// A context with the session's actions as well, as a running shell has.
void add_session_actions(editing_context& context) {
	for (const char* const action : lesh::ui::session_action_names)
		(void)lesh_action_register(
			&context.actions(), action,
			[](lesh_editor*, const lesh_invocation*, void*) -> std::int32_t { return LESH_OK; },
			nullptr);
}

} // namespace

TEST(UiBindkeyKeys, ZshKeyStringsAreTheBytesZshReadsThemAs) {
	EXPECT_EQ(keys_of("^R"), "\x12");
	EXPECT_EQ(keys_of("^r"), "\x12");
	EXPECT_EQ(keys_of("^["), "\x1b");
	EXPECT_EQ(keys_of("^?"), "\x7f");
	EXPECT_EQ(keys_of("^@"), std::string(1, '\0'));
	EXPECT_EQ(keys_of("\\e[A"), "\x1b[A");
	EXPECT_EQ(keys_of("\\E"), "\x1b");
	EXPECT_EQ(keys_of("\\C-x\\C-e"), "\x18\x05");
	EXPECT_EQ(keys_of("\\C-?"), "\x7f");
	EXPECT_EQ(keys_of("\\M-a"), "\xe1");
	EXPECT_EQ(keys_of("\\M-\\C-a"), "\x81");
	EXPECT_EQ(keys_of("\\033[3~"), "\x1b[3~");
	EXPECT_EQ(keys_of("\\x41\\101"), "AA");
	EXPECT_EQ(keys_of("\\u00e9"), "\xc3\xa9");
	EXPECT_EQ(keys_of("\\n\\t\\r"), "\n\t\r");
	EXPECT_EQ(keys_of("\\q"), "q");
	EXPECT_EQ(keys_of("\\C"), "C");
	// A trailing `^` or `\` is itself, and nothing at all is nothing.
	EXPECT_EQ(keys_of("a^"), "a^");
	EXPECT_EQ(keys_of("a\\"), "a\\");
	EXPECT_EQ(keys_of(""), "");
}

TEST(UiBindkeyKeys, TheListingWritesBytesAsZshDoes) {
	EXPECT_EQ(rendered("\x12"), "^R");
	EXPECT_EQ(rendered("\x1b[A"), "^[[A");
	EXPECT_EQ(rendered("\x7f"), "^?");
	EXPECT_EQ(rendered("\xe1"), "\\M-a");
	EXPECT_EQ(rendered("\xc3\xa9"), "\\M-C\\M-)");
	EXPECT_EQ(rendered("\\"), "\\\\");
	EXPECT_EQ(rendered("^"), "\\^");
	// zsh 5.9's quoting, measured: a backslash is doubled only where double
	// quotes would read it.
	EXPECT_EQ(quoted("^R"), "\"^R\"");
	EXPECT_EQ(quoted("\\\\"), "\"\\\\\\\\\"");
	EXPECT_EQ(quoted("\\^"), "\"\\^\"");
	EXPECT_EQ(quoted("\\M-\\\\"), "\"\\M-\\\\\\\\\"");
	EXPECT_EQ(quoted("a\"b$c`"), "\"a\\\"b\\$c\\`\"");
	// And every byte round-trips through the two.
	for (int c = 1; c < 256; ++c) {
		const std::string one(1, static_cast<char>(c));
		EXPECT_EQ(keys_of(rendered(one)), one) << c;
	}
}

TEST(UiBindkeyWidgets, EveryMappedWidgetNamesAnActionLeshHas) {
	state s;
	editing_context& context = context_of(s);
	add_session_actions(context);
	using lesh::runtime::zle::family;
	for (const family in : {family::line, family::isearch, family::menu}) {
		const lesh::runtime::zle::widget_row* rows = nullptr;
		const std::size_t count = lesh::runtime::zle::widget_rows(in, rows);
		ASSERT_GT(count, 0u);
		for (std::size_t i = 0; i < count; ++i) {
			std::int32_t exists = 0;
			const std::string action{rows[i].action};
			ASSERT_EQ(lesh_action_exists(&context.actions(), action.c_str(), &exists), LESH_OK);
			EXPECT_NE(exists, 0) << rows[i].widget << " -> " << rows[i].action;
			// And each is a name zsh ships, or zsh-autosuggestions'.
			EXPECT_EQ(lesh::runtime::zle::widget(rows[i].widget, in).what,
			          lesh::runtime::zle::widget_answer::kind::mapped);
			const std::string_view* known = nullptr;
			const std::size_t known_count = lesh::runtime::zle::known_widgets(known);
			EXPECT_TRUE(std::binary_search(known, known + known_count, rows[i].widget))
				<< rows[i].widget;
		}
	}
}

TEST(UiBindkeyWidgets, ANameIsMappedUnmappedUnknownOrAnUnbind) {
	using lesh::runtime::zle::family;
	using kind = lesh::runtime::zle::widget_answer::kind;
	const auto what = [](std::string_view name, family in = family::line) {
		return lesh::runtime::zle::widget(name, in);
	};
	EXPECT_EQ(what("backward-kill-word").action, "delete_backward_word");
	EXPECT_EQ(what(".backward-kill-word").action, "delete_backward_word");
	EXPECT_EQ(what("history-incremental-search-backward").action, "history_search");
	EXPECT_EQ(what("accept-line").action, "accept_line");
	EXPECT_EQ(what("accept-line", family::isearch).action, "picker_accept_line");
	EXPECT_EQ(what("accept-line", family::menu).action, "pager_accept");
	EXPECT_EQ(what("kill-word").action, "kill_word");
	EXPECT_EQ(what("up-line-or-beginning-search").action, "up_line_or_beginning_search");
	EXPECT_EQ(what("edit-command-line").action, "edit_command_line");
	EXPECT_EQ(what("quoted-insert").what, kind::unmapped);
	EXPECT_EQ(what("fzf-history-widget").what, kind::unknown);
	EXPECT_EQ(what("undefined-key").what, kind::unbind);
	// The listing's name for an action is the first row that maps to it.
	EXPECT_EQ(lesh::runtime::zle::widget_for("history_search", family::line),
	          "history-incremental-search-backward");
	EXPECT_EQ(lesh::runtime::zle::widget_for("complete_word", family::line),
	          "expand-or-complete");
	EXPECT_EQ(lesh::runtime::zle::widget_for("dismiss_overlay", family::line), "");
}

// #488: the widget a key of an action runs, and back.
TEST(UiBindkey, AnActionsKeyHasOneWidgetOfZshsToRun) {
	using lesh::runtime::zle::key_widget_of;
	EXPECT_EQ(key_widget_of("delete_backward_char").plain, "backward-delete-char");
	EXPECT_EQ(key_widget_of("delete_backward_char").vi, "vi-backward-delete-char");
	EXPECT_EQ(key_widget_of("forward_char").plain, "forward-char");
	EXPECT_EQ(key_widget_of("self_insert").vi, "self-insert");
	EXPECT_EQ(key_widget_of("dismiss_overlay").plain, "");
	EXPECT_EQ(key_widget_of("widget_mine").plain, "");
	std::string_view found[8];
	for (const std::string_view name :
	     {"self-insert", "vi-yank", "vi-delete", "accept-line", "vi-put-after", "up-history",
	      "backward-delete-char", "vi-backward-delete-char", "expand-or-complete"}) {
		const std::size_t count = lesh::runtime::zle::actions_of(name, found);
		ASSERT_GE(count, 1u) << name;
		// `vi-yank` is two actions here: with an operator's motion, and over a region.
		for (std::size_t i = 0; i < count; ++i)
			EXPECT_TRUE(key_widget_of(found[i]).plain == name || key_widget_of(found[i]).vi == name)
				<< name << ' ' << found[i];
	}
	EXPECT_EQ(lesh::runtime::zle::actions_of("no-such-widget", found), 0u);
}

TEST(UiBindkey, AZshWidgetBindsTheLeshActionAtBindTime) {
	state s;
	editing_context& context = context_of(s);
	add_session_actions(context);
	const console_guard guard{context};

	EXPECT_EQ(run_bind({"bindkey", "^G", "backward-kill-word"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-g>"), "delete_backward_word");
	// Both cursor-key spellings are the one decoded key.
	EXPECT_EQ(run_bind({"bindkey", "^[[A", "up-history"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<Up>"), "previous_history");
	EXPECT_EQ(run_bind({"bindkey", "\\eOB", "down-history"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<Down>"), "next_history");
	// `\M-x` is Alt, a sequence is a sequence, `^?` is DEL.
	EXPECT_EQ(run_bind({"bindkey", "\\M-x", "undo"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<A-x>"), "undo");
	EXPECT_EQ(run_bind({"bindkey", "^X^U", "undo"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-x><C-u>"), "undo");
	EXPECT_EQ(run_bind({"bindkey", "^?", "backward-kill-word"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<BS>"), "delete_backward_word");

	// The keymaps by zsh's names, and `-a`.
	EXPECT_EQ(run_bind({"bindkey", "-M", "viins", "^G", "accept-line"}).status, 0);
	EXPECT_EQ(bound(context, "vi_insert", "<C-g>"), "accept_line");
	EXPECT_EQ(run_bind({"bindkey", "-a", "H", "vi-beginning-of-line"}).status, 0);
	EXPECT_EQ(bound(context, "vi_command", "H"), "beginning_of_line");
	EXPECT_EQ(run_bind({"bindkey", "-M", "isearch", "^G", "send-break"}).status, 0);
	EXPECT_EQ(bound(context, "history", "<C-g>"), "picker_cancel")
		<< "isearch is Ctrl-R's keymap, the history panel's (ADR-0023 step 4)";

	// `undefined-key` and `-r` both unbind.
	EXPECT_EQ(run_bind({"bindkey", "^G", "undefined-key"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-g>"), "");
	EXPECT_EQ(run_bind({"bindkey", "-r", "^X^U"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-x><C-u>"), "");
}

TEST(UiBindkey, AWidgetLeshLacksIsRefusedAndTheKeyKeepsItsBinding) {
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};
	const bind_run ran = run_bind({"bindkey", "^W", "quoted-insert"});
	EXPECT_EQ(ran.status, 1);
	EXPECT_NE(ran.output.find("quoted-insert: no lesh equivalent"), std::string::npos)
		<< ran.output;
	EXPECT_EQ(bound(context, "emacs", "<C-w>"), "delete_backward_word");

	const bind_run keymap = run_bind({"bindkey", "-M", "command", "x", "undo"});
	EXPECT_EQ(keymap.status, 1);
	EXPECT_NE(keymap.output.find("no such keymap `command'"), std::string::npos);
}

TEST(UiBindkey, AnUnknownNameBindsAndZleMinusNDefinesItLater) {
	state s;
	editing_context& context = context_of(s);
	leshper_binding_console console{context};
	g_test_console = &console;

	// Bound first, as zsh allows: a widget nothing defined yet.
	EXPECT_EQ(run_bind({"bindkey", "^T", "my-widget"}).status, 0);
	const std::string action = bound(context, "emacs", "<C-t>");
	EXPECT_EQ(action, "widget_my_widget");
	EXPECT_FALSE(console.widget_defined("my-widget"));
	EXPECT_EQ(run_bind({"bindkey", "^T"}).output, "\"^T\" my-widget\n");

	// `zle -N` defines it; the key already bound is the key that runs it.
	EXPECT_EQ(run_bind({"zle", "-N", "my-widget", "my_function"}).status, 0);
	EXPECT_TRUE(console.widget_defined("my-widget"));
	EXPECT_EQ(bound(context, "emacs", "<C-t>"), action);
	EXPECT_EQ(run_bind({"zle", "-l"}).output, "my-widget (my_function)\n");
	EXPECT_EQ(run_bind({"zle", "-lL"}).output, "zle -N my-widget my_function\n");

	// A defined widget binds by its name too, and lists by it.
	EXPECT_EQ(run_bind({"bindkey", "^X^T", "my-widget"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-x><C-t>"), action);

	// Outside a widget, `zle WIDGET` is zsh's error.
	const bind_run outside = run_bind({"zle", "accept-line"});
	EXPECT_EQ(outside.status, 1);
	EXPECT_NE(outside.output.find("widgets can only be called when ZLE is active"),
	          std::string::npos);
	g_test_console = nullptr;
}

TEST(UiBindkey, ListsInZshsFormat) {
	state s;
	editing_context& context = context_of(s);
	add_session_actions(context);
	const console_guard guard{context};

	EXPECT_EQ(run_bind({"bindkey", "^R"}).output, "\"^R\" history-incremental-search-backward\n");
	EXPECT_EQ(run_bind({"bindkey", "-L", "^R"}).output,
	          "bindkey \"^R\" history-incremental-search-backward\n");
	EXPECT_EQ(run_bind({"bindkey", "^Q"}).output, "\"^Q\" undefined-key\n");
	// An unbound printable types itself in a keymap that types.
	EXPECT_EQ(run_bind({"bindkey", "x"}).output, "\"x\" self-insert\n");
	EXPECT_EQ(run_bind({"bindkey", "-a", "x"}).output, "\"x\" vi-delete-char\n");
	// vi's digits are one range, as in zsh's listing, and -a is printed.
	const bind_run vicmd = run_bind({"bindkey", "-L", "-M", "vicmd"});
	EXPECT_NE(vicmd.output.find("bindkey -R -a \"1\"-\"9\" digit-argument\n"), std::string::npos)
		<< vicmd.output;
	// A string lists as one.
	EXPECT_EQ(run_bind({"bindkey", "-s", "^Xh", "echo hi\\n"}).status, 0);
	EXPECT_EQ(run_bind({"bindkey", "-L", "^Xh"}).output, "bindkey -s \"^Xh\" \"echo hi^J\"\n");
	// The keymaps, with `main` as the link it is.
	const bind_run maps = run_bind({"bindkey", "-lL", "main", "isearch"});
	EXPECT_EQ(maps.output, "bindkey -A emacs main\nbindkey -N isearch\n");
}

TEST(UiBind, AcceptsZleWidgetNamesAsAliasesOfItsActions) {
	// #298: a zshrc's widget names carry over to `bind` too.
	state s;
	editing_context& context = context_of(s);
	const console_guard guard{context};
	EXPECT_EQ(run_bind({"bind", "<C-g>", "backward-kill-word"}).status, 0);
	EXPECT_EQ(bound(context, "emacs", "<C-g>"), "delete_backward_word");
	EXPECT_EQ(run_bind({"bind", "-m", "picker", "<C-t>", "send-break"}).status, 0);
	EXPECT_EQ(bound(context, "picker", "<C-t>"), "picker_cancel");
	const bind_run lacking = run_bind({"bind", "<C-g>", "copy-prev-word"});
	EXPECT_EQ(lacking.status, 1);
	EXPECT_NE(lacking.output.find("copy-prev-word: no lesh equivalent"), std::string::npos);
	EXPECT_EQ(bound(context, "emacs", "<C-g>"), "delete_backward_word");
}

// #418: zsh's url-quote-magic and bracketed-paste-magic, natively. Each line is
// what zsh 5.9 has in $BUFFER for the same keys.
TEST(UiBindkey, UrlQuoteMagicEscapesWhatIsTypedInAUrl) {
	state s;
	lesh::runtime::shell_state shell;
	leshper_binding_console console{context_of(s)};
	console.read_shell(shell);
	g_test_console = &console;
	const auto typed = [&](std::string_view keys) {
		(void)step(s, set_buffer{s.gen, {}, 0});
		type(s, keys);
		return std::string{s.buffer.text()};
	};
	const auto pasted = [&](std::string_view before, std::string_view text) {
		(void)typed(before);
		(void)step(s, paste_event{lesh::tl::small_string{text}});
		return std::string{s.buffer.text()};
	};
	EXPECT_EQ(typed("echo http://x/?a&b"), "echo http://x/?a&b");
	EXPECT_EQ(pasted("echo ", "http://x/?a&b"), "echo http://x/?a&b");

	EXPECT_EQ(run_bind({"zle", "-N", "self-insert", "url-quote-magic"}).status, 0);
	for (const auto& [keys, line] : std::vector<std::pair<std::string_view, std::string_view>>{
	         {"echo http://a.b/c?d=e&f=g*h[1]#x", "echo http://a.b/c\\?d\\=e\\&f\\=g\\*h\\[1\\]\\#x"},
	         {"echo https://a.b/(x){y,z}^~|;<>!=q", "echo https://a.b/\\(x\\)\\{y,z\\}\\^\\~\\|\\;\\<\\>\\!\\=q"},
	         {"echo ftp://x/?", "echo ftp://x/\\?"},
	         {"echo file://x/?", "echo file://x/?"},
	         {"echo gopher://x/?", "echo gopher://x/?"},
	         {"echo foo?&", "echo foo?&"},
	         {"echo http?", "echo http?"},
	         {"echo HTTP://x/?", "echo HTTP://x/?"},
	         {"echo x=http://x/?", "echo x=http://x/?"},
	         {"a|http://x/?", "a|http://x/\\?"},
	         {"{http://x/?", "{http://x/\\?"},
	         {"echo \"http://x/?a&", "echo \"http://x/?a&"},
	         {"echo 'a b' http://x/?", "echo 'a b' http://x/\\?"},
	         {"echo http://x/'?'?", "echo http://x/'?'\\?"},
	         {"echo http://x/\\??", "echo http://x/\\?\\?"},
	         {"echo http://x/\\\\?", "echo http://x/\\\\\\?"},
	         {"echo $(echo http://x/?", "echo $(echo http://x/?"},
	         {"echo $(echo (a) b) http://x/?", "echo $(echo (a) b) http://x/\\?"},
	         {"noglob curl ftp://x/?a&b", "noglob curl ftp://x/?a\\&b"},
	         {"noglob curl http://x/?a&b", "noglob curl http://x/\\?a\\&b"}})
		EXPECT_EQ(typed(keys), line);
	// A paste is literal until its own widget is asked for.
	EXPECT_EQ(pasted("echo ", "http://x/?a&b"), "echo http://x/?a&b");

	EXPECT_EQ(run_bind({"zle", "-N", "bracketed-paste", "bracketed-paste-magic"}).status, 0);
	EXPECT_EQ(pasted("echo ", "http://x/?a&b 'http://x/?' http://y/?c\nls ?"),
	          "echo http://x/\\?a\\&b 'http://x/?' http://y/\\?c\nls ?");
	EXPECT_EQ(pasted("echo ", "ls *.c; rm ?"), "echo ls *.c; rm ?");
	(void)run_bind({"bind", "<C-t>", "undo"});
	press(s, U'\x14');   // one undo entry
	EXPECT_EQ(std::string(s.buffer.text()), "echo ");

	EXPECT_EQ(run_bind({"zle", "-N", "bracketed-paste", "bracketed-paste-url-magic"}).status, 0);
	EXPECT_EQ(pasted("echo ", "http://x/?a&b"), "echo 'http://x/?a&b'");
	EXPECT_EQ(pasted("echo ", "see http://x/?a"), "echo see http://x/?a");

	// Another widget, or none, is the plain key again.
	EXPECT_EQ(run_bind({"zle", "-D", "bracketed-paste", "self-insert"}).status, 0);
	EXPECT_EQ(typed("echo http://x/?"), "echo http://x/?");
	EXPECT_EQ(pasted("echo ", "http://x/?a&b"), "echo http://x/?a&b");
	g_test_console = nullptr;
}
