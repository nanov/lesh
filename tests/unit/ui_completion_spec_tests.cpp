#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "spec/command_spec.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/lua_complete_verbs.h"
#include "ui/spec_completion.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// #407 phase 1: the command spec model, the walk that places the cursor in it,
// the candidates it turns into, and a Lua table compiled into it.

using namespace lesh;
using namespace lesh::leshper;
using namespace lesh::ui;
using spec::builder;
using spec_position = spec::position;

namespace {

// --- a spec with every shape in it -----------------------------------------

// tool [-v|--verbose]... [-q] [--color[=WHEN]] [-o FILE] [-f|--fast] [-n|--dry-run]
//      {build TARGET [FILE...] | remote {add NAME | rm REMOTE} | run [ARG...]}
// -q and -v exclude each other; -C DIR is persistent.
tl::unique<spec::command_spec> make_tool() {
	builder b{"tool", "a tool"};
	constexpr builder::node_id root = builder::root;
	const spec::index when = b.value(0, "WHEN");
	b.choice(when, "always", "every time");
	b.choice(when, "never", "not once");
	b.choice(when, "auto", "when a terminal");
	const spec::index file = b.value(spec::file, "FILE");
	const spec::index verbose =
		b.option(root, {"-v", "--verbose"}, "say more", spec::kNone, spec::option_repeatable);
	const spec::index quiet = b.option(root, {"-q"}, "say less");
	b.exclusive(verbose, quiet);
	b.option(root, {"--color"}, "when to colour", when, spec::option_value_optional);
	b.option(root, {"-o", "--output"}, "write to", file);
	b.option(root, {"-f"}, "the format", when);
	b.option(root, {"-fast"}, "old-style long name");
	b.option(root, {"-C"}, "run in", b.value(spec::directory, "DIR"), spec::option_persistent);

	const builder::node_id run = b.subcommand(root, "run", "run it");
	b.rest(run, b.value(spec::command));
	const builder::node_id build = b.subcommand(root, "build", "build a target");
	const spec::index target = b.value(0, "TARGET");
	b.choice(target, "all", "everything");
	b.choice(target, "lib", "the library");
	b.positional(build, target);
	b.rest(build, file);
	b.option(build, {"-j", "--jobs"}, "in parallel", b.value(0, "N"));
	const builder::node_id remote = b.subcommand(root, "remote", "manage remotes");
	const builder::node_id add = b.subcommand(remote, "add", "add one");
	b.positional(add, b.value(0, "NAME"));
	const builder::node_id rm = b.subcommand(remote, "rm", "remove one");
	b.rest(rm, b.value(spec::remote, "REMOTE"));
	return b.finish();
}

spec_position where(const spec::command_spec& s, std::vector<std::string_view> words) {
	spec_position at;
	spec::resolve(s, words, words.size() - 1, at);
	return at;
}

std::string node_name(const spec::command_spec& s, const spec_position& at) {
	return std::string{s.view(s.at(at.node).name)};
}

std::string option_name(const spec::command_spec& s, spec::index o) {
	return o == spec::kNone ? "<none>" : std::string{s.view(s.names(s.option_at(o))[0])};
}

} // namespace

// ---------------------------------------------------------------------------
// The model
// ---------------------------------------------------------------------------

TEST(UiCompleteSpecModel, ChildrenAreSortedAndStringsInternedOnce) {
	const auto s = make_tool();
	const spec::node& root = s->at(0);
	ASSERT_EQ(root.child_count, 3u);
	EXPECT_EQ(s->view(s->at(root.first_child).name), "build");
	EXPECT_EQ(s->view(s->at(root.first_child + 1).name), "remote");
	EXPECT_EQ(s->view(s->at(root.first_child + 2).name), "run");
	EXPECT_NE(s->find_child(0, "remote"), spec::kNone);
	EXPECT_EQ(s->find_child(0, "remot"), spec::kNone);
	const spec::index remote = s->find_child(0, "remote");
	EXPECT_EQ(s->view(s->at(s->find_child(remote, "rm")).name), "rm");
	EXPECT_EQ(s->at(s->find_child(remote, "rm")).parent, remote);
	// `-f` takes WHEN, as `--color` does: the same value row, and "always"
	// written into the text once whatever names it.
	std::size_t joined = 0;
	EXPECT_EQ(s->option_at(s->find_option(0, "-f", joined)).value,
	          s->option_at(s->find_option(0, "--color", joined)).value);
	EXPECT_EQ(s->option_count(), 8u);
	EXPECT_GT(s->bytes(), sizeof(spec::command_spec));
}

