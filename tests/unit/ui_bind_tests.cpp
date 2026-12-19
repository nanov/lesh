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
	          "emacs\npager\npicker\nvi_command\nvi_find_char\nvi_insert\n"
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

	// Usage errors: status 2, the answer every other builtin gives for a command
	// line that is not the shape the utility accepts.
	EXPECT_EQ(run_bind({"bind", "-z"}).status, 2);
	EXPECT_EQ(run_bind({"bind", "-m"}).status, 2);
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

TEST_F(UiEditorVariables, NotACursorIsRefusedInTheShellsVoice) {
	console.begin("abc", 1);
	int status = 0;
	const std::string err = run_for_stderr("CURSOR=abc", status);
	EXPECT_NE(status, 0);
	EXPECT_NE(err.find("CURSOR: not a number"), std::string::npos) << err;
	EXPECT_EQ(value_of("CURSOR"), "1");
}

TEST_F(UiEditorVariables, OutsideABoundFunctionTheyAreUnsetAndWritesAreRefused) {
	ASSERT_EQ(run("r=${BUFFER-unset}:${LBUFFER-unset}:${RBUFFER-unset}:${CURSOR-unset}"), 0);
	EXPECT_EQ(value_of("r"), "unset:unset:unset:unset");

	int status = 0;
	const std::string err = run_for_stderr("BUFFER=x", status);
	EXPECT_NE(status, 0);
	EXPECT_NE(err.find("BUFFER: not editing"), std::string::npos) << err;
	EXPECT_EQ(err.find("read only"), std::string::npos) << err;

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
