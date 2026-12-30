#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "leshper/pager.h"
#include "leshper/registry.h"
#include "ui/shell_knowledge.h"
#include "leshper/state.h"
#include "runtime/shell_state.h"
#include "leshtl/arena.h"
#include "ui/shell_state_knowledge.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace lesh::leshper;
using namespace lesh::ui;

// The v1 completer (#139, #137, spec §6.9): three sources, synchronously, on the
// loop thread.
//
// FOUR LAYERS, each tested against the one below rather than a mock of it:
//
//   `classify_token` - what the completer makes of the place the cursor stands
//   at, which `line_context` says. A function of (buffer, cursor), so a case is
//   one line and there are many.
//
//   `shell_completer` - the trio, over a FAKE `shell_knowledge` (what a shell
//   would answer) and a FAKE `directory_reader` (what a filesystem would). Since
//   #151 the completer holds the knowledge DIRECTLY and calls `enumerate` on the
//   loop thread, so the fake is the same shape the wiring site's adapter is and
//   there is no round trip left to stand in for. Faking the
//   filesystem is what makes the path rules testable without a temporary
//   directory per case; the real `posix_directory_reader` gets its own test
//   against a real directory, because that is the only place `d_type` and
//   `stat` can disagree.
//
//   `shell_state_knowledge::enumerate` - the ui layer's adapter, over a REAL
//   `shell_state` with real aliases, functions and a real `PATH`. It is the one
//   join between the completer and the shell and faking it here would leave it
//   unchecked.
//
//   The `complete` ACTION and the ABI verbs under it, dispatched by name through
//   `loop_harness` exactly as the loop dispatches them. Nothing here calls into
//   builtin_actions.cpp directly, because there is no other entry point.
//
// WHAT IS NOT HERE: the pager (#138), the keymap binding for Tab (#141), and any
// concurrency. There is no enumeration round trip left to cover (#151 deleted
// the slot); the rule that makes the direct read legal is asserted where it can
// fail, in ui_command_kind_tests.cpp.

namespace {

// A `shell_knowledge` that is a map, which is what a test has. It counts its
// calls, because "one read per Tab per domain" is a claim about how often this
// gets asked.
//
// `classify` and `path` are the other half of the interface and no completer
// asks them; they answer honestly rather than aborting, so that this fake is a
// whole `shell_knowledge` and not a `name_source` wearing its name.
class fake_names final : public shell_knowledge {
public:
	void define(name_domain which, std::vector<std::string> names) {
		_tables.insert_or_assign(static_cast<int>(which), std::move(names));
	}

	[[nodiscard]] command_kind classify(std::string_view) const override {
		return command_kind::unknown;
	}

	[[nodiscard]] bool path(std::string_view&) const override { return false; }

	void enumerate(name_domain which, lesh::tl::vector<lesh::tl::small_string>& into) const override {
		asked.push_back(which);
		const auto found = _tables.find(static_cast<int>(which));
		if (found == _tables.end())
			return;   // a shell with an empty table is not a shell with none
		for (const std::string& one : found->second)
			into.emplace_back(one);
	}

	mutable std::vector<name_domain> asked;

private:
	std::map<int, std::vector<std::string>> _tables;
};

// A `directory_reader` that is a map from path to entries.
class fake_directories final : public directory_reader {
public:
	void file(std::string where, std::string name, bool executable = false) {
		entry one;
		one.name.assign(name);
		one.executable = executable;
		_tree[std::move(where)].push_back(std::move(one));
	}
	void directory(std::string where, std::string name) {
		entry one;
		one.name.assign(name);
		one.directory = true;
		_tree[std::move(where)].push_back(std::move(one));
	}
	void symlink(std::string where, std::string name) {
		entry one;
		one.name.assign(name);
		one.symlink = true;
		_tree[std::move(where)].push_back(std::move(one));
	}

	bool read(std::string_view path, lesh::tl::vector<entry>& into) const override {
		visited.emplace_back(path);
		const auto found = _tree.find(std::string{path});
		if (found == _tree.end())
			return false;
		into.insert(into.end(), found->second.begin(), found->second.end());
		return true;
	}

	mutable std::vector<std::string> visited;

private:
	std::map<std::string, std::vector<entry>> _tree;
};

struct complete_fixture {
	fake_names names;
	fake_directories directories;
	// "No shell attached" is a NULL KNOWLEDGE since #151, where it used to be a
	// `name_source` that answered false. Same meaning, one fewer way to say it.
	bool attached = true;

	[[nodiscard]] completion_result run(std::string_view buffer, std::size_t cursor) {
		const shell_completer completer{attached ? &names : nullptr, directories};
		completion_result result;
		completer.complete(completion_query{buffer, cursor}, result);
		return result;
	}

	[[nodiscard]] completion_result run(std::string_view buffer) {
		return run(buffer, buffer.size());
	}

	[[nodiscard]] static std::vector<std::string> texts(const completion_result& result) {
		std::vector<std::string> out;
		out.reserve(result.candidates.size());
		for (const candidate& one : result.candidates)
			out.push_back(one.text);
		return out;
	}
};

// The action-side fixture: a registry with the built-ins, a completer wired onto
// it, and the harness the loop dispatches through.
struct action_fixture {
	fake_names names;
	fake_directories directories;
	registry reg;
	loop_harness loop{reg};
	shell_completer completer{&names, directories};
	// THE ONE DOOR (#168 Phase B). `reg.completion` was a `completer*`; the
	// completer is behind `leshper::host` now, with the shell's tables, and
	// `lesh_complete` raises a `want_completion` the host carries out where it
	// stands.
	editor_host host{&names, &completer};
	// "No completer wired up", for the tests that need it: a host with a null
	// completer, which is what a leshper embedded with no completion sources has.
	editor_host completerless{&names};

	action_fixture() {
		register_builtin_actions(reg);
		register_pager_actions(reg);
		reg.host = &host;
	}

	[[nodiscard]] static lesh::leshper::state line(std::string_view text) {
		lesh::leshper::state s;
		if (!text.empty())
			s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), text);
		s.cursor = s.buffer.end_position();
		s.gen.bump();
		return s;
	}

	// One Tab press, dispatched by name.
	action_result tab(lesh::leshper::state& s) {
		return loop.invoke(s, "complete_word", invocation{});
	}
};

token_under_cursor token_at(std::string_view buffer, std::size_t cursor) {
	static line_context lines;
	return classify_token(buffer, cursor, lines.at(buffer, cursor).facts);
}

std::filesystem::path repository_root() {
	std::filesystem::path here{__FILE__};
	return here.parent_path().parent_path().parent_path();   // tests/unit/<this>
}

} // namespace

// ---------------------------------------------------------------------------
// The token under the cursor
// ---------------------------------------------------------------------------

TEST(UiCompleteToken, AnEmptyLineIsCommandPosition) {
	const token_under_cursor found = token_at("", 0);
	EXPECT_EQ(found.source, completion_source::command);
	EXPECT_EQ(found.from, 0u);
}

TEST(UiCompleteToken, TheFirstWordIsACommandName) {
	const token_under_cursor found = token_at("gre", 3);
	EXPECT_EQ(found.source, completion_source::command);
	EXPECT_EQ(found.from, 0u);
}

TEST(UiCompleteToken, TheSecondWordIsAPath) {
	const token_under_cursor found = token_at("grep fo", 7);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.from, 5u);
	EXPECT_EQ(found.directory, "");
}

TEST(UiCompleteToken, AFreshWordAfterABlankIsStillAnArgument) {
	const token_under_cursor found = token_at("grep ", 5);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.from, 5u);
}

TEST(UiCompleteToken, EveryCommandOpenerRestoresCommandPosition) {
	for (const std::string_view line : {"ls |", "ls ||", "ls &&", "ls;", "ls &", "ls\n",
	                                    "(ls;", "ls;;", "cat $(", "cat \"$("}) {
		const token_under_cursor found = token_at(line, line.size());
		EXPECT_EQ(found.source, completion_source::command) << line;
		EXPECT_EQ(found.from, line.size()) << line;
	}
}

TEST(UiCompleteToken, AWordRightAfterAPipeIsACommandName) {
	const token_under_cursor found = token_at("ls | gre", 8);
	EXPECT_EQ(found.source, completion_source::command);
	EXPECT_EQ(found.from, 5u);
}

// POSIX 2.10.2: an assignment PRECEDES command position, it does not end it.
TEST(UiCompleteToken, AnAssignmentDoesNotEndCommandPosition) {
	const token_under_cursor found = token_at("FOO=bar gre", 11);
	EXPECT_EQ(found.source, completion_source::command);
	EXPECT_EQ(found.from, 8u);
}

TEST(UiCompleteToken, AWordThatIsAnAssignmentIsNotItselfACommandName) {
	// The cursor is inside `FOO=ba`, which is not a name to look up in a table.
	const token_under_cursor found = token_at("FOO=ba", 6);
	EXPECT_EQ(found.source, completion_source::path);
}

TEST(UiCompleteToken, ARedirectionTargetIsAPathAndDoesNotEndCommandPosition) {
	const token_under_cursor target = token_at("> ou", 4);
	EXPECT_EQ(target.source, completion_source::path);
	// The command name after the redirection is still a command name.
	const token_under_cursor after = token_at("> out gre", 9);
	EXPECT_EQ(after.source, completion_source::command);
}

// POSIX 2.9.1.1: a command name containing a slash is a pathname.
TEST(UiCompleteToken, ACommandNameWithASlashIsAPath) {
	const token_under_cursor found = token_at("./bi", 4);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.directory, "./");
	EXPECT_EQ(found.from, 2u);
}

TEST(UiCompleteToken, TheDirectoryPartStopsAtTheLastSlash) {
	const token_under_cursor found = token_at("cat /usr/loc", 12);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.directory, "/usr/");
	EXPECT_EQ(found.from, 9u);
}

TEST(UiCompleteToken, ATildeIsKeptOutOfTheReplacedRange) {
	const token_under_cursor found = token_at("cat ~/Doc", 9);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.directory, "~/");
	EXPECT_EQ(found.from, 6u);
}

TEST(UiCompleteToken, ADollarTailIsAVariable) {
	const token_under_cursor found = token_at("echo $HO", 8);
	EXPECT_EQ(found.source, completion_source::variable);
	EXPECT_EQ(found.from, 6u);   // past the `$`, so the `$` stays in the buffer
}

TEST(UiCompleteToken, ABracedDollarTailIsAVariable) {
	const token_under_cursor found = token_at("echo ${HO", 9);
	EXPECT_EQ(found.source, completion_source::variable);
	EXPECT_EQ(found.from, 7u);
}