TEST(UiCompleteSpecModel, AnOptionIsFoundByEverySpellingAndWithItsValueJoined) {
	const auto s = make_tool();
	std::size_t joined = 9;
	EXPECT_EQ(option_name(*s, s->find_option(0, "--verbose", joined)), "-v");
	EXPECT_EQ(joined, 0u);
	EXPECT_EQ(option_name(*s, s->find_option(0, "--color=al", joined)), "--color");
	EXPECT_EQ(joined, 8u);
	EXPECT_EQ(option_name(*s, s->find_option(0, "-oout.txt", joined)), "-o");
	EXPECT_EQ(joined, 2u);
	EXPECT_EQ(option_name(*s, s->find_option(0, "--output=x", joined)), "-o");
	EXPECT_EQ(joined, 9u);
	// A flag takes nothing joined, and a prefix is not a name.
	EXPECT_EQ(s->find_option(0, "-qx", joined), spec::kNone);
	EXPECT_EQ(s->find_option(0, "--verb", joined), spec::kNone);
	// The persistent `-C` is valid in a subcommand; the root's `-q` is not.
	const spec::index build = s->find_child(0, "build");
	EXPECT_EQ(option_name(*s, s->find_option(build, "-C", joined)), "-C");
	EXPECT_EQ(s->find_option(build, "-q", joined), spec::kNone);
	EXPECT_EQ(option_name(*s, s->find_option(build, "--jobs", joined)), "-j");
}

TEST(UiCompleteSpecModel, SourcesAreNamedBothWays) {
	EXPECT_EQ(spec::source_named("remote_branch"), spec::remote_branch);
	EXPECT_EQ(spec::source_name(spec::shell_option), "shell_option");
	EXPECT_EQ(spec::source_named("nonsense"), 0u);
}

// ---------------------------------------------------------------------------
// The walk: each shape of line
// ---------------------------------------------------------------------------

TEST(UiCompleteSpecWalk, AnEmptyWordAfterTheCommandMayNameASubcommand) {
	const auto s = make_tool();
	const spec_position at = where(*s, {"tool", ""});
	EXPECT_EQ(at.what, spec_position::kind::operand);
	EXPECT_TRUE(at.subcommand);
	EXPECT_EQ(at.operand, 0u);
	EXPECT_EQ(node_name(*s, at), "tool");
}

TEST(UiCompleteSpecWalk, SubcommandsDescendAndTheirOperandsCount) {
	const auto s = make_tool();
	spec_position at = where(*s, {"tool", "build", ""});
	EXPECT_EQ(node_name(*s, at), "build");
	EXPECT_FALSE(at.subcommand);
	EXPECT_EQ(at.operand, 0u);
	at = where(*s, {"tool", "-v", "build", "all", "x", ""});
	EXPECT_EQ(node_name(*s, at), "build");
	EXPECT_EQ(at.operand, 2u);
	at = where(*s, {"tool", "remote", "rm", ""});
	EXPECT_EQ(node_name(*s, at), "rm");
	// A word that names no subcommand is the first operand, and none after it
	// descends.
	at = where(*s, {"tool", "nosuch", "build", ""});
	EXPECT_EQ(node_name(*s, at), "tool");
	EXPECT_EQ(at.operand, 2u);
}

