// Files that may not answer (#474): what the prompt does about them while a line
// is typed, and at a Tab.
//
// `far` stands for a mount whose server is gone: `refuse` says so, and everything
// in it is there, so an answer nobody was asked for is proof that this thread
// looked. The child that is asked instead is the test's to run, late or never.

#include "temp_path.h"
#include "ui_fakes.h"

#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "lua/run.h"
#include "runtime/shell_state.h"
#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "ui/git_completion.h"
#include "ui/loop.h"
#include "ui/reactors.h"
#include "ui/slow_paths.h"

#include <gtest/gtest.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace lesh::ui;
using strings = std::vector<std::string>;
using patience = source_patience;

slow_paths::clock::time_point test_now{};

void write_file(const std::string& path, bool executable = false) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream{path} << "#!/bin/sh\n";
	if (executable)
		std::filesystem::permissions(path, std::filesystem::perms::owner_all);
}

struct UiSlowPaths : ::testing::Test {
	lesh::testing::temp_path scratch;
	std::string root = std::filesystem::canonical(scratch.dir()).string();
	std::string far = root + "/far";
	std::string near = root + "/near";
	lesh::testing::fake_knowledge shell;
	lesh::runtime::shell_state state;
	slow_paths slow{&shell};
	directory_cache cache;
	shell_completer completer{&shell, cache};
	editor_host host{&shell, &completer, &cache};
	// The question that was started, and who waits for its answer.
	lesh::lua::run_spec run;
	slow_paths::done_fn done = nullptr;
	void* userdata = nullptr;
	int answers = 0;
	int completions = 0;

	UiSlowPaths() {
		test_now = {};
		slow.set_clock([] { return test_now; });
		write_file(far + "/tool", true);
		write_file(far + "/text");
		write_file(near + "/tool-here", true);
		std::filesystem::create_directory_symlink(far, near + "/link");
		slow.table().refuse(far);
		shell.set_variable("PWD", far);
		shell.set_path(far + ":" + near);
		cache.set_slow(&slow);
		completer.set_slow(&slow);
		host.set_slow(&slow);
		slow.set_runner(
			[](void* self, const lesh::lua::run_spec& spec, slow_paths::done_fn then, void* data) {
				auto& me = *static_cast<UiSlowPaths*>(self);
				me.run = spec;
				me.done = then;
				me.userdata = data;
				return true;
			},
			this);
		slow.on_answer(
			[](void* self, bool completion) noexcept {
				auto& me = *static_cast<UiSlowPaths*>(self);
				++me.answers;
				me.completions += completion;
			},
			this);
	}

	// What the child was asked about.
	[[nodiscard]] strings asked() const {
		strings out;
		for (std::size_t i = 4; i < run.argv.size(); ++i)
			out.emplace_back(run.argv[i]);
		return out;
	}
	// The child for real, by the spec it was given.
	void answer() {
		lesh::lua::run_outcome outcome;
		lesh::lua::run_blocking(run, state, outcome);
		std::exchange(done, nullptr)(userdata, outcome);
	}
	// It said `out` and was stopped.
	void hang(std::string_view out = {}) {
		lesh::lua::run_outcome outcome;
		outcome.started = outcome.timed_out = true;
		outcome.out.assign(out);
		std::exchange(done, nullptr)(userdata, outcome);
	}
	[[nodiscard]] std::string command(std::string_view name) const {
		const std::uint32_t kind = host.classify_command(name);
		return kind == lesh::leshper::host::k_not_known ? "not known"
		       : kind == LESH_COMMAND_EXTERNAL          ? "external"
		                                                : "unknown";
	}
	[[nodiscard]] strings complete(std::string_view line, bool automatic, patience waits) const {
		completion_query query;
		query.buffer = line;
		query.cursor = line.size();
		query.automatic = automatic;
		query.waits = waits;
		completion_result result;
		completer.complete(query, result);
		if (result.waiting)
			return {"waiting"};
		strings out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	}
};

TEST_F(UiSlowPaths, AWordIsNotKnownUntilAChildHasSaid) {
	for (const char* const name : {"tool", "./text", "tool-here"})
		(void)command(name);
	EXPECT_EQ(command("tool-here"), "external") << "found before the mount is asked about";
	EXPECT_EQ(command("tool"), "not known");
	EXPECT_EQ(command("./text"), "not known");
	ASSERT_TRUE(slow.step());
	EXPECT_FALSE(slow.step()) << "one child at a time";
	EXPECT_EQ(asked(), (strings{far + "/tool", far + "/./text"})) << "each once";
	EXPECT_EQ(run.cwd.value(), "/") << "not the directory that may not answer";
	answer();
	EXPECT_EQ(answers, 1);
	EXPECT_EQ(command("tool"), "external");
	EXPECT_EQ(command("./text"), "unknown");
	// ANY COMMAND MAY HAVE CHANGED IT.
	slow.command_boundary();
	EXPECT_EQ(command("tool"), "not known");
}

TEST_F(UiSlowPaths, AMountThatDoesNotAnswerRestsAndTheOthersDoNot) {
	const std::string other = root + "/other";
	write_file(other + "/one", true);
	write_file(far + "/a b", true);
	slow.table().refuse(other);
	(void)command(far + "/a b");
	(void)command(far + "/tool");
	(void)command(other + "/one");
	ASSERT_TRUE(slow.step());
	hang("x");
	EXPECT_EQ(command(far + "/a b"), "external") << "said before the child was stopped";
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{other + "/one"}));
	answer();
	EXPECT_EQ(command(other + "/one"), "external");

	EXPECT_EQ(command(far + "/more"), "not known");
	EXPECT_FALSE(slow.step()) << "asked again at once";
	test_now += slow_paths::k_rest;
	EXPECT_EQ(command(far + "/more"), "not known");
	EXPECT_TRUE(slow.step());
}

