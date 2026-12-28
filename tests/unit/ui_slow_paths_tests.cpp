// Files that may not answer (#474, #477): what the prompt does about them while a line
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
#include "ui/fish_completion.h"
#include "ui/git_completion.h"
#include "ui/history/directories.h"
#include "ui/history/store.h"
#include "ui/loop.h"
#include "ui/reactors.h"
#include "ui/slow_paths.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string>
#include <sys/wait.h>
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

	// What the child was asked: `f`ile, `r`ead or `l`ist, and the path.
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
		kinds.clear();
		for (const candidate& one : result.candidates) {
			out.emplace_back(one.text);
			kinds.push_back(one.kind);
		}
		return out;
	}
	mutable std::vector<lesh::leshper::pager_kind> kinds;  // of the last
	[[nodiscard]] strings directories(std::string_view line, patience waits) const {
		const strings all = complete(line, false, waits);
		strings out;
		for (std::size_t i = 0; i < kinds.size() && i < all.size(); ++i)
			if (kinds[i] == lesh::leshper::pager_kind::directory)
				out.push_back(all[i]);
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
	EXPECT_EQ(asked(), (strings{"f" + far + "/tool", "f" + far + "/./text"})) << "each once";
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
	EXPECT_EQ(asked(), (strings{"f" + other + "/one"}));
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
	EXPECT_EQ(asked(), (strings{"l" + far + "/"}));
	EXPECT_EQ(complete(cat, false, patience::waited), (strings{"waiting"})) << "it is still at work";
	answer();
	EXPECT_EQ(completions, 1);
	EXPECT_EQ(complete(cat, false, patience::waited), (strings{"text", "tool"}));

	// Another time it does not: the Tab ends with nothing, and the next one asks.
	test_now += slow_paths::k_good;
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

// The server goes the moment the child has answered: nobody else opens the
// directory, so the list is there all the same.
TEST_F(UiSlowPaths, TheListIsTheChilds) {
	const std::string cat = "cat " + far + "/";
	std::filesystem::create_directory(far + "/sub");
	write_file(far + "/.hidden");
	write_file(far + "/two\nlines");
	std::filesystem::create_directory_symlink(far + "/sub", far + "/to-sub");
	std::filesystem::create_symlink(far + "/gone", far + "/to-nothing");
	std::filesystem::create_directory(far + "/empty");
	ASSERT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	answer();
	std::filesystem::rename(far, root + "/away");
	EXPECT_EQ(complete(cat, false, patience::waited),
	          (strings{"empty", "sub", "text", "to-nothing", "to-sub", "tool", "two$'\\n'lines"}));
	EXPECT_EQ(directories(cat, patience::may_wait), (strings{"empty", "sub", "to-sub"}))
		<< "the next key has the same list";
	std::filesystem::rename(root + "/away", far);

	EXPECT_EQ(complete(cat + "empty/", false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	answer();
	EXPECT_EQ(complete(cat + "empty/", false, patience::waited), strings{}) << "no pattern is a name";
	EXPECT_EQ(complete(cat + "nowhere/", false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	answer();
	EXPECT_EQ(complete(cat + "nowhere/", false, patience::waited), strings{});
	EXPECT_FALSE(slow.step());

	// A COMMAND RAN: the list is asked for anew.
	slow.command_boundary();
	EXPECT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
}

TEST_F(UiSlowPaths, AServerThatGoesInTheMiddleOfAList) {
	const std::string cat = "cat " + far + "/";
	const auto names = [&](std::initializer_list<const char*> each) {
		std::string out;
		for (const char* const one : each)
			out.append(far + "/" + one).push_back('\0');
		return out;
	};
	// Behind the names, before the last kind.
	ASSERT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	hang("d" + names({".", "..", ".*", "text", "tool"}) + std::string(1, '\0') + "dd-");
	EXPECT_EQ(complete(cat, false, patience::waited), (strings{"text", "tool"}));
	EXPECT_EQ(kinds, (std::vector{lesh::leshper::pager_kind::plain, lesh::leshper::pager_kind::plain}));

	// In the middle of the names.
	test_now += slow_paths::k_good;
	ASSERT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	hang("d" + names({"text"}) + far);
	EXPECT_EQ(complete(cat, false, patience::waited), strings{});
	EXPECT_FALSE(slow.step()) << "the mount rests";
}

TEST_F(UiSlowPaths, WhatAChildSaysAfterACommandIsForNobody) {
	const std::string cat = "cat " + far + "/";
	ASSERT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	slow.command_boundary();
	answer();
	EXPECT_EQ(complete(cat, false, patience::may_wait), (strings{"waiting"})) << "asked anew";
	EXPECT_TRUE(slow.step());
}

TEST_F(UiSlowPaths, AKeyLearnsWhereLinksLeadAndWhatPathHolds) {
	EXPECT_EQ(complete("cat " + near + "/", false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{"f" + near + "/link"}));
	answer();
	EXPECT_EQ(directories("cat " + near + "/", patience::waited), (strings{"link"}));

	EXPECT_EQ(complete("to", false, patience::may_wait), (strings{"waiting"}));
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{"l" + far}));
	answer();
	EXPECT_EQ(complete("to", false, patience::waited), (strings{"tool", "tool-here"}));
}

TEST_F(UiSlowPaths, AnExternalDiskIsReadHereOnceItIsAwake) {
	const std::string disk = root + "/disk";
	write_file(disk + "/one");
	slow.table().refuse(disk, false);
	EXPECT_EQ(complete("cat " + disk + "/", true, patience::may_wait), (strings{"waiting"}))
		<< "a pause may wake it";
	ASSERT_TRUE(slow.step());
	answer();
	EXPECT_EQ(complete("cat " + disk + "/", true, patience::waited), (strings{"one"}));
	test_now += slow_paths::k_good;
	write_file(disk + "/other");
	EXPECT_EQ(complete("cat " + disk + "/", true, patience::may_wait), (strings{"one", "other"}));
	EXPECT_FALSE(slow.step());
}

// ---------------------------------------------------------------------------
// A home directory on a server
// ---------------------------------------------------------------------------

struct UiSlowHome : UiSlowPaths {
	using store = history::store;
	std::string data = far + "/data";
	std::optional<store> own{std::in_place};
	history::directory_store visits;

	UiSlowHome() {
		(void)own->open(data);
		own->set_automatic_vacuum(false);
		(void)visits.open(lesh::tl::small_string{data});
		const auto gate = [](void* self) {
			auto& me = *static_cast<UiSlowHome*>(self);
			return me.slow.settled(me.data);
		};
		own->set_gate(gate, this);
		visits.set_gate(gate, this);
		slow.on_settled(
			[](void* self) {
				auto& me = *static_cast<UiSlowHome*>(self);
				me.own->write_waiting();
				me.visits.write_waiting();
			},
			this);
	}
	void ran(std::string_view command) {
		slow.command_boundary();
		ASSERT_EQ(own->add(command, "/", true), history::add_status::added);
		own->resolve_pending(0, 1);
	}
	[[nodiscard]] std::uintmax_t written(const char* name) const {
		return std::filesystem::file_size(data + "/" + name);
	}
	// How many commands another shell finds.
	[[nodiscard]] std::size_t found() const {
		store other;
		return other.open(data).log_frames;
	}
};

TEST_F(UiSlowHome, TheHistoryWaitsForTheServerAndLosesNothing) {
	ran("one");
	visits.visit(near, 1);
	EXPECT_EQ(written("history.new.log"), 0u);
	EXPECT_EQ(written("directories.log"), 0u);
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{"r" + data})) << "once for both";
	// It is gone.
	hang();
	ran("two");
	EXPECT_EQ(written("history.new.log"), 0u);
	EXPECT_FALSE(slow.step()) << "it rests";
	EXPECT_TRUE(own->waiting());
	EXPECT_FALSE(slow.wait_for(data, state)) << "nor does a shell that ends wait for it";

	// And back. A command may start, and end, while the child is under way.
	test_now += slow_paths::k_rest;
	ran("three");
	ASSERT_TRUE(slow.step());
	ran("four");
	answer();
	EXPECT_FALSE(own->waiting());
	EXPECT_EQ(found(), 4u);
	EXPECT_EQ(visits.pending_bytes(), 0u);
	EXPECT_EQ(visits.size(), 1u);
	EXPECT_EQ(answers, 0) << "no line on the screen is drawn again for it";

	ran("five");
	EXPECT_TRUE(own->waiting()) << "one answer is for one moment";
	EXPECT_TRUE(slow.wait_for(data, state));
	EXPECT_TRUE(own->save());
	EXPECT_EQ(found(), 5u);
}

TEST_F(UiSlowHome, TheRewriteOfTheHistoryIsDoneInOneAnswer) {
	own->set_vacuum_in_steps(true);
	own->set_automatic_vacuum(true);
	for (int i = 0; i < 25 && !own->vacuum_owed(); ++i)
		ran("command " + std::to_string(i));
	ASSERT_TRUE(own->vacuum_owed());
	EXPECT_FALSE(own->step_vacuum());
	EXPECT_EQ(own->vacuums(), 0u);
	ASSERT_TRUE(slow.step());
	answer();
	EXPECT_EQ(own->vacuums(), 1u);
	EXPECT_FALSE(own->vacuum_owed());
	EXPECT_GT(written("history.data"), 0u);
}

TEST_F(UiSlowHome, FishesFilesAndTheCacheAreReadInAWaitedAnswer) {
	const std::string path = far + "/.config/fish/completions/tool.fish";
	write_file(path);
	std::ofstream{path} << "complete -c tool -l verbose\n";
	shell.set_variable("HOME", far);
	// Else the test program's own answers for it.
	shell.set_variable("XDG_CONFIG_HOME", far + "/.config");
	shell.set_variable("XDG_CACHE_HOME", far + "/.cache");
	fish_completions fish;
	fish.defer_stores([](void*) noexcept {}, nullptr);
	using pause = lesh::leshper::want_completion::patience;
	slow.begin(true, true, pause::may_wait);
	EXPECT_EQ(fish.spec("tool", &shell, &slow), nullptr);
	EXPECT_TRUE(slow.pending());
	ASSERT_TRUE(slow.step());
	EXPECT_EQ(asked(), (strings{"r" + path}));
	// It does not answer: the Tab goes on without, and nothing is remembered.
	hang();
	slow.begin(true, true, pause::waited);
	EXPECT_EQ(fish.spec("tool", &shell, &slow), nullptr);
	EXPECT_FALSE(slow.pending());

	// A pause may ask, for nobody typed the path.
	test_now += slow_paths::k_rest;
	slow.begin(false, true, pause::may_wait);
	EXPECT_EQ(fish.spec("tool", &shell, &slow), nullptr);
	ASSERT_TRUE(slow.step());
	answer();
	slow.begin(false, true, pause::waited);
	EXPECT_NE(fish.spec("tool", &shell, &slow), nullptr);
	// The entry is written in an answer too.
	EXPECT_TRUE(fish.stores_owed());
	EXPECT_FALSE(fish.store_step());
	EXPECT_FALSE(std::filesystem::exists(far + "/.cache"));
	ASSERT_TRUE(slow.step());
	slow.on_settled([](void* self) { (void)static_cast<fish_completions*>(self)->store_step(); }, &fish);
	answer();
	EXPECT_FALSE(fish.stores_owed());
	EXPECT_TRUE(std::filesystem::exists(far + "/.cache"));
}

// A user whose home is on a local disk is asked nothing, and waits for nothing.
TEST_F(UiSlowPaths, AHomeOnALocalDiskIsReadAtOnce) {
	const std::string path = near + "/.config/fish/completions/tool.fish";
	write_file(path);
	std::ofstream{path} << "complete -c tool -l verbose\n";
	shell.set_variable("HOME", near);
	shell.set_variable("XDG_CONFIG_HOME", near + "/.config");
	fish_completions fish;
	slow.begin(false, true, patience::may_wait);
	EXPECT_NE(fish.spec("tool", &shell, &slow), nullptr);
	EXPECT_TRUE(slow.settled(near));
	EXPECT_FALSE(slow.pending());
	EXPECT_FALSE(slow.step());
}

TEST_F(UiSlowPaths, AMountIsKnownByItsSpellingWithoutALook) {
	local_paths& table = slow.table();
	EXPECT_NE(table.spelled_on(far), nullptr);
	EXPECT_NE(table.spelled_on(far + "/not/there"), nullptr);
	EXPECT_EQ(table.spelled_on(far + "ther"), nullptr);
	EXPECT_EQ(table.spelled_on(near + "/link"), nullptr) << "a look would follow it";
	table.note_network(near);
	EXPECT_NE(table.spelled_on(near + "/link"), nullptr);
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

// The whole way of a Tab whose child is slow, and of one whose child is stopped.
TEST_F(UiSlowPaths, ALateAnswerIsForItsOwnLineAndNoChildIsLeft) {
	owned_highlighter highlighter;
	lesh::testing::fake_tty tty;
	loop_options options;
	options.manage_terminal = false;
	options.prompt = "> ";
	event_loop loop{tty.fds(), options};
	lesh_registry& reg = lesh::leshper::context_of(loop.editor()).actions();
	const std::string go = root + "/go";
	struct wiring {
		UiSlowPaths& test;
		event_loop& loop;
		std::string go;
		bool real = true;
		std::vector<pid_t> children{};
	} wired{*this, loop, go};
	slow.set_runner(
		[](void* self, const lesh::lua::run_spec& asked, slow_paths::done_fn then, void* data) {
			wiring& me = *static_cast<wiring*>(self);
			// The question itself, answered when the test says so.
			lesh::lua::run_spec late;
			for (const std::string& word :
			     {std::string{"/bin/sh"}, std::string{"-c"},
			      "until [ -e '" + me.go + "' ]; do sleep 0.01; done; exec \"$0\" \"$@\""})
				late.argv.emplace_back(word);
			for (const auto& word : asked.argv)
				late.argv.emplace_back(word);
			late.own_group = true;
			late.timeout = me.real ? 0 : 0.05;
			if (!me.loop.run_aside(late, me.test.state, then, data))
				return false;
			me.children.push_back(me.loop.aside_pid());
			return true;
		},
		&wired);
	slow.on_work([](void* self) noexcept { static_cast<wiring*>(self)->loop.owe_idle_work(); }, &wired);
	slow.on_answer(
		[](void* self, bool completion) noexcept {
			wiring& me = *static_cast<wiring*>(self);
			++me.test.answers;
			if (completion)
				me.loop.completion_source_done();
		},
		&wired);
	loop.set_idle_work([](void* self) { return !static_cast<wiring*>(self)->test.slow.step(); }, &wired);
	reg.host = &host;
	reg.completion.auto_open = false;
	loop.attach_registry(reg);
	struct : shell_side {
		std::int32_t execute(std::string_view) override { return 0; }
		std::int32_t port_call(std::string_view) override { return 0; }
	} executor;
	loop.attach_shell(executor, &host, nullptr, &shell);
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

	// Its own line.
	tty.type("cat " + far + "/te\t");
	ASSERT_TRUE(turn_until([&] { return loop.aside_active(); }));
	std::ofstream{go} << "";
	ASSERT_TRUE(turn_until([&] { return line() == "cat " + far + "/text "; })) << line();

	// ANOTHER LINE by the time it comes.
	std::filesystem::remove(go);
	test_now += slow_paths::k_good;
	const int before = answers;
	tty.type("\x15" "cat " + far + "/te\t");
	ASSERT_TRUE(turn_until([&] { return loop.aside_active(); }));
	tty.type("\x15" "echo " + far + "/te");
	ASSERT_TRUE(turn_until([&] { return line() == "echo " + far + "/te"; })) << line();
	std::ofstream{go} << "";
	ASSERT_TRUE(turn_until([&] { return answers == before + 1; }));
	for (int i = 0; i < 20; ++i)
		loop.turn(1);
	EXPECT_EQ(line(), "echo " + far + "/te");
	EXPECT_FALSE(loop.editor().pager.open);

	// AND ONE THAT IS STOPPED is reaped: this process has no child left.
	std::filesystem::remove(go);
	wired.real = false;
	test_now += slow_paths::k_good;
	tty.type("\x15" "cat " + far + "/te\t");
	ASSERT_TRUE(turn_until([&] { return answers == before + 2 && !loop.aside_active(); }));
	EXPECT_EQ(line(), "cat " + far + "/te");
	// By their pids: other suites in this process have children of their own. The
	// loop says them, as one stopped early may not have run a command yet.
	for (const pid_t pid : wired.children) {
		EXPECT_EQ(::waitpid(pid, nullptr, WNOHANG), -1);
		EXPECT_EQ(errno, ECHILD);
	}
	EXPECT_EQ(wired.children.size(), 3u);
}

} // namespace