TEST(UiCompleteSpecWalk, AnOptionsValueIsTheNextWordOrJoined) {
	const auto s = make_tool();
	spec_position at = where(*s, {"tool", "-o", ""});
	EXPECT_EQ(at.what, spec_position::kind::option_value);
	EXPECT_EQ(option_name(*s, at.option), "-o");
	EXPECT_EQ(at.value_at, 0u);
	// Its value is not an operand.
	at = where(*s, {"tool", "-o", "build", ""});
	EXPECT_EQ(at.what, spec_position::kind::operand);
	EXPECT_EQ(node_name(*s, at), "tool");
	EXPECT_EQ(at.operand, 0u);
	at = where(*s, {"tool", "--color=al"});
	EXPECT_EQ(at.what, spec_position::kind::option_value);
	EXPECT_EQ(at.value_at, 8u);
	at = where(*s, {"tool", "-ofi"});
	EXPECT_EQ(at.what, spec_position::kind::option_value);
	EXPECT_EQ(option_name(*s, at.option), "-o");
	EXPECT_EQ(at.value_at, 2u);
	// An optional value only ever joins: the next word is an operand.
	at = where(*s, {"tool", "--color", ""});
	EXPECT_EQ(at.what, spec_position::kind::operand);
	// `-fa` may be on its way to `-fast`: a name, not `-f`'s value.
	EXPECT_EQ(where(*s, {"tool", "-fa"}).what, spec_position::kind::option_name);
	EXPECT_EQ(where(*s, {"tool", "-fx"}).what, spec_position::kind::option_value);
	// `--nosuch=` names nothing this spec knows.
	EXPECT_EQ(where(*s, {"tool", "--nosuch=x"}).what, spec_position::kind::unknown);
}

TEST(UiCompleteSpecWalk, DoubleDashEndsTheOptions) {
	const auto s = make_tool();
	spec_position at = where(*s, {"tool", "--", "-"});
	EXPECT_EQ(at.what, spec_position::kind::operand);
	EXPECT_TRUE(at.options_ended);
	at = where(*s, {"tool", "build", "--", "-o", ""});
	EXPECT_EQ(at.what, spec_position::kind::operand);
	EXPECT_EQ(at.operand, 1u) << "`-o` is an operand after `--`, and takes no value";
}

TEST(UiCompleteSpecWalk, UsedOptionsAreRememberedThroughClustersAndJoins) {
	const auto s = make_tool();
	std::size_t joined = 0;
	const spec::index v = s->find_option(0, "-v", joined);
	const spec::index q = s->find_option(0, "-q", joined);
	const spec::index o = s->find_option(0, "-o", joined);
	const spec::index color = s->find_option(0, "--color", joined);
	spec_position at = where(*s, {"tool", "-vq", "--color=always", "-"});
	EXPECT_EQ(at.what, spec_position::kind::option_name);
	EXPECT_TRUE(at.was_used(v));
	EXPECT_TRUE(at.was_used(q));
	EXPECT_TRUE(at.was_used(color));
	EXPECT_FALSE(at.was_used(o));
	// A cluster whose last flag takes a value takes the next word.
	at = where(*s, {"tool", "-vo", ""});
	EXPECT_EQ(at.what, spec_position::kind::option_value);
	EXPECT_EQ(at.option, o);
	// ...and one that joins it takes nothing more.
	at = where(*s, {"tool", "-voout.txt", ""});
	EXPECT_EQ(at.what, spec_position::kind::operand);
}

// ---------------------------------------------------------------------------
// The candidates, through the real completer
// ---------------------------------------------------------------------------

namespace {

class fake_directories final : public directory_reader {
public:
	void file(std::string where, std::string name) {
		entry one;
		one.name.assign(name);
		_tree[std::move(where)].push_back(std::move(one));
	}
	void directory(std::string where, std::string name) {
		entry one;
		one.name.assign(name);
		one.directory = true;
		_tree[std::move(where)].push_back(std::move(one));
	}
	bool read(std::string_view path, tl::vector<entry>& into) const override {
		const auto found = _tree.find(std::string{path});
		if (found == _tree.end())
			return false;
		into.insert(into.end(), found->second.begin(), found->second.end());
		return true;
	}

private:
	std::map<std::string, std::vector<entry>> _tree;
};

// A spec's owner, as the registry sees one: the spec, and an escape hatch
// that offers one word per id and remembers what it was asked.
struct owner {
	tl::unique<spec::command_spec> spec;
	int resolves = 0;
	std::vector<std::string> asked;