TEST(UiCompleteToken, ABareDollarOffersEveryVariable) {
	const token_under_cursor found = token_at("echo $", 6);
	EXPECT_EQ(found.source, completion_source::variable);
	EXPECT_EQ(found.from, 6u);
}

TEST(UiCompleteToken, ADollarInsideAWordStillCompletesTheVariable) {
	const token_under_cursor found = token_at("echo abc$HO", 11);
	EXPECT_EQ(found.source, completion_source::variable);
	EXPECT_EQ(found.from, 9u);
}

TEST(UiCompleteToken, ANameWithLettersBeyondAsciiIsAVariable) {
	// #499
	const token_under_cursor found = token_at("echo $grö", 10);
	EXPECT_EQ(found.source, completion_source::variable);
	EXPECT_EQ(found.from, 6u);
	EXPECT_NE(token_at("echo $a€", 10).source, completion_source::variable);
}

// The no-expander rule, made visible: a prefix whose `$` is not a plain
// parameter cannot be completed, because completing it would mean knowing what
// it expands to.
TEST(UiCompleteToken, APrefixWithAnExpansionThatIsNotANameCompletesNothing) {
	for (const std::string_view line : {"cat ${#fo", "cat $?x"}) {
		const token_under_cursor found = token_at(line, line.size());
		EXPECT_EQ(found.source, completion_source::none) << line;
	}
}

// The inside of a `$( )` is a line of its own.
TEST(UiCompleteToken, ACommandSubstitutionIsCompletedInside) {
	const token_under_cursor name = token_at("cat $(ec", 8);
	EXPECT_EQ(name.source, completion_source::command);
	EXPECT_EQ(name.from, 6u);
	const token_under_cursor argument = token_at("cat \"$(echo fo", 14);
	EXPECT_EQ(argument.source, completion_source::path);
	EXPECT_EQ(argument.from, 12u);
	EXPECT_FALSE(argument.in_text);
}

TEST(UiCompleteToken, InsideACommentThereIsNothingToComplete) {
	const token_under_cursor found = token_at("ls # not a com", 14);
	EXPECT_EQ(found.source, completion_source::none);
}

TEST(UiCompleteToken, AnOperatorUnderTheCursorCompletesNothing) {
	// The cursor is INSIDE the `&&`, between its two bytes.
	const token_under_cursor found = token_at("ls && grep", 4);
	EXPECT_EQ(found.source, completion_source::none);
}

TEST(UiCompleteToken, ACursorInsideAWordCompletesWhatIsBehindIt) {
	const token_under_cursor found = token_at("grep foobar", 8);
	EXPECT_EQ(found.source, completion_source::path);
	EXPECT_EQ(found.from, 5u);
}

TEST(UiCompleteToken, ACursorPastTheEndIsClamped) {
	const token_under_cursor found = token_at("gre", 99);
	EXPECT_EQ(found.source, completion_source::command);
	EXPECT_EQ(found.from, 0u);
}

// ---------------------------------------------------------------------------
// Quoting
// ---------------------------------------------------------------------------

TEST(UiCompleteQuoting, OnlyBytesTheShellRereadsDifferentlyNeedIt) {
	EXPECT_FALSE(needs_quoting("plain.txt"));
	EXPECT_FALSE(needs_quoting(""));
	EXPECT_TRUE(needs_quoting("my file"));
	EXPECT_TRUE(needs_quoting("a$b"));
	EXPECT_TRUE(needs_quoting("a*b"));
	// Conditional: special only where a word begins.
	EXPECT_TRUE(needs_quoting("~home"));
	EXPECT_FALSE(needs_quoting("a~b"));
	EXPECT_TRUE(needs_quoting("#hash"));
	EXPECT_FALSE(needs_quoting("a#b"));
}

TEST(UiCompleteQuoting, QuotingIsABackslashPerSpecialByte) {
	lesh::tl::small_string into;
	quote_into("my file.txt", into);
	EXPECT_EQ(into, "my\\ file.txt");
	into.clear();
	quote_into("~x", into);
	EXPECT_EQ(into, "\\~x");
}

// `stash@{0}` (#407): lesh, zsh and bash leave such a pair of braces alone, and
// zsh's `braceccl` does not.
TEST(UiCompleteQuoting, BracesThatNoShellExpandsStayPlain) {
	const auto quoted = [](std::string_view text, bool braceccl = false) {
		lesh::tl::small_string out;
		quote_into(text, out, braceccl);
		EXPECT_EQ(needs_quoting(text, braceccl), std::string_view{out} != text) << text;
		lesh::tl::small_string back;
		unquote_into(out, back);
		EXPECT_EQ(back, text);
		return std::string{std::string_view{out}};
	};
	for (const char* plain : {"stash@{0}", "a{b}c", "a{}", "a{b}{c}", "p/{x}/q", "a{b},c", "a{b}..", "a{-}b",
	                          "a{b.c}"}) {
		EXPECT_EQ(quoted(plain), plain);
		EXPECT_NE(quoted(plain, true), plain);
	}
	EXPECT_EQ(quoted("stash@{0}", true), "stash@\\{0\\}");
	EXPECT_EQ(quoted("my {x}"), "my\\ {x}");
	EXPECT_EQ(quoted("$a{x y}"), "\\$a{x\\ y}");
	EXPECT_EQ(quoted("a{b,c}"), "a\\{b,c\\}");
	EXPECT_EQ(quoted("a{1..3}"), "a\\{1..3\\}");
	EXPECT_EQ(quoted("a{b}{c,d}"), "a\\{b\\}\\{c,d\\}") << "one is enough for all of them";
	for (const char* text : {"{}", "{a}", "a{", "a}", "a}b{", "a{b{c}}", "a{b}}", "a{{b}"})
		EXPECT_NE(quoted(text), text) << text;
}

// #267: a backslash before a newline is a line continuation, so `a\<NL>b` reads
// back as `ab`. zsh's spelling, measured over a pty: `$'...'` around the run of
// control bytes and nothing else.
TEST(UiCompleteQuoting, AControlByteIsQuotedDollarSingleAndTheRestKeepsBackslashes) {
	EXPECT_TRUE(needs_quoting("a\x01" "b"));
	EXPECT_TRUE(needs_quoting("a\x7f"));
	const auto quoted = [](std::string_view text) {
		lesh::tl::small_string out;
		quote_into(text, out);
		return out;
	};
	EXPECT_EQ(quoted("xa\nb"), "xa$'\\n'b");
	EXPECT_EQ(quoted("yc\td e"), "yc$'\\t'd\\ e");
	EXPECT_EQ(quoted("a\r\n"), "a$'\\r\\n'");          // one quote for the run
	EXPECT_EQ(quoted("\x1b[0m"), "$'\\033'\\[0m");
	EXPECT_EQ(quoted("del\x7f"), "del$'\\177'");
	EXPECT_EQ(quoted("\nx"), "$'\\n'x");
}

TEST(UiCompleteQuoting, DollarSingleQuotingReadsBackToTheName) {
	const auto round_trip = [](std::string_view name) {
		lesh::tl::small_string quoted;
		quote_into(name, quoted);
		lesh::tl::small_string out;
		unquote_into(quoted, out);
		return out;
	};
	for (std::string_view name : {std::string_view{"xa\nb"}, std::string_view{"yc\td e"},
	                              std::string_view{"\x1b[0m\x7f"}, std::string_view{"\a\b\f\v\x01"}})
		EXPECT_EQ(round_trip(name), name);

	const auto unquoted = [](std::string_view text) {
		lesh::tl::small_string out;
		unquote_into(text, out);
		return out;
	};
	EXPECT_EQ(unquoted("xa$'\\n"), "xa\n");          // unterminated: still typing
	EXPECT_EQ(unquoted("$'\\x41\\e\\''"), "A\x1b'");
}

// End to end: the inserted text, run by the shell, names the file.
TEST(UiCompletePaths, ANameWithANewlineIsInsertedSoTheShellReadsItBack) {
	complete_fixture fixture;
	fixture.directories.file("", "xa\nb");
	const completion_result result = fixture.run("cat x");
	ASSERT_EQ(result.candidates.size(), 1u);
	EXPECT_EQ(result.candidates[0].text, "xa$'\\n'b");
	// A second Tab on what the first inserted still finds the file.
	const completion_result again = fixture.run("cat xa$'\\n'");
	EXPECT_EQ(complete_fixture::texts(again), (std::vector<std::string>{"xa$'\\n'b"}));
}

TEST(UiCompleteQuoting, UnquotingUndoesBackslashesAndBothQuoteForms) {
	const auto unquoted = [](std::string_view text) {
		lesh::tl::small_string out;
		unquote_into(text, out);
		return out;
	};
	EXPECT_EQ(unquoted("my\\ fi"), "my fi");
	EXPECT_EQ(unquoted("'my fi"), "my fi");           // unterminated: still typing
	EXPECT_EQ(unquoted("'my fi'le"), "my file");
	EXPECT_EQ(unquoted("\"a\\\"b"), "a\"b");
	EXPECT_EQ(unquoted("plain"), "plain");
}

// ---------------------------------------------------------------------------
// The trio: command names
// ---------------------------------------------------------------------------

TEST(UiCompleteCommands, TheThreeTablesAndThePathWalkAllContribute) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"cd", "command"});
	fixture.names.define(name_domain::function, {"codebase"});
	fixture.names.define(name_domain::alias, {"co"});
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.directories.file("/bin", "cowsay", true);

	const completion_result result = fixture.run("c");
	EXPECT_EQ(complete_fixture::texts(result),
	          (std::vector<std::string>{"cd", "co", "codebase", "command", "cowsay"}));
}

TEST(UiCompleteCommands, EachSourceKeepsItsMarker) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"xb"});
	fixture.names.define(name_domain::function, {"xf"});
	fixture.names.define(name_domain::alias, {"xa"});
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.directories.file("/bin", "xp", true);

	const completion_result result = fixture.run("x");
	ASSERT_EQ(result.candidates.size(), 4u);
	// Sorted by text: xa, xb, xf, xp.
	EXPECT_EQ(result.candidates[0].kind, pager_kind::word);
	EXPECT_EQ(result.candidates[1].kind, pager_kind::word);
	EXPECT_EQ(result.candidates[2].kind, pager_kind::word);
	EXPECT_EQ(result.candidates[3].kind, pager_kind::executable);
}