TEST_F(UiSlowPaths, APauseReadsNoServerAndAKeyWaitsForAChild) {
	const std::string cat = "cat " + far + "/";
	// A pause: nothing there, and nobody asked. A link is shown for a link.
	EXPECT_EQ(complete(cat, true, patience::may_wait), strings{});
	EXPECT_EQ(complete("cat " + near + "/", true, patience::may_wait), (strings{"link", "tool-here"}));
	EXPECT_EQ(complete("to", true, patience::may_wait), (strings{"tool-here"}));
	EXPECT_FALSE(slow.step());

	// A key, and the child answers.
	EXPECT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{far + "/"}));
	EXPECT_EQ(complete(cat, false, patience::waited), (strings{"waiting"})) << "it is still at work";
	answer();
	EXPECT_EQ(completions, 1);
	EXPECT_EQ(complete(cat, false, patience::waited), (strings{"text", "tool"}));

	// Another time it does not: the Tab ends with nothing, and the next one asks.
	test_now += slow_paths::k_good_network;
	EXPECT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	hang();
	EXPECT_EQ(complete(cat, false, patience::waited), strings{});
	EXPECT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	// A `$PATH` directory on it waits for nobody meanwhile.
	ASSERT_TRUE(slow.step());
	hang();
	EXPECT_EQ(complete("to", false, patience::may_wait), (strings{"tool-here"}));
}

// ---------------------------------------------------------------------------
// At the loop, with a child that never says anything
// ---------------------------------------------------------------------------

TEST_F(UiSlowPaths, AChildThatHangsHoldsNeitherTheKeysNorControlC) {
	owned_highlighter highlighter;
	lesh::testing::fake_tty tty;
	loop_options options;
	options.manage_terminal = false;
	options.prompt = "> ";
	options.interrupt_action = "interrupted";
	shell.interrupt_owed = true;
	event_loop loop{tty.fds(), options};
	lesh_registry& reg = lesh::leshper::context_of(loop.editor()).actions();
	struct wiring {
		event_loop& loop;
		slow_paths& slow;
		lesh::runtime::shell_state& state;
	} wired{loop, slow, state};
	slow.set_runner(
		[](void* self, const lesh::lua::run_spec&, slow_paths::done_fn then, void* data) {
			wiring& me = *static_cast<wiring*>(self);
			lesh::lua::run_spec hangs;
			for (const char* const word : {"/bin/sh", "-c", "exec sleep 600"})
				hangs.argv.emplace_back(word);
			hangs.own_group = true;
			return me.loop.run_aside(hangs, me.state, then, data);
		},
		&wired);
	slow.on_work([](void* self) noexcept { static_cast<wiring*>(self)->loop.owe_idle_work(); }, &wired);
	loop.set_idle_work([](void* self) { return !static_cast<wiring*>(self)->slow.step(); }, &wired);
	reg.host = &host;
	reg.completion.auto_open = false;
	int interrupts = 0;
	ASSERT_EQ(lesh_action_register(&reg, "interrupted",
	                               [](lesh_editor*, const lesh_invocation*, void* count) -> int32_t {
		                               ++*static_cast<int*>(count);
		                               return LESH_OK;
	                               },
	                               &interrupts),
	          LESH_OK);
	loop.attach_registry(reg);
	struct : shell_side {
		std::int32_t execute(std::string_view) override { return 0; }
		std::int32_t port_call(std::string_view) override { return 0; }
	} executor;
	loop.attach_shell(executor, &host, nullptr, &shell);
	ASSERT_EQ(register_reactors(reg, highlighter.get()), 1u);
	loop.set_completion_patience_for_tests(std::chrono::hours{1});
	loop.enter_read();
	loop.editor().columns = 60;
	loop.editor().rows = 20;
	std::string tab;
	ASSERT_TRUE(lesh::leshper::parse_key_notation("<Tab>", tab));
	lesh::leshper::context_of(loop.editor()).keymaps().find(lesh::leshper::keymap_registry::emacs)
		->bind(tab, "complete_word");
	const auto line = [&] { return std::string{std::string_view{loop.editor().buffer.text()}}; };
	const auto turn_until = [&](auto until) {
		for (int i = 0; i < 6000 && !until(); ++i)
			loop.turn(5);
		return until();
	};

	// THE FIRST WORD, whose plain look changes nothing on the screen: asked all
	// the same.
	tty.type("tool");
	ASSERT_TRUE(turn_until([&] { return loop.aside_active(); })) << "nobody was asked";

	tty.type(" " + far + "/t\t");
	ASSERT_TRUE(turn_until([&] { return line() == "tool " + far + "/t"; }));
	tty.type("ext");
	ASSERT_TRUE(turn_until([&] { return line() == "tool " + far + "/text"; }));
	EXPECT_TRUE(loop.aside_active());
	loop.signals().deliver(SIGINT);
	ASSERT_TRUE(turn_until([&] { return interrupts == 1; }));
	EXPECT_TRUE(loop.aside_active());
}

} // namespace