	static const spec::command_spec* resolve(void* self) {
		auto& me = *static_cast<owner*>(self);
		++me.resolves;
		return me.spec.get();
	}
	static bool dynamic(void* call, void* self, std::uint32_t id) {
		auto& me = *static_cast<owner*>(self);
		const provider_call& c = *static_cast<provider_call*>(call);
		me.asked.emplace_back(c.request->prefix);
		c.sink->add(id == 7 ? "dynamic-seven" : "dynamic-other", pager_kind::word, "from the hatch");
		return true;
	}
	static constexpr spec::owner_hooks hooks{&owner::resolve, &owner::dynamic};
};

struct spec_fixture {
	fake_directories directories;
	provider_registry providers;
	shell_completer completer{nullptr, directories};
	owner tool;

	spec_fixture() {
		// No fish directories: what passes reaches the paths, on any machine.
		providers.set_fish(tl::make_unique<fish_completions>(tl::vector<tl::small_string>{}));
		completer.set_providers(&providers);
		directories.directory("", "alpha");
		directories.file("", "alpha.txt");
		directories.file("", "notes.md");
		directories.file("alpha/", "inner.txt");
		tool.spec = make_tool();
		providers.set_user_spec("tool", &owner::hooks, &tool);
	}

	completion_result run(std::string_view buffer) {
		completion_result result;
		completer.complete(completion_query{buffer, buffer.size()}, result);
		return result;
	}

	static std::vector<std::string> texts(const completion_result& result) {
		std::vector<std::string> out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	}
	static std::string description_of(const completion_result& result, std::string_view text) {
		for (const candidate& one : result.candidates)
			if (std::string_view{one.text} == text)
				return std::string{result.descriptions.data() + one.description_at(),
				                   one.description_length()};
		return "<absent>";
	}
};

using strings = std::vector<std::string>;

} // namespace

TEST(UiCompleteSpec, OptionsWithEverySpellingAndTheirDescriptions) {
	spec_fixture f;
	const completion_result all = f.run("tool -");
	EXPECT_EQ(spec_fixture::texts(all), (strings{"--color", "--output", "--verbose", "-C", "-f",
	                                             "-fast", "-o", "-q", "-v"}));
	EXPECT_EQ(spec_fixture::description_of(all, "--verbose"), "say more");
	EXPECT_EQ(spec_fixture::description_of(all, "-v"), "say more");
	EXPECT_EQ(all.source, provider_source::user);
	ASSERT_FALSE(all.candidates.empty());
	EXPECT_EQ(all.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::option));
	EXPECT_EQ(spec_fixture::texts(f.run("tool --o")), (strings{"--output"}));
	// A subcommand's own, and the persistent ones above it.
	EXPECT_EQ(spec_fixture::texts(f.run("tool build -")), (strings{"--jobs", "-C", "-j"}));
}

TEST(UiCompleteSpec, AUsedOptionIsHiddenUnlessRepeatableAndExclusionsHideToo) {
	spec_fixture f;
	const strings after = spec_fixture::texts(f.run("tool -o x -"));
	EXPECT_EQ(std::count(after.begin(), after.end(), "-o"), 0);
	EXPECT_EQ(std::count(after.begin(), after.end(), "--output"), 0);
	// `-v` is repeatable, and using it rules out `-q`.
	const strings verbose = spec_fixture::texts(f.run("tool -v -"));
	EXPECT_EQ(std::count(verbose.begin(), verbose.end(), "-v"), 1);
	EXPECT_EQ(std::count(verbose.begin(), verbose.end(), "-q"), 0);
	const strings quiet = spec_fixture::texts(f.run("tool -q -"));
	EXPECT_EQ(std::count(quiet.begin(), quiet.end(), "-v"), 0);
	EXPECT_EQ(std::count(quiet.begin(), quiet.end(), "--verbose"), 0);
}