TEST(UiCompleteCommands, ANonExecutableOnPathIsNotACommand) {
	complete_fixture fixture;
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.directories.file("/bin", "readme", false);
	fixture.directories.file("/bin", "runner", true);
	EXPECT_EQ(complete_fixture::texts(fixture.run("r")),
	          (std::vector<std::string>{"runner"}));
}

TEST(UiCompleteCommands, ADirectoryOnPathIsNotACommand) {
	complete_fixture fixture;
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.directories.directory("/bin", "subdir");
	EXPECT_TRUE(fixture.run("s").candidates.empty());
}

TEST(UiCompleteCommands, ARepeatedPathElementIsWalkedOnce) {
	complete_fixture fixture;
	fixture.names.define(name_domain::path_directory, {"/bin", "/bin", "/usr/bin"});
	fixture.directories.file("/bin", "zz", true);
	(void)fixture.run("z");
	EXPECT_EQ(fixture.directories.visited,
	          (std::vector<std::string>{"/bin", "/usr/bin"}));
}

TEST(UiCompleteCommands, OneNameFromTwoSourcesIsOneCandidate) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"cd"});
	fixture.names.define(name_domain::function, {"cd"});
	EXPECT_EQ(complete_fixture::texts(fixture.run("cd")), (std::vector<std::string>{"cd"}));
}

TEST(UiCompleteCommands, EachDomainIsAskedExactlyOncePerTab) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"cd"});
	(void)fixture.run("c");
	EXPECT_EQ(fixture.names.asked,
	          (std::vector<name_domain>{name_domain::builtin, name_domain::function,
	                                    name_domain::alias, name_domain::path_directory,
	                                    name_domain::abbreviation}));
}

TEST(UiCompleteCommands, WithNoShellAttachedThereAreNoCommandNames) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"cd"});
	fixture.attached = false;
	EXPECT_TRUE(fixture.run("c").candidates.empty());
}

// ---------------------------------------------------------------------------
// The trio: variables
// ---------------------------------------------------------------------------

TEST(UiCompleteVariables, ADollarPrefixCompletesNamesAndKeepsTheDollar) {
	complete_fixture fixture;
	fixture.names.define(name_domain::variable, {"HOME", "HOSTNAME", "PATH"});
	const completion_result result = fixture.run("echo $HO");
	EXPECT_EQ(complete_fixture::texts(result),
	          (std::vector<std::string>{"HOME", "HOSTNAME"}));
	EXPECT_EQ(result.replace_from, 6u);
	EXPECT_EQ(result.replace_to, 8u);
	EXPECT_EQ(result.candidates[0].kind, pager_kind::word);
}

TEST(UiCompleteVariables, OnlyTheVariableDomainIsAsked) {
	complete_fixture fixture;
	fixture.names.define(name_domain::variable, {"HOME"});
	(void)fixture.run("echo $H");
	EXPECT_EQ(fixture.names.asked, (std::vector<name_domain>{name_domain::variable}));
}

// ---------------------------------------------------------------------------
// The trio: paths
// ---------------------------------------------------------------------------

TEST(UiCompletePaths, TheCurrentDirectoryIsWalkedForABareLeaf) {
	complete_fixture fixture;
	fixture.directories.file("", "notes.txt");
	fixture.directories.directory("", "node_modules");
	EXPECT_EQ(complete_fixture::texts(fixture.run("cat no")),
	          (std::vector<std::string>{"node_modules", "notes.txt"}));
}

TEST(UiCompletePaths, ADirectoryGetsASlashAndStaysOpen) {
	complete_fixture fixture;
	fixture.directories.directory("", "build");
	const completion_result result = fixture.run("cat bu");
	ASSERT_EQ(result.candidates.size(), 1u);
	// BARE TEXT, and the kind carries the `/`: pager.h's one-spelling rule.
	EXPECT_EQ(result.candidates[0].text, "build");
	EXPECT_EQ(result.candidates[0].kind, pager_kind::directory);
	EXPECT_EQ(pager_trailer(result.candidates[0].kind), "/");
}

TEST(UiCompletePaths, AFileClosesWithASpace) {
	complete_fixture fixture;
	fixture.directories.file("", "README");
	const completion_result result = fixture.run("cat RE");
	ASSERT_EQ(result.candidates.size(), 1u);
	EXPECT_EQ(result.candidates[0].text, "README");
	// `file`, not `word`, since #229: the trailer is the same space, but the
	// kind now also says "this is something the file palette colours".
	EXPECT_EQ(result.candidates[0].kind, pager_kind::file);
	EXPECT_EQ(pager_trailer(result.candidates[0].kind), " ");
}

TEST(UiCompletePaths, ASymlinkGetsItsOwnMarker) {
	complete_fixture fixture;
	fixture.directories.symlink("", "link");
	const completion_result result = fixture.run("cat li");
	ASSERT_EQ(result.candidates.size(), 1u);
	EXPECT_EQ(result.candidates[0].kind, pager_kind::symlink);
}

TEST(UiCompletePaths, ADotfileIsOfferedOnlyWhenTheLeafAsksForOne) {
	complete_fixture fixture;
	fixture.directories.file("", ".hidden");
	fixture.directories.file("", "visible");
	EXPECT_EQ(complete_fixture::texts(fixture.run("cat ")),
	          (std::vector<std::string>{"visible"}));
	EXPECT_EQ(complete_fixture::texts(fixture.run("cat .")),
	          (std::vector<std::string>{".hidden"}));
}

TEST(UiCompletePaths, TheDirectoryPrefixIsWalkedAndNotReplaced) {
	complete_fixture fixture;
	fixture.directories.file("/usr/", "share");
	const completion_result result = fixture.run("cat /usr/sh");
	EXPECT_EQ(fixture.directories.visited, (std::vector<std::string>{"/usr/"}));
	EXPECT_EQ(result.replace_from, 9u);
	EXPECT_EQ(result.replace_to, 11u);
	EXPECT_EQ(complete_fixture::texts(result), (std::vector<std::string>{"share"}));
}

TEST(UiCompletePaths, AnUnreadableDirectoryIsNoCandidatesAndNotAnError) {
	complete_fixture fixture;
	const completion_result result = fixture.run("cat /nowhere/x");
	EXPECT_TRUE(result.candidates.empty());
}

// §6.9: `~` expanded for the LISTING, kept in the BUFFER.
TEST(UiCompletePaths, ATildeIsExpandedForTheWalkAndKeptInTheBuffer) {
	complete_fixture fixture;
	const char* home = ::getenv("HOME");
	ASSERT_NE(home, nullptr);
	fixture.directories.file(std::string{home} + "/", "Documents");
	const completion_result result = fixture.run("cat ~/Doc");
	EXPECT_EQ(fixture.directories.visited, (std::vector<std::string>{std::string{home} + "/"}));
	// The replacement range starts past the `~/`, so the tilde is never rewritten.
	EXPECT_EQ(result.replace_from, 6u);
	EXPECT_EQ(complete_fixture::texts(result), (std::vector<std::string>{"Documents"}));
}

// #267: the SHELL's `HOME`, not `environ` - `export HOME=...` in a session
// changes the variable and not the process environment (#218).
TEST(UiCompletePaths, ATildeReadsTheShellsHomeAndNotTheEnvironment) {
	lesh::runtime::shell_state state;
	ASSERT_TRUE(state.set("HOME", "/session/home"));
	const shell_state_knowledge knowledge{state};
	fake_directories directories;
	directories.file("/session/home/", "Documents");
	const shell_completer completer{&knowledge, directories};
	completion_result result;
	completer.complete(completion_query{"cat ~/Doc", 9}, result);
	EXPECT_EQ(directories.visited, (std::vector<std::string>{"/session/home/"}));
	EXPECT_EQ(complete_fixture::texts(result), (std::vector<std::string>{"Documents"}));
}

TEST(UiCompletePaths, ATildeUserIsNotExpandedAndOffersNothing) {
	complete_fixture fixture;
	fixture.directories.file("", "x");
	const completion_result result = fixture.run("cat ~someone/x");
	EXPECT_TRUE(result.candidates.empty());
	EXPECT_TRUE(fixture.directories.visited.empty());
}

TEST(UiCompletePaths, WhatTheUserEscapedIsMatchedUnescapedAndQuotedBack) {
	complete_fixture fixture;
	fixture.directories.file("", "my file.txt");
	const completion_result result = fixture.run("cat my\\ fi");
	ASSERT_EQ(result.candidates.size(), 1u);
	// ONE SPELLING: what the pager shows is what it inserts, so the candidate IS
	// the quoted form. The quoting covers the replaced component only - `cat `
	// is outside the range and is never touched.
	EXPECT_EQ(result.candidates[0].text, "my\\ file.txt");
	EXPECT_EQ(result.replace_from, 4u);
	EXPECT_EQ(result.replace_to, 10u);
}

// ---------------------------------------------------------------------------
// F-30 is NOT here
//
// `decide_pager` owns it (#138), and the completer must not have a second
// opinion. What is asserted here is only that the completer hands over a set
// the pager can decide about - and the decision itself is asserted through the
// action, below, where the real `lesh_pager_commit` makes it.
// ---------------------------------------------------------------------------

TEST(UiCompleteSet, NothingMatchedIsAnEmptySetAndNotAnError) {
	complete_fixture fixture;
	EXPECT_TRUE(fixture.run("cat zz").candidates.empty());
}

TEST(UiCompleteSet, TheSetIsSortedAndDeduplicated) {
	complete_fixture fixture;
	fixture.directories.file("", "report");
	fixture.directories.file("", "readme");
	fixture.names.define(name_domain::builtin, {"readme"});
	const completion_result result = fixture.run("cat re");
	EXPECT_EQ(complete_fixture::texts(result),
	          (std::vector<std::string>{"readme", "report"}));
}

// ---------------------------------------------------------------------------
// The wiring-site adapter, over a real shell_state
// ---------------------------------------------------------------------------

TEST(UiCompleteKnowledge, TheThreeTablesEnumerateThroughTheAdapter) {
	lesh::runtime::shell_state state;
	state.set_alias("ll", "ls -l");
	const shell_state_knowledge knowledge{state};

	lesh::tl::vector<lesh::tl::small_string> builtins;
	knowledge.enumerate(name_domain::builtin, builtins);
	EXPECT_NE(std::find(builtins.begin(), builtins.end(), "cd"), builtins.end());
	EXPECT_NE(std::find(builtins.begin(), builtins.end(), "export"), builtins.end());

	lesh::tl::vector<lesh::tl::small_string> aliases;
	knowledge.enumerate(name_domain::alias, aliases);
	EXPECT_EQ(lesh::tl::as_std(aliases), (std::vector<std::string>{"ll"}));
}