TEST(UiCompleteSpec, AnOptionsValuesInEachForm) {
	spec_fixture f;
	const completion_result separate = f.run("tool -f a");
	EXPECT_EQ(spec_fixture::texts(separate), (strings{"always", "auto"}));
	EXPECT_EQ(spec_fixture::description_of(separate, "auto"), "when a terminal");
	// `--color=al`: the value alone is matched, offered and replaced.
	const std::string_view joined = "tool --color=al";
	const completion_result long_form = f.run(joined);
	EXPECT_EQ(spec_fixture::texts(long_form), (strings{"always"}));
	EXPECT_EQ(long_form.replace_from, joined.size() - 2);
	EXPECT_EQ(spec_fixture::texts(f.run("tool --color=")), (strings{"always", "auto", "never"}));
	// `-oVALUE` and `--output=VALUE` are files, in the value's own directory.
	EXPECT_EQ(spec_fixture::texts(f.run("tool -ono")), (strings{"notes.md"}));
	EXPECT_EQ(spec_fixture::texts(f.run("tool --output=alpha/in")), (strings{"inner.txt"}));
	EXPECT_EQ(spec_fixture::texts(f.run("tool -o no")), (strings{"notes.md"}));
	// A quoted head is not narrowed past: nothing matches the whole word.
	EXPECT_TRUE(spec_fixture::texts(f.run("tool '--color=al")).empty());
}

TEST(UiCompleteSpec, SubcommandsPositionalsAndTheRest) {
	spec_fixture f;
	const completion_result subcommands = f.run("tool ");
	EXPECT_EQ(spec_fixture::texts(subcommands), (strings{"build", "remote", "run"}));
	EXPECT_EQ(spec_fixture::description_of(subcommands, "build"), "build a target");
	EXPECT_EQ(spec_fixture::texts(f.run("tool remote ")), (strings{"add", "rm"}));
	// build's first operand is a TARGET, the rest are files.
	const completion_result target = f.run("tool build ");
	EXPECT_EQ(spec_fixture::texts(target), (strings{"all", "lib"}));
	EXPECT_EQ(spec_fixture::description_of(target, "lib"), "the library");
	EXPECT_EQ(spec_fixture::texts(f.run("tool build all no")), (strings{"notes.md"}));
	EXPECT_EQ(spec_fixture::texts(f.run("tool -C alpha build -j 4 all no")), (strings{"notes.md"}));
	// After `--`, a word that starts with `-` is an operand like any other.
	EXPECT_TRUE(spec_fixture::texts(f.run("tool build -- -")).empty());
	EXPECT_EQ(f.run("tool build -- -").source, provider_source::user);
}

TEST(UiCompleteSpec, WhatTheSpecDoesNotSayPassesDownATier) {
	spec_fixture f;
	// The root declares no operand past the subcommands: files, as with no spec.
	const completion_result unknown = f.run("tool nosuch no");
	EXPECT_EQ(spec_fixture::texts(unknown), (strings{"notes.md"}));
	EXPECT_EQ(unknown.source, provider_source::none);
	// `remote add NAME`: a value with nothing in it answers, with nothing.
	EXPECT_TRUE(spec_fixture::texts(f.run("tool remote add n")).empty());
	EXPECT_EQ(f.run("tool remote add n").source, provider_source::user);
	// `run` declares no options: only the persistent one above it is offered.
	EXPECT_EQ(spec_fixture::texts(f.run("tool run -")), (strings{"-C"}));
	EXPECT_EQ(f.run("tool --nosuch=x").source, provider_source::none);
}

TEST(UiCompleteSpec, TheEscapeHatchIsAskedWithTheRequest) {
	spec_fixture f;
	builder b{"hatch"};
	const spec::index called = b.value();
	b.dynamic(called, 7);
	b.positional(builder::root, called);
	b.rest(builder::root, b.value(spec::file));
	owner hatch;
	hatch.spec = b.finish();
	f.providers.set_user_spec("hatch", &owner::hooks, &hatch);
	const completion_result result = f.run("hatch dyn");
	EXPECT_EQ(spec_fixture::texts(result), (strings{"dynamic-seven"}));
	EXPECT_EQ(spec_fixture::description_of(result, "dynamic-seven"), "from the hatch");
	EXPECT_EQ(hatch.asked, (strings{"dyn"}));
	EXPECT_EQ(spec_fixture::texts(f.run("hatch x no")), (strings{"notes.md"}));
	EXPECT_EQ(hatch.asked.size(), 1u) << "the second operand is a file, and asks nothing";
	// It declares no options at all: an option word passes.
	EXPECT_EQ(f.run("hatch -").source, provider_source::none);
	// A spec that cannot be resolved passes; the registry asks again next Tab.
	hatch.spec.reset();
	EXPECT_EQ(f.run("hatch dyn").source, provider_source::none);
	EXPECT_EQ(hatch.resolves, 4);
	// Removing it is `set_user`'s null.
	f.providers.set_user_spec("hatch", nullptr, nullptr);
	EXPECT_FALSE(f.providers.has_user("hatch"));
}

TEST(UiCompleteSpec, TheCoreSpecsAreBuiltOnTheirFirstTabOnly) {
	spec_fixture f;
	EXPECT_EQ(spec_fixture::texts(f.run("kill -s HU")), (strings{"HUP"}));
	EXPECT_EQ(spec_fixture::texts(f.run("kill -sHU")), (strings{"HUP"}));
	const strings options = spec_fixture::texts(f.run("kill -"));
	EXPECT_NE(std::find(options.begin(), options.end(), "-l"), options.end());
	EXPECT_NE(std::find(options.begin(), options.end(), "-n"), options.end());
	EXPECT_NE(std::find(options.begin(), options.end(), "-KILL"), options.end());
	// git's options are its own to list - and fish's: passed down.
	EXPECT_EQ(f.run("git -").source, provider_source::none);
	EXPECT_EQ(f.run("git commit --am").source, provider_source::none);
	EXPECT_EQ(spec_fixture::texts(f.run("git remote re")), (strings{"remove", "rename"}));
	EXPECT_EQ(spec_fixture::texts(f.run("git --git-dir=al")), (strings{"alpha"}));
}

// ---------------------------------------------------------------------------
// The popup: a spec's descriptions in the detail column
// ---------------------------------------------------------------------------

TEST(UiCompleteSpecPopup, SubcommandsAndTheirDescriptionsReachThePopup) {
	spec_fixture f;
	registry reg;
	loop_harness loop{reg};
	editor_host host{nullptr, &f.completer};
	register_builtin_actions(reg);
	register_pager_actions(reg);
	reg.host = &host;
	reg.completion.menu = complete_menu::popup;

	state s;
	const std::string_view line = "tool remote ";
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), line);
	s.cursor = s.buffer.end_position();
	s.gen.bump();
	s.columns = 60;
	s.rows = 20;
	ASSERT_EQ(loop.invoke(s, "complete_word", invocation{}).status, LESH_OK);
	ASSERT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 2u);
	EXPECT_EQ(std::string_view(s.pager.candidates[0].text), "add");

	cluster_pool pool;
	layout made;
	layout_input in = input_for(s, "$ ");
	lay_out(pool, in, made);
	std::string screen;
	for (std::uint16_t row = 0; row < made.screen.rows(); ++row)
		for (std::uint16_t column = 0; column < made.screen.columns(); ++column)
			if (!made.screen.at(row, column).glyph.is_continuation())
				screen.append(pool.cluster_of(made.screen.at(row, column).glyph));
	EXPECT_NE(screen.find("add one"), std::string::npos) << screen;
	EXPECT_NE(screen.find("remove one"), std::string::npos) << screen;
}

// ---------------------------------------------------------------------------
// A Lua table, compiled into a spec on its first Tab
// ---------------------------------------------------------------------------

namespace {

class lua_specs : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	tl::buffer_pool pool{1024 * 64};
	runtime::shell_state shell;
	runtime::tree_walking_executor executor{pool, shell};
	spec_fixture f;
	lua::complete_abi abi = make_complete_abi(f.providers);
	lua::runtime lua{shell, executor, lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_completion(&abi);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }
};

} // namespace

using LuaCompleteSpec = lua_specs;