TEST(UiCompleteKnowledge, FunctionsEnumerateSortedAndByNameOnly) {
	lesh::tl::buffer_pool pool{1 << 16};
	lesh::runtime::shell_state state;
	const lesh::syntax::tree parsed =
		lesh::syntax::parse(pool, "zeta() { :; }\nalpha() { :; }\n", nullptr);
	// Whatever the parser produced, define the two names directly - the shape of
	// the tree is #106's business and not this door's.
	state.define_function("zeta", parsed, parsed.root());
	state.define_function("alpha", parsed, parsed.root());

	const shell_state_knowledge knowledge{state};
	lesh::tl::vector<lesh::tl::small_string> functions;
	knowledge.enumerate(name_domain::function, functions);
	EXPECT_EQ(lesh::tl::as_std(functions), (std::vector<std::string>{"alpha", "zeta"}));
}

TEST(UiCompleteKnowledge, VariablesEnumerateByNameAndIncludeMarkedOnes) {
	lesh::runtime::shell_state state;
	EXPECT_TRUE(state.set("ZZ_ASSIGNED", "1"));
	state.mark_exported("ZZ_MARKED");
	const shell_state_knowledge knowledge{state};

	lesh::tl::vector<lesh::tl::small_string> names;
	knowledge.enumerate(name_domain::variable, names);
	EXPECT_NE(std::find(names.begin(), names.end(), "ZZ_ASSIGNED"), names.end());
	EXPECT_NE(std::find(names.begin(), names.end(), "ZZ_MARKED"), names.end());
	// Names only: no value ever crosses.
	for (const auto& one : names)
		EXPECT_EQ(one.view().find('='), std::string_view::npos);
}

TEST(UiCompleteKnowledge, ThePathIsSplitByTheShellAndTheWalkIsNot) {
	lesh::runtime::shell_state state;
	EXPECT_TRUE(state.set("PATH", "/bin::/usr/bin"));
	const shell_state_knowledge knowledge{state};
	lesh::tl::vector<lesh::tl::small_string> directories;
	knowledge.enumerate(name_domain::path_directory, directories);
	// POSIX 2.6: an empty element means the current directory, applied once,
	// here.
	EXPECT_EQ(lesh::tl::as_std(directories), (std::vector<std::string>{"/bin", ".", "/usr/bin"}));
}

TEST(UiCompleteKnowledge, AnUnsetPathIsNoDirectoriesAndAnEmptyOneIsDot) {
	lesh::runtime::shell_state state;
	EXPECT_TRUE(state.unset("PATH"));
	const shell_state_knowledge unset{state};
	lesh::tl::vector<lesh::tl::small_string> none;
	unset.enumerate(name_domain::path_directory, none);
	EXPECT_TRUE(none.empty());

	EXPECT_TRUE(state.set("PATH", ""));
	lesh::tl::vector<lesh::tl::small_string> empty;
	unset.enumerate(name_domain::path_directory, empty);
	EXPECT_EQ(lesh::tl::as_std(empty), (std::vector<std::string>{"."}));
}

TEST(UiCompleteKnowledge, TheDefaultKnowledgeEnumeratesNothing) {
	const environment_knowledge nothing;
	lesh::tl::vector<lesh::tl::small_string> names;
	nothing.enumerate(name_domain::builtin, names);
	nothing.enumerate(name_domain::variable, names);
	EXPECT_TRUE(names.empty());
}

// ---------------------------------------------------------------------------
// The real directory reader
// ---------------------------------------------------------------------------

TEST(UiCompleteReader, ARealDirectoryIsReadWithItsKinds) {
	const std::filesystem::path root = repository_root();
	lesh::tl::vector<directory_reader::entry> entries;
	ASSERT_TRUE(posix_directory_reader().read(root.string(), entries));

	const auto find = [&](std::string_view name) -> const directory_reader::entry* {
		for (const directory_reader::entry& one : entries)
			if (one.name == name)
				return &one;
		return nullptr;
	};
	const directory_reader::entry* src = find("src");
	ASSERT_NE(src, nullptr);
	EXPECT_TRUE(src->directory);
	const directory_reader::entry* readme = find("CMakeLists.txt");
	ASSERT_NE(readme, nullptr);
	EXPECT_FALSE(readme->directory);
	// `.` and `..` are never candidates.
	EXPECT_EQ(find("."), nullptr);
	EXPECT_EQ(find(".."), nullptr);
}

TEST(UiCompleteReader, ADirectoryThatIsNotThereIsFalseAndNotACrash) {
	lesh::tl::vector<directory_reader::entry> entries;
	EXPECT_FALSE(posix_directory_reader().read("/no/such/place/at/all", entries));
	EXPECT_TRUE(entries.empty());
}

// ---------------------------------------------------------------------------
// The ABI verbs and the `complete_word` action
//
// Driven through `loop_harness::invoke` by NAME, which is how the loop
// dispatches. What these assert is the join between the completer and #138's
// pager: the action asks, feeds `lesh_pager_open`/`_add`, and commits - and
// `lesh_pager_commit` is what decides F-30, so a test that asserts the buffer
// after Tab is asserting the two halves agreeing.
// ---------------------------------------------------------------------------

TEST(UiCompleteAction, TheActionIsRegisteredUnderItsName) {
	registry reg;
	register_builtin_actions(reg);
	std::int32_t exists = 0;
	EXPECT_EQ(lesh_action_exists(&reg, "complete_word", &exists), LESH_OK);
	EXPECT_EQ(exists, 1);
}

TEST(UiCompleteAction, ASingleCandidateIsInsertedWithItsKindsTrailer) {
	action_fixture fixture;
	fixture.directories.file("", "README");
	lesh::leshper::state s = action_fixture::line("cat RE");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat README ");
	EXPECT_EQ(s.cursor.byte_offset(), 11u);
	EXPECT_FALSE(s.pager.open);
}

// §6.9: "directories complete with `/` and stay open". The `/` is the pager's,
// from the kind; staying open is the completer's - it re-runs, and what it
// finds the second time is the directory's contents.
TEST(UiCompleteAction, ADirectoryGetsItsSlashAndTheCompletionStaysOpen) {
	action_fixture fixture;
	fixture.directories.directory("", "build");
	fixture.directories.file("build/", "one");
	fixture.directories.file("build/", "two");
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat build/");
	// The re-run happened: the pager is showing what is inside.
	EXPECT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);
	EXPECT_EQ(s.pager.candidates[0].text, "one");
}

TEST(UiCompleteAction, ADirectoryWithOneEntryCompletesItAndStops) {
	action_fixture fixture;
	fixture.directories.directory("", "build");
	fixture.directories.file("build/", "only");
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat build/only ");
	EXPECT_FALSE(s.pager.open);
}

// F-30, made by `lesh_pager_commit` and not by anything in this ticket.
TEST(UiCompleteAction, TheSharedPrefixIsInsertedWithoutOpeningThePager) {
	action_fixture fixture;
	fixture.directories.file("", "report-a");
	fixture.directories.file("", "report-b");
	lesh::leshper::state s = action_fixture::line("cat re");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report-");
	EXPECT_FALSE(s.pager.open);
}

TEST(UiCompleteAction, AnAmbiguousSetOpensThePagerOverTheTokensSpan) {
	action_fixture fixture;
	fixture.directories.file("", "report");
	fixture.directories.file("", "readme");
	lesh::leshper::state s = action_fixture::line("cat re");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat readme ") << "the first name, to be swapped";
	EXPECT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);
	EXPECT_EQ(s.pager.candidates[0].text, "readme");
	EXPECT_EQ(s.pager.replace_from.byte_offset(), 4u);
	EXPECT_EQ(s.pager.replace_to.byte_offset(), 11u);
}

// A-12: the one buffer write is the pager's staged insertion, so a completion is
// one undo entry and one generation bump - and undoing it puts back exactly what
// was typed.
TEST(UiCompleteAction, AnInsertionIsOneUndoEntryAndOneGeneration) {
	action_fixture fixture;
	fixture.directories.file("", "README");
	lesh::leshper::state s = action_fixture::line("cat RE");
	const std::uint64_t before = s.gen.value();
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.gen.value(), before + 1);
	EXPECT_EQ(fixture.loop.invoke(s, "undo", invocation{}).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat RE");
}

TEST(UiCompleteAction, AnUnmatchedPrefixChangesNothingAndOpensNothing) {
	action_fixture fixture;
	fixture.directories.file("", "README");
	lesh::leshper::state s = action_fixture::line("cat zz");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat zz");
	EXPECT_FALSE(s.pager.open);
}

TEST(UiCompleteAction, WithNoCompleterWiredUpTabIsAnOrdinaryNothing) {
	action_fixture fixture;
	fixture.reg.host = &fixture.completerless;
	lesh::leshper::state s = action_fixture::line("cat re");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat re");
	EXPECT_FALSE(s.pager.open);
}

TEST(UiCompleteAction, AQuotedCandidateReachesTheBufferEscaped) {
	action_fixture fixture;
	fixture.directories.file("", "my file.txt");
	lesh::leshper::state s = action_fixture::line("cat my");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat my\\ file.txt ");
}

TEST(UiCompleteAction, ACommandNameCompletesInCommandPosition) {
	action_fixture fixture;
	fixture.names.define(name_domain::builtin, {"readonly"});
	lesh::leshper::state s = action_fixture::line("reado");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "readonly ");
}

TEST(UiCompleteAction, AVariableCompletesAndTheDollarStays) {
	action_fixture fixture;
	fixture.names.define(name_domain::variable, {"HOME"});
	lesh::leshper::state s = action_fixture::line("echo $HO");
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "echo $HOME ");
}

// ---------------------------------------------------------------------------
// #230: typing over an open menu edits the BUFFER and completion re-runs.
//
// Dispatched by NAME - `pager_self_insert` is the pager keymap's default
// action and `pager_backspace` its Backspace binding, and this is exactly how
// the loop reaches them. The keymap routing itself is pinned in
// leshper_pager_tests.cpp; the wire is the pty's. What is owned here is the
// join the retired F-29 filter used to occupy: the reported `cat al` Tab `p`
// sequence, against a real completer.
// ---------------------------------------------------------------------------

namespace {

invocation typed(std::string_view keys) {
	invocation how;
	how.keys.assign(keys);
	return how;
}

// The reported reproduction's files: two names that agree on `al` and nothing
// further, so Tab on `cat al` must open rather than insert.
void with_al_files(action_fixture& fixture) {
	fixture.directories.file("", "album.txt");
	fixture.directories.file("", "alpha.txt");
}

// A popup that opened on no row is the one a typed letter narrows: behind a row
// that stands in the line a letter is the next word's.
void on_no_row(action_fixture& fixture) {
	fixture.reg.completion.menu = complete_menu::popup;
	fixture.reg.completion.preselect = false;
}

} // namespace

TEST(UiCompleteTyping, APrintableGrowsTheTokenAndTheMenuNarrowsWithoutInserting) {
	action_fixture fixture;
	with_al_files(fixture);
	on_no_row(fixture);
	lesh::leshper::state s = action_fixture::line("cat al");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);

	EXPECT_EQ(fixture.loop.invoke(s, "pager_self_insert", typed("p")).status, LESH_OK);
	// The defect this retires: the keystroke reaches the BUFFER, not a side
	// channel nobody can see.
	EXPECT_EQ(s.buffer.text(), "cat alp");
	EXPECT_EQ(s.cursor.byte_offset(), 7u);
	// And the menu narrowed because the token grew - to a LIST of one, never
	// an insertion: F-30 is Tab's decision, and a typed `p` must add exactly a
	// `p`, not `alpha.txt `.
	ASSERT_TRUE(s.pager.open) << "typing-to-narrow is continuous";
	ASSERT_EQ(s.pager.candidates.size(), 1u);
	EXPECT_EQ(s.pager.candidates[0].text, "alpha.txt");
	EXPECT_EQ(s.keymaps.layers.back(), "pager");
	// The span moved with the re-run: an accept now replaces the grown token.
	EXPECT_EQ(s.pager.replace_from.byte_offset(), 4u);
	EXPECT_EQ(s.pager.replace_to.byte_offset(), 7u);
}

TEST(UiCompleteTyping, BackspaceShrinksTheTokenAndTheWiderMenuComesBack) {
	action_fixture fixture;
	with_al_files(fixture);
	on_no_row(fixture);
	lesh::leshper::state s = action_fixture::line("cat al");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_self_insert", typed("p")).status, LESH_OK);
	ASSERT_EQ(s.pager.candidates.size(), 1u);

	EXPECT_EQ(fixture.loop.invoke(s, "pager_backspace", typed("\x7f")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat al") << "an ordinary backspace on the buffer";
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.candidates.size(), 2u) << "the wider menu the shorter token earns";
}

TEST(UiCompleteTyping, APrintableMatchingNothingKeepsTheCharacterAndClosesTheMenu) {
	action_fixture fixture;
	with_al_files(fixture);
	on_no_row(fixture);
	lesh::leshper::state s = action_fixture::line("cat al");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);

	EXPECT_EQ(fixture.loop.invoke(s, "pager_self_insert", typed("z")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat alz") << "the character is the user's either way";
	EXPECT_FALSE(s.pager.open)
		<< "no matches is a CLOSE: an empty menu paints nothing, and an open, "
		   "invisible pager would still swallow Enter";
	EXPECT_EQ(s.keymaps.layers.size(), 1u) << "the pager's keymap went with it";
}

TEST(UiCompleteTyping, AcceptingAfterTypingReplacesTheGrownToken) {
	// The continuity the re-run buys: the narrowed menu is a REAL pager over
	// the REAL span, so the keys inside it mean what they always meant.
	action_fixture fixture;
	with_al_files(fixture);
	on_no_row(fixture);
	lesh::leshper::state s = action_fixture::line("cat al");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_self_insert", typed("p")).status, LESH_OK);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_next_row", invocation{}).status, LESH_OK);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_accept", invocation{}).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat alpha.txt ");
	EXPECT_FALSE(s.pager.open);
}

namespace {

// The probe an ABI-level assertion needs: an action is the only place an editor
// handle exists (ADR-0008), so the verbs are exercised from inside one.
struct verb_probe {
	std::int32_t complete_status = LESH_OK;
	std::size_t count = 0;
	std::int32_t range_status = LESH_OK;
	std::size_t from = 0;
	std::size_t to = 0;
	std::int32_t candidate_status = LESH_OK;
	std::string first;
	std::uint32_t kind = 99;
	std::int32_t past_the_end_status = LESH_OK;
	// Set to ask before completing, which is how "not yet run" is observed.
	bool ask_before_completing = false;
	std::int32_t early_range_status = LESH_OK;
	std::int32_t early_candidate_status = LESH_OK;
};

std::int32_t probe_action(lesh_editor* editor, const lesh_invocation*, void* self) {
	auto& probe = *static_cast<verb_probe*>(self);
	char buffer[256];
	std::size_t length = 0;
	if (probe.ask_before_completing) {
		std::size_t ignored = 0;
		probe.early_range_status = lesh_completion_range(editor, &ignored, &ignored);
		probe.early_candidate_status =
			lesh_completion_candidate(editor, 0, buffer, sizeof(buffer), &length, nullptr);
	}
	probe.complete_status = lesh_complete(editor, &probe.count);
	probe.range_status = lesh_completion_range(editor, &probe.from, &probe.to);
	probe.candidate_status = lesh_completion_candidate(editor, 0, buffer, sizeof(buffer),
	                                                   &length, &probe.kind);
	if (probe.candidate_status == LESH_OK)
		probe.first.assign(buffer, length);
	probe.past_the_end_status =
		lesh_completion_candidate(editor, probe.count, buffer, sizeof(buffer), &length,
		                          nullptr);
	return LESH_OK;
}

} // namespace

TEST(UiCompleteAbi, TheVerbsAnswerTheCompletersOwnResult) {
	action_fixture fixture;
	fixture.directories.directory("", "build");
	verb_probe probe;
	ASSERT_EQ(lesh_action_register(&fixture.reg, "probe", probe_action, &probe), LESH_OK);
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.loop.invoke(s, "probe", invocation{}).status, LESH_OK);

	EXPECT_EQ(probe.complete_status, LESH_OK);
	EXPECT_EQ(probe.count, 1u);
	EXPECT_EQ(probe.range_status, LESH_OK);
	EXPECT_EQ(probe.from, 4u);
	EXPECT_EQ(probe.to, 6u);
	EXPECT_EQ(probe.candidate_status, LESH_OK);
	// BARE, and the kind is the one `lesh_pager_add` takes.
	EXPECT_EQ(probe.first, "build");
	EXPECT_EQ(probe.kind, LESH_PAGER_DIRECTORY);
	EXPECT_EQ(probe.past_the_end_status, LESH_ERR_NOTFOUND);
}

TEST(UiCompleteAbi, BeforeCompleteHasRunTheReadersSayNotFound) {
	action_fixture fixture;
	verb_probe probe;
	probe.ask_before_completing = true;
	ASSERT_EQ(lesh_action_register(&fixture.reg, "probe", probe_action, &probe), LESH_OK);
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.loop.invoke(s, "probe", invocation{}).status, LESH_OK);
	EXPECT_EQ(probe.early_range_status, LESH_ERR_NOTFOUND);
	EXPECT_EQ(probe.early_candidate_status, LESH_ERR_NOTFOUND);
}

TEST(UiCompleteAbi, WithNoCompleterCompleteSaysNotFound) {
	action_fixture fixture;
	fixture.reg.host = &fixture.completerless;
	verb_probe probe;
	ASSERT_EQ(lesh_action_register(&fixture.reg, "probe", probe_action, &probe), LESH_OK);
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.loop.invoke(s, "probe", invocation{}).status, LESH_OK);
	EXPECT_EQ(probe.complete_status, LESH_ERR_NOTFOUND);
	EXPECT_EQ(probe.count, 0u);
}

TEST(UiCompleteAbi, ARerunDiscardsThePreviousSet) {
	action_fixture fixture;
	fixture.directories.directory("", "build");
	verb_probe probe;
	ASSERT_EQ(lesh_action_register(&fixture.reg, "probe", probe_action, &probe), LESH_OK);
	lesh::leshper::state s = action_fixture::line("cat bu");
	EXPECT_EQ(fixture.loop.invoke(s, "probe", invocation{}).status, LESH_OK);
	// A second dispatch over a line that matches nothing: the previous call's
	// candidates must not survive into it.
	lesh::leshper::state other = action_fixture::line("cat zz");
	EXPECT_EQ(fixture.loop.invoke(other, "probe", invocation{}).status, LESH_OK);
	EXPECT_EQ(probe.count, 0u);
	EXPECT_EQ(probe.candidate_status, LESH_ERR_NOTFOUND);
}

// ---------------------------------------------------------------------------
// The rule the link graph already enforces, said out loud
// ---------------------------------------------------------------------------

TEST(UiCompleteIncludeDiscipline, TheCompleterIncludesNothingFromTheExpander) {
	// THIS TEST IS THE WHOLE GUARD NOW, and #168 Phase B is why it had to be
	// said out loud. While the completer was `src/leshper/complete.cpp` the rule
	// enforced itself: `lesh_leshper` does not link `lesh_runtime`, so an
	// `#include "runtime/expander.h"` would not have LINKED. It is
	// `src/ui/completion.cpp` now, in the one library that links both halves, and
	// the link can no longer say no. §6.9's rule did not change - `$VAR` in a
	// completion prefix is never expanded in v1 - so what changed is that the
	// only thing keeping it is this loop over the include lines.
	const std::filesystem::path source =
		repository_root() / "src" / "ui" / "completion.cpp";
	ASSERT_TRUE(std::filesystem::exists(source))
		<< "the guard could not find completion.cpp from __FILE__ (" << __FILE__ << ")";
	std::ifstream in{source};
	ASSERT_TRUE(in.is_open());

	std::vector<std::string> offences;
	std::string line;
	while (std::getline(in, line)) {
		if (line.rfind("#include", 0) != 0)
			continue;
		if (line.find("runtime/") != std::string::npos)
			offences.push_back(line);
	}
	EXPECT_TRUE(offences.empty())
		<< "completion.cpp must include nothing from src/runtime/ - the expander "
		   "lives there, and §6.9 keeps the completer expander-free. The link graph "
		   "stopped enforcing it when the file moved into lesh_ui (#168 Phase B), so "
		   "this assertion is the only thing left that does. Found: "
		<< (offences.empty() ? std::string{} : offences.front());
}

// ---------------------------------------------------------------------------
// #371: the completion settings, one setting at a time.
// ---------------------------------------------------------------------------