TEST_F(LuaCompleteSpec, ATableIsCompiledOnItsFirstTabNotAtRegistration) {
	// A bad entry deep in the table is not walked at registration...
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("broken", { args = { 42 } })
	)")) << lua.last_error();
	// ...but at the first Tab, reported once, and the question passes.
	::testing::internal::CaptureStderr();
	const completion_result result = f.run("broken no");
	const std::string said = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(said.find("args entries are strings or { label, description }"), std::string::npos)
		<< said;
	EXPECT_NE(said.find("broken"), std::string::npos) << said;
	EXPECT_EQ(spec_fixture::texts(result), (strings{"notes.md"}));
	EXPECT_EQ(result.source, provider_source::none);
	::testing::internal::CaptureStderr();
	(void)f.run("broken no");
	EXPECT_TRUE(::testing::internal::GetCapturedStderr().empty());
}

TEST_F(LuaCompleteSpec, OptionsAreHiddenOnceUsedAndArgsFunctionIsTheEscapeHatch) {
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("deploy", {
			options = { ["--force"] = "overwrite", { "-v", "verbose" } },
			args = function(ctx)
				seen = ctx.prefix .. ":" .. ctx.current
				return { "staging", { "production", "the real one" }, files = ctx.prefix == "no" }
			end,
		})
	)")) << lua.last_error();
	EXPECT_EQ(spec_fixture::texts(f.run("deploy --force -")), (strings{"-v"}));
	const completion_result targets = f.run("deploy -v pr");
	EXPECT_EQ(spec_fixture::texts(targets), (strings{"production"}));
	EXPECT_EQ(spec_fixture::description_of(targets, "production"), "the real one");
	EXPECT_EQ(targets.source, provider_source::user);
	ASSERT_TRUE(run("assert(seen == 'pr:3', seen)")) << lua.last_error();
	EXPECT_EQ(spec_fixture::texts(f.run("deploy no")), (strings{"notes.md"}));
}

TEST_F(LuaCompleteSpec, ARegistrationAgainRecompiles) {
	ASSERT_TRUE(run(R"(lesh.complete.provider("tool2", { args = { "one" } }))")) << lua.last_error();
	EXPECT_EQ(spec_fixture::texts(f.run("tool2 ")), (strings{"one"}));
	ASSERT_TRUE(run(R"(lesh.complete.provider("tool2", { args = "dirs" }))")) << lua.last_error();
	EXPECT_EQ(spec_fixture::texts(f.run("tool2 al")), (strings{"alpha"}));
}

// ---------------------------------------------------------------------------
// What a spec costs to build and hold, printed (#407). Disabled: run it on the
// release binary with --gtest_also_run_disabled_tests.
// ---------------------------------------------------------------------------

TEST(UiCompleteSpecCost, DISABLED_BuildTimeAndBytes) {
	const auto tool = make_tool();
	std::printf("tool spec: %zu nodes, %zu options, %zu bytes\n", tool->node_count(),
	            tool->option_count(), tool->bytes());
	// A large spec: 150 subcommands of 20 options each.
	constexpr int kRounds = 50;
	std::size_t bytes = 0;
	const auto start = std::chrono::steady_clock::now();
	for (int round = 0; round < kRounds; ++round) {
		builder b{"big"};
		char name[32];
		char long_name[32];
		for (int sub = 0; sub < 150; ++sub) {
			std::snprintf(name, sizeof name, "sub%d", sub);
			const builder::node_id node = b.subcommand(builder::root, name, "a subcommand");
			const spec::index v = b.value(spec::file, "FILE");
			for (int o = 0; o < 20; ++o) {
				std::snprintf(long_name, sizeof long_name, "--option-%d", o);
				std::snprintf(name, sizeof name, "-%c", 'a' + o);
				b.option(node, {std::string_view{name}, std::string_view{long_name}}, "an option",
				         o % 2 == 0 ? v : spec::kNone);
			}
			b.rest(node, v);
		}
		bytes = b.finish()->bytes();
	}
	const auto took = std::chrono::steady_clock::now() - start;
	std::printf("150x20 spec: %.0f us to build, %zu bytes\n",
	            std::chrono::duration<double, std::micro>(took).count() / kRounds, bytes);
}