namespace {

completion_result run_with(complete_fixture& fixture, const completion_settings& settings,
                           std::string_view buffer) {
	const shell_completer completer{&fixture.names, fixture.directories};
	completion_result result;
	completer.complete(completion_query{buffer, buffer.size(), &settings}, result);
	return result;
}

completion_settings with_case(complete_case mode, bool fuzzy = false) {
	completion_settings settings;
	settings.match_case = mode;
	settings.fuzzy = fuzzy;
	return settings;
}

void with_doc_files(complete_fixture& fixture) {
	fixture.directories.directory("", "Documents");
	fixture.directories.file("", "docs.txt");
	fixture.directories.file("", "notes");
}

std::vector<std::string> texts_of(const completion_result& result) {
	return complete_fixture::texts(result);
}

} // namespace

TEST(UiCompleteMatching, SensitiveMatchesOnlyTheTypedCase) {
	complete_fixture fixture;
	with_doc_files(fixture);
	const completion_settings settings = with_case(complete_case::sensitive);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls do")), (std::vector<std::string>{"docs.txt"}));
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls Do")), (std::vector<std::string>{"Documents"}));
}

TEST(UiCompleteMatching, InsensitiveMatchesEitherCase) {
	complete_fixture fixture;
	with_doc_files(fixture);
	const completion_settings settings = with_case(complete_case::insensitive);
	const std::vector<std::string> both{"Documents", "docs.txt"};
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls do")), both);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls DO")), both);
}

TEST(UiCompleteMatching, SmartFoldsUntilTheTypedTextHasAnUppercaseLetter) {
	complete_fixture fixture;
	with_doc_files(fixture);
	const completion_settings settings = with_case(complete_case::smart);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls do")),
	          (std::vector<std::string>{"Documents", "docs.txt"}));
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls Do")), (std::vector<std::string>{"Documents"}));
	EXPECT_TRUE(folds_case(complete_case::smart, "do-1_x"));
	EXPECT_FALSE(folds_case(complete_case::smart, "doX"));
	EXPECT_TRUE(folds_case(complete_case::insensitive, "DO"));
	EXPECT_FALSE(folds_case(complete_case::sensitive, "do"));
}

TEST(UiCompleteMatching, FoldingCoversCommandsAndVariablesToo) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"Echo", "exit"});
	fixture.names.define(name_domain::variable, {"HOME", "home_dir"});
	const completion_settings settings = with_case(complete_case::smart);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "e")), (std::vector<std::string>{"Echo", "exit"}));
	EXPECT_EQ(texts_of(run_with(fixture, settings, "echo $ho")),
	          (std::vector<std::string>{"HOME", "home_dir"}));
}

TEST(UiCompleteMatching, TheDefaultsAreSmartCaseAndFuzzy) {
	complete_fixture fixture;
	with_doc_files(fixture);
	// No settings in the query: the defaults.
	EXPECT_EQ(complete_fixture::texts(fixture.run("ls do")),
	          (std::vector<std::string>{"Documents", "docs.txt"}));
	EXPECT_EQ(complete_fixture::texts(fixture.run("ls ote")), (std::vector<std::string>{"notes"}));
}

TEST(UiCompleteFuzzy, WhenNothingStartsWithItANameThatContainsItIsOffered) {
	complete_fixture fixture;
	fixture.directories.file("", "my-notes.txt");
	fixture.directories.file("", "other");
	const completion_settings settings = with_case(complete_case::smart, true);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "cat note")),
	          (std::vector<std::string>{"my-notes.txt"}));
	// The span is still the typed component: accepting replaces `note`.
	const completion_result result = run_with(fixture, settings, "cat note");
	EXPECT_EQ(result.replace_from, 4u);
	EXPECT_EQ(result.replace_to, 8u);
}

TEST(UiCompleteFuzzy, WhenNothingContainsItTheLettersInOrderAreEnough) {
	complete_fixture fixture;
	fixture.directories.file("", "git-checkout");
	fixture.directories.file("", "grep");
	const completion_settings settings = with_case(complete_case::smart, true);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls gco")),
	          (std::vector<std::string>{"git-checkout"}));
}

TEST(UiCompleteFuzzy, APrefixMatchHidesTheFallbacks) {
	complete_fixture fixture;
	fixture.directories.file("", "note");
	fixture.directories.file("", "my-note");
	const completion_settings settings = with_case(complete_case::smart, true);
	EXPECT_EQ(texts_of(run_with(fixture, settings, "cat no")), (std::vector<std::string>{"note"}));
}

TEST(UiCompleteFuzzy, OffMeansAPrefixOrNothing) {
	complete_fixture fixture;
	fixture.directories.file("", "my-notes.txt");
	const completion_settings settings = with_case(complete_case::smart, false);
	EXPECT_TRUE(run_with(fixture, settings, "cat note").candidates.empty());
}

TEST(UiCompleteFuzzy, TheMatcherStagesOneByOne) {
	name_matcher match{"Ab", false, match_stage::prefix};
	EXPECT_TRUE(match("Abc"));
	EXPECT_FALSE(match("abc"));
	match.fold_case = true;
	EXPECT_TRUE(match("abc"));
	match.stage = match_stage::substring;
	EXPECT_TRUE(match("xxaBy"));
	EXPECT_FALSE(match("a-b"));
	match.stage = match_stage::subsequence;
	EXPECT_TRUE(match("a-b"));
	EXPECT_FALSE(match("b-a"));
}

TEST(UiCompleteGroups, CommandsAreTaggedAndOrderedByTheirSource) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"gbuiltin"});
	fixture.names.define(name_domain::function, {"gfunc"});
	fixture.names.define(name_domain::alias, {"galias"});
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.directories.file("/bin", "gawk", true);
	completion_settings settings;
	settings.groups = true;
	const completion_result result = run_with(fixture, settings, "g");
	ASSERT_EQ(texts_of(result), (std::vector<std::string>{"gawk", "gbuiltin", "gfunc", "galias"}));
	EXPECT_EQ(result.candidates[0].group, LESH_PAGER_GROUP_COMMANDS);
	EXPECT_EQ(result.candidates[1].group, LESH_PAGER_GROUP_BUILTINS);
	EXPECT_EQ(result.candidates[2].group, LESH_PAGER_GROUP_FUNCTIONS);
	EXPECT_EQ(result.candidates[3].group, LESH_PAGER_GROUP_ALIASES);
}

TEST(UiCompleteGroups, DirectoriesComeBeforeFilesAndOffCarriesNoGroup) {
	complete_fixture fixture;
	fixture.directories.file("", "alpha");
	fixture.directories.directory("", "beta");
	fixture.directories.file("", "gamma", true);
	completion_settings settings;
	settings.groups = true;
	const completion_result grouped = run_with(fixture, settings, "ls ");
	ASSERT_EQ(texts_of(grouped), (std::vector<std::string>{"beta", "alpha", "gamma"}));
	EXPECT_EQ(grouped.candidates[0].group, LESH_PAGER_GROUP_DIRECTORIES);
	EXPECT_EQ(grouped.candidates[1].group, LESH_PAGER_GROUP_FILES);
	EXPECT_EQ(grouped.candidates[2].group, LESH_PAGER_GROUP_FILES);

	const completion_result plain = run_with(fixture, completion_settings{}, "ls ");
	ASSERT_EQ(texts_of(plain), (std::vector<std::string>{"alpha", "beta", "gamma"}));
	for (const candidate& one : plain.candidates)
		EXPECT_EQ(one.group, 0u);
}

TEST(UiCompleteGroups, DirsFirstPutsDirectoriesFirstAndKeepsEachHalfSorted) {
	complete_fixture fixture;
	fixture.directories.file("", "a.txt");
	fixture.directories.directory("", "zdir");
	fixture.directories.file("", "b.txt");
	fixture.directories.directory("", "adir");
	completion_settings settings;
	settings.dirs_first = true;
	EXPECT_EQ(texts_of(run_with(fixture, settings, "ls ")),
	          (std::vector<std::string>{"adir", "zdir", "a.txt", "b.txt"}));
}

// THE CACHED WALK (#249) under the settings: a real directory, because the
// cache is the real filesystem by construction.
TEST(UiCompleteMatching, TheCachedListingFoldsAndFallsBackLikeTheReader) {
	const std::filesystem::path root =
		std::filesystem::temp_directory_path() / ("lesh-371-" + std::to_string(::getpid()));
	std::filesystem::create_directories(root / "Makefiles");
	for (const char* name : {"main.c", "README", "my-notes"})
		std::ofstream{root / name} << "x";
	directory_cache cache;
	fake_names names;
	const shell_completer completer{&names, cache};
	const std::string dir = root.string() + "/";
	const auto ask = [&](const std::string& tail, const completion_settings& settings) {
		const std::string line = "ls " + dir + tail;
		completion_result result;
		completer.complete(completion_query{line, line.size(), &settings}, result);
		return complete_fixture::texts(result);
	};
	EXPECT_EQ(ask("ma", with_case(complete_case::smart)),
	          (std::vector<std::string>{"Makefiles", "main.c"}));
	EXPECT_EQ(ask("Ma", with_case(complete_case::smart)), (std::vector<std::string>{"Makefiles"}));
	EXPECT_EQ(ask("ma", with_case(complete_case::sensitive)), (std::vector<std::string>{"main.c"}));
	EXPECT_EQ(ask("rea", with_case(complete_case::insensitive)), (std::vector<std::string>{"README"}));
	EXPECT_EQ(ask("note", with_case(complete_case::smart, true)),
	          (std::vector<std::string>{"my-notes"}));
	EXPECT_TRUE(ask("note", with_case(complete_case::smart, false)).empty());
	std::filesystem::remove_all(root);
}

// --- The menu modes, through the actions ----------------------------------------

namespace {

void with_re_files(action_fixture& fixture) {
	fixture.directories.file("", "readme");
	fixture.directories.file("", "report");
}

} // namespace

TEST(UiCompleteMenu, SelectOpensOnTheFirstEntryAndWritesIt) {
	action_fixture fixture;
	with_re_files(fixture);
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.menu, complete_menu::select);
	EXPECT_FALSE(s.pager.unselected);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	ASSERT_EQ(fixture.loop.invoke(s, "pager_next", typed("\t")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report ");
	EXPECT_EQ(s.pager.selected, 1u);
}

TEST(UiCompleteMenu, CycleWritesEachEntryIntoTheLineAndAcceptKeepsIt) {
	action_fixture fixture;
	with_re_files(fixture);
	fixture.reg.completion.menu = complete_menu::cycle;
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	ASSERT_EQ(fixture.loop.invoke(s, "pager_next", typed("\t")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report ");
	ASSERT_EQ(fixture.loop.invoke(s, "pager_next", typed("\t")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat readme ") << "it wraps";
	ASSERT_EQ(fixture.loop.invoke(s, "pager_previous", typed("")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report ");
	ASSERT_EQ(fixture.loop.invoke(s, "pager_accept", typed("\r")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report ");
	EXPECT_FALSE(s.pager.open);
}

TEST(UiCompleteMenu, ListShowsNothingSelectedAndHandsTheNextKeyBack) {
	action_fixture fixture;
	with_re_files(fixture);
	fixture.reg.completion.menu = complete_menu::list;
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	EXPECT_TRUE(s.pager.unselected);
	EXPECT_EQ(pager_selected(s.pager), nullptr);
	// Enter: the list closes and the key goes back to the line's keymap.
	ASSERT_EQ(fixture.loop.invoke(s, "pager_accept", typed("\r")).status, LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat re");
	EXPECT_EQ(s.pending.injected, "\r");
}

TEST(UiCompleteMenu, AListDoesNotNavigateAndTabHandsItselfBack) {
	action_fixture fixture;
	with_re_files(fixture);
	fixture.reg.completion.menu = complete_menu::list;
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_next", typed("\t")).status, LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.pending.injected, "\t");
}

TEST(UiCompleteMenu, ACaseFoldedAgreementIsWrittenInTheNamesCase) {
	action_fixture fixture;
	fixture.directories.directory("", "Documents");
	fixture.directories.directory("", "Downloads");
	lesh::leshper::state s = action_fixture::line("cd do");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cd Do");
	EXPECT_FALSE(s.pager.open);
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_TRUE(s.pager.open) << "the second Tab lists";

	fixture.reg.completion.match_case = complete_case::sensitive;
	lesh::leshper::state exact = action_fixture::line("cd do");
	ASSERT_EQ(fixture.tab(exact).status, LESH_OK);
	EXPECT_EQ(exact.buffer.text(), "cd do");
	EXPECT_FALSE(exact.pager.open);
}

TEST(UiCompleteMenu, TheGroupsReachThePagerThroughTheKind) {
	action_fixture fixture;
	fixture.directories.file("", "rfile");
	fixture.directories.directory("", "rdir");
	fixture.reg.completion.groups = true;
	lesh::leshper::state s = action_fixture::line("ls r");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);
	EXPECT_EQ(s.pager.candidates[0].text, "rdir");
	EXPECT_EQ(s.pager.candidates[0].kind, pager_kind::directory);
	EXPECT_EQ(s.pager.candidates[0].group, LESH_PAGER_GROUP_DIRECTORIES);
	EXPECT_EQ(s.pager.candidates[1].group, LESH_PAGER_GROUP_FILES);
}

TEST(UiCompleteAbi, TheSettingVerbsCheckSetAndGet) {
	registry reg;
	EXPECT_EQ(lesh_complete_setting_check("case", 4, "smart", 5), LESH_OK);
	EXPECT_EQ(lesh_complete_setting_check("case", 4, "loud", 4), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_complete_setting_check("cse", 3, "smart", 5), LESH_ERR_NOTFOUND);
	EXPECT_EQ(lesh_complete_setting_set(&reg, "menu", 4, "bogus", 5), LESH_ERR_INVAL);
	EXPECT_EQ(reg.completion.menu, complete_menu::select) << "nothing written on a refusal";
	EXPECT_EQ(lesh_complete_setting_set(&reg, "menu", 4, "cycle", 5), LESH_OK);
	EXPECT_EQ(reg.completion.menu, complete_menu::cycle);
	char out[16];
	std::size_t length = 0;
	ASSERT_EQ(lesh_complete_setting_get(&reg, "menu", 4, out, sizeof out, &length), LESH_OK);
	EXPECT_EQ(std::string_view(out, length), "cycle");
	ASSERT_EQ(lesh_complete_setting_get(&reg, "dirs_first", 10, out, sizeof out, &length), LESH_OK);
	EXPECT_EQ(std::string_view(out, length), "false");
	EXPECT_EQ(lesh_complete_setting_get(&reg, "nope", 4, out, sizeof out, &length),
	          LESH_ERR_NOTFOUND);
}

TEST(UiCompleteAbi, BelowAndPopupAreMenuSpellings) {
	registry reg;
	char out[16];
	std::size_t length = 0;
	EXPECT_EQ(lesh_complete_setting_set(&reg, "menu", 4, "popup", 5), LESH_OK);
	EXPECT_EQ(reg.completion.menu, complete_menu::popup);
	ASSERT_EQ(lesh_complete_setting_get(&reg, "menu", 4, out, sizeof out, &length), LESH_OK);
	EXPECT_EQ(std::string_view(out, length), "popup");
	// `below` is the select menu, the default, and reads back as its own name.
	EXPECT_EQ(lesh_complete_setting_set(&reg, "menu", 4, "below", 5), LESH_OK);
	EXPECT_EQ(reg.completion.menu, complete_menu::select);
	EXPECT_EQ(reg.completion, completion_settings{});
}

// ---------------------------------------------------------------------------
// #381, ADR-0023 B14: where each name matched, for the completion popup.
// ---------------------------------------------------------------------------

namespace {

using span_list = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

span_list spans_of(const lesh::tl::vector<panel_span>& spans, std::uint32_t first = 0,
                   std::uint32_t count = 0xFFFFFFFFu) {
	span_list out;
	for (std::uint32_t i = first; i < spans.size() && i - first < count; ++i)
		out.emplace_back(spans[i].start, spans[i].end);
	return out;
}

completion_settings popup_menu_settings() {
	completion_settings settings;
	settings.menu = complete_menu::popup;
	return settings;
}

} // namespace

TEST(UiCompleteSpans, EachStageSaysWhereItMatched) {
	lesh::tl::vector<panel_span> out;
	name_matcher match{"Do", true, match_stage::prefix};
	EXPECT_TRUE(match.positions("docs.txt", out));
	EXPECT_EQ(spans_of(out), (span_list{{0, 2}}));

	out.clear();
	match = name_matcher{"note", false, match_stage::substring};
	EXPECT_TRUE(match.positions("my-notes.txt", out));
	EXPECT_EQ(spans_of(out), (span_list{{3, 7}}));

	// The fuzzy stage: one span per matched byte by the greedy leftmost walk,
	// touching bytes merged.
	out.clear();
	match = name_matcher{"gco", false, match_stage::subsequence};
	EXPECT_TRUE(match.positions("git-checkout", out));
	EXPECT_EQ(spans_of(out), (span_list{{0, 1}, {4, 5}, {9, 10}}));
	out.clear();
	match = name_matcher{"che", false, match_stage::subsequence};
	EXPECT_TRUE(match.positions("git-checkout", out));
	EXPECT_EQ(spans_of(out), (span_list{{4, 7}})) << "touching bytes are one span";

	// No match appends nothing, and the answer is the bool test's.
	out.clear();
	match = name_matcher{"xyz", false, match_stage::subsequence};
	EXPECT_FALSE(match.positions("git-checkout", out));
	EXPECT_TRUE(out.empty());
	match.stage = match_stage::prefix;
	EXPECT_FALSE(match.positions("git", out));
	EXPECT_TRUE(out.empty());
}

TEST(UiCompleteSpans, OnlyThePopupRecordsThemAndTheOrderIsUnchanged) {
	complete_fixture fixture;
	with_doc_files(fixture);
	const completion_result below = run_with(fixture, completion_settings{}, "ls do");
	EXPECT_FALSE(below.has_spans);
	EXPECT_TRUE(below.spans.empty());

	const completion_result popup = run_with(fixture, popup_menu_settings(), "ls do");
	EXPECT_TRUE(popup.has_spans);
	ASSERT_EQ(texts_of(popup), texts_of(below)) << "the spans change no order";
	for (const candidate& one : popup.candidates)
		EXPECT_EQ(spans_of(popup.spans, one.first_span, one.span_count), (span_list{{0, 2}}))
			<< one.text;
}

TEST(UiCompleteSpans, TheFuzzyFallbackHighlightsOnlyTheMatchedLetters) {
	complete_fixture fixture;
	fixture.directories.file("", "git-checkout");
	fixture.directories.file("", "grep");
	const completion_result result = run_with(fixture, popup_menu_settings(), "ls gco");
	ASSERT_EQ(texts_of(result), (std::vector<std::string>{"git-checkout"}));
	const candidate& one = result.candidates[0];
	EXPECT_EQ(spans_of(result.spans, one.first_span, one.span_count),
	          (span_list{{0, 1}, {4, 5}, {9, 10}}));
}

TEST(UiCompleteSpans, EveryNameSaysWhichTableItCameFrom) {
	complete_fixture fixture;
	fixture.names.define(name_domain::builtin, {"gbuiltin"});
	fixture.names.define(name_domain::function, {"gfunc"});
	fixture.names.define(name_domain::alias, {"galias"});
	fixture.names.define(name_domain::path_directory, {"/bin"});
	fixture.names.define(name_domain::variable, {"GOPATH"});
	fixture.directories.file("/bin", "gawk", true);
	const completion_result commands = run_with(fixture, completion_settings{}, "g");
	ASSERT_EQ(texts_of(commands), (std::vector<std::string>{"galias", "gawk", "gbuiltin", "gfunc"}));
	EXPECT_EQ(commands.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::alias));
	EXPECT_EQ(commands.candidates[1].origin, static_cast<std::uint8_t>(pager_origin::command));
	EXPECT_EQ(commands.candidates[2].origin, static_cast<std::uint8_t>(pager_origin::builtin));
	EXPECT_EQ(commands.candidates[3].origin, static_cast<std::uint8_t>(pager_origin::function));
	const completion_result variables = run_with(fixture, completion_settings{}, "echo $GO");
	ASSERT_EQ(variables.candidates.size(), 1u);
	EXPECT_EQ(variables.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::variable));
}

TEST(UiCompleteSpans, TabCarriesSpansAndOriginsIntoThePager) {
	action_fixture fixture;
	fixture.names.define(name_domain::builtin, {"gbuiltin"});
	fixture.names.define(name_domain::function, {"gfunc"});
	fixture.reg.completion.menu = complete_menu::popup;
	lesh::leshper::state s = action_fixture::line("g");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);
	for (const pager_candidate& one : s.pager.candidates)
		EXPECT_EQ(spans_of(s.pager.spans, one.first_span, one.span_count), (span_list{{0, 1}}))
			<< one.text;
	EXPECT_EQ(s.pager.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::builtin));
	EXPECT_EQ(s.pager.candidates[1].origin, static_cast<std::uint8_t>(pager_origin::function));

	// The below menu carries the origins and no spans.
	fixture.reg.completion.menu = complete_menu::select;
	lesh::leshper::state below = action_fixture::line("g");
	ASSERT_EQ(fixture.tab(below).status, LESH_OK);
	ASSERT_TRUE(below.pager.open);
	EXPECT_TRUE(below.pager.spans.empty());
	EXPECT_EQ(below.pager.candidates[1].origin, static_cast<std::uint8_t>(pager_origin::function));
}

// ---------------------------------------------------------------------------
// #381: the completion popup's keys, dispatched by name against a real
// completer. ADR-0023 B6 is the Enter rule.
// ---------------------------------------------------------------------------

namespace {

lesh::leshper::state popup_over(action_fixture& fixture, std::string_view line) {
	fixture.reg.completion.menu = complete_menu::popup;
	lesh::leshper::state s = action_fixture::line(line);
	EXPECT_EQ(fixture.tab(s).status, LESH_OK);
	return s;
}

} // namespace

namespace {

lesh::leshper::state popup_with(action_fixture& fixture, bool preselect, complete_enter enter) {
	fixture.reg.completion.preselect = preselect;
	fixture.reg.completion.enter = enter;
	with_re_files(fixture);
	return popup_over(fixture, "cat re");
}

int32_t key(action_fixture& fixture, lesh::leshper::state& s, const char* action, const char* bytes) {
	return fixture.loop.invoke(s, action, typed(bytes)).status;
}

} // namespace

TEST(UiCompletePopup, DefaultsOpenInTheFirstEntryAndEnterTakesIt) {
	action_fixture fixture;
	with_re_files(fixture);
	lesh::leshper::state s = popup_over(fixture, "cat re");
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.menu, complete_menu::popup);
	EXPECT_FALSE(s.pager.unselected);
	EXPECT_EQ(s.pager.selected, 0u);
	EXPECT_TRUE(s.pager.moved) << "the key that opened it is the move into it";
	EXPECT_EQ(s.keymaps.layers.back(), "pager") << "the completion panel's layer, unrenamed";
	EXPECT_EQ(s.buffer.text(), "cat readme ") << "the row it is on stands in the line";
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	EXPECT_TRUE(s.pending.injected.empty()) << "the next Enter is the line's";
}

TEST(UiCompletePopup, EnterMovedTakesTheRowAfterAMove) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::moved);
	ASSERT_EQ(key(fixture, s, "pager_next_row", "\x1b[B"), LESH_OK);
	EXPECT_TRUE(s.pager.moved);
	EXPECT_EQ(s.pager.selected, 1u) << "one row is one candidate";
	ASSERT_EQ(key(fixture, s, "pager_previous_row", "\x1b[A"), LESH_OK);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	EXPECT_TRUE(s.pending.injected.empty());
}

TEST(UiCompletePopup, EnterAcceptTakesTheHighlightedRowUnmoved) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::accept);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	EXPECT_TRUE(s.pending.injected.empty());
}

TEST(UiCompletePopup, EnterAcceptRunsTheLineWithNothingHighlighted) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::accept);
	ASSERT_TRUE(s.pager.unselected);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat re");
	EXPECT_EQ(s.pending.injected, "\r");
}

TEST(UiCompletePopup, EnterLineAlwaysRunsTheLine) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::line);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat report ") << "the line as it stands";
	EXPECT_EQ(s.pending.injected, "\r");
}

TEST(UiCompletePopup, PreselectFalseOpensOnNothingAndDownPicksTheFirst) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::moved);
	EXPECT_TRUE(s.pager.unselected);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat re") << "Enter on nothing runs the line";
	EXPECT_EQ(s.pending.injected, "\r");

	lesh::leshper::state again = popup_over(fixture, "cat re");
	ASSERT_EQ(key(fixture, again, "pager_next_row", "\x1b[B"), LESH_OK);
	EXPECT_FALSE(again.pager.unselected);
	EXPECT_EQ(again.pager.selected, 0u);
	ASSERT_EQ(key(fixture, again, "pager_accept", "\r"), LESH_OK);
	EXPECT_EQ(again.buffer.text(), "cat readme ");
}

TEST(UiCompletePopup, UpFromNothingHighlightsTheLastEntry) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::moved);
	ASSERT_EQ(key(fixture, s, "pager_previous_row", "\x1b[A"), LESH_OK);
	EXPECT_FALSE(s.pager.unselected);
	EXPECT_EQ(s.pager.selected, s.pager.candidates.size() - 1);
}

TEST(UiCompletePopup, TabMovesAndWrapsAndCountsAsAMoveButNeverAccepts) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::moved);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	EXPECT_EQ(s.pager.selected, 0u) << "from nothing, Tab highlights the first row";
	EXPECT_TRUE(s.pager.moved);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	EXPECT_EQ(s.pager.selected, 1u);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	EXPECT_EQ(s.pager.selected, 0u) << "Tab wraps";
	ASSERT_EQ(key(fixture, s, "pager_previous", "\x1b[Z"), LESH_OK);
	EXPECT_EQ(s.pager.selected, 1u) << "Shift-Tab goes back, wrapping";
	EXPECT_EQ(s.buffer.text(), "cat report ") << "the row is in the line";
	EXPECT_TRUE(s.pager.open);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat report ");
}

TEST(UiCompletePopup, CtrlYTakesTheHighlightedRowWhateverEnterSays) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::line);
	ASSERT_EQ(key(fixture, s, "pager_confirm", "\x19"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
	EXPECT_TRUE(s.pending.injected.empty());
}

TEST(UiCompletePopup, CtrlYWithNothingHighlightedChangesNothing) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::moved);
	ASSERT_EQ(key(fixture, s, "pager_confirm", "\x19"), LESH_OK);
	EXPECT_TRUE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat re");
}

// #396: the keys as one batch, the way type-ahead arrives - no turn, no paint,
// no reactor between them - through the real keymaps and the real completer.
// With `preselect` off the Tab only lists, and `b` narrows the popup to
// `album.txt` within its own key, so the Tab behind it completes that.
TEST(UiCompletePopup, TabThenTypingThenTabInOneBatchTakesTheNarrowedEntry) {
	action_fixture fixture;
	fixture.directories.file("", "album.txt");
	fixture.directories.file("", "alpha.txt");
	lesh::leshper::state s = action_fixture::line("cat al");
	editing_context& context = context_of(s);
	context.actions().host = &fixture.host;
	context.actions().completion.menu = complete_menu::popup;
	context.actions().completion.preselect = false;
	std::string tab;
	ASSERT_TRUE(parse_key_notation("<Tab>", tab));
	context.keymaps().find(keymap_registry::emacs)->bind(tab, "complete_word");

	for (const char32_t key : {U'\t', U'b', U'\t'})
		(void)step(s, key_event::of(key));
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat album.txt ");
}

TEST(UiCompletePopup, TypingFiltersAPopupThatIsOnNoRow) {
	action_fixture fixture;
	fixture.directories.file("", "revert");
	lesh::leshper::state s = popup_with(fixture, false, complete_enter::moved);
	ASSERT_EQ(s.pager.candidates.size(), 3u);
	ASSERT_EQ(key(fixture, s, "pager_self_insert", "p"), LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat rep");
	ASSERT_TRUE(s.pager.open);
	EXPECT_EQ(s.pager.menu, complete_menu::popup);
	ASSERT_EQ(s.pager.candidates.size(), 1u);
	EXPECT_FALSE(s.pager.moved);
	EXPECT_TRUE(s.pager.unselected);
	ASSERT_EQ(s.pager.spans.size(), 1u) << "the re-list carries spans too";
	EXPECT_EQ(s.pager.spans[0], (panel_span{0, 3}));
	ASSERT_EQ(key(fixture, s, "pager_self_insert", "o"), LESH_OK);
	EXPECT_EQ(s.pager.candidates.size(), 1u) << "a lone candidate in a re-list stays open";
	EXPECT_EQ(s.buffer.text(), "cat repo") << "and is not completed by itself";
}

TEST(UiCompletePopup, TypingBehindTheNameKeepsItWhateverPreselectSays) {
	for (const bool preselect : {true, false}) {
		action_fixture fixture;
		lesh::leshper::state s = popup_with(fixture, preselect, complete_enter::moved);
		if (!preselect)
			ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
		ASSERT_EQ(key(fixture, s, "pager_self_insert", "p"), LESH_OK);
		EXPECT_FALSE(s.pager.open);
		EXPECT_EQ(s.buffer.text(), "cat readme p");
	}
}

TEST(UiCompletePopup, ALoneCandidateIsInsertedAndNoPopupOpens) {
	action_fixture fixture;
	fixture.reg.completion.menu = complete_menu::popup;
	fixture.directories.file("", "readme");
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat readme ");
}

TEST(UiCompletePopup, EscClosesLeavingTheLineAsItWasEvenAfterMoves) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::accept);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	ASSERT_EQ(key(fixture, s, "pager_next", "\t"), LESH_OK);
	ASSERT_EQ(key(fixture, s, "pager_close", "\x1b"), LESH_OK);
	EXPECT_FALSE(s.pager.open);
	EXPECT_EQ(s.buffer.text(), "cat re");
	EXPECT_NE(s.keymaps.layers.back(), "pager");
	EXPECT_TRUE(s.pending.injected.empty()) << "closing does not run the line";
}

TEST(UiCompletePopup, AnInsertedCandidateIsOneUndoStep) {
	action_fixture fixture;
	lesh::leshper::state s = popup_with(fixture, true, complete_enter::accept);
	ASSERT_EQ(key(fixture, s, "pager_accept", "\r"), LESH_OK);
	ASSERT_EQ(s.buffer.text(), "cat readme ");
	ASSERT_EQ(fixture.loop.invoke(s, "undo", invocation{}).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat re") << "one undo restores the text from before";
}

TEST(UiCompletePopup, TheBelowMenuKeepsItsEnter) {
	action_fixture fixture;
	with_re_files(fixture);
	lesh::leshper::state s = action_fixture::line("cat re");
	ASSERT_EQ(fixture.tab(s).status, LESH_OK);
	ASSERT_EQ(s.pager.menu, complete_menu::select);
	ASSERT_EQ(fixture.loop.invoke(s, "pager_accept", typed("\r")).status, LESH_OK);
	EXPECT_EQ(s.buffer.text(), "cat readme ") << "Enter takes the first entry, unmoved";
}
