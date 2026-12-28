#include "leshper/abi.h"
#include "leshper/decode.h"
#include "leshper/editor.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/directory_cache.h"
#include "ui/fish_completion.h"
#include "ui/lua_complete_verbs.h"
#include "ui/line_context.h"
#include "ui/loop.h"
#include "ui/reactor_call.h"
#include "ui/reactors.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/panel.h"
#include "leshper/host.h"
#include "leshper/registry.h"
#include "leshnici/leshnici.h"
#include "lua/cache.h"
#include "lua/callbacks.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"
#include "ui/history/directories.h"
#include "ui/history/store.h"
#include "ui/editor_host.h"
#include "leshper/state.h"
#include "runtime/abi.h"
#include "runtime/expander.h"
#include "runtime/glob.h"
#include "runtime/shell_state.h"
#include "substrate/log.h"
#include "syntax/parser.h"

#include "project_fixture.h"
#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <poll.h>
#include <memory>
#include <cstddef>
#include <string>
#include <tuple>
#include <unistd.h>
#include <vector>

// Whether this build can count REAL mallocs. Only an ASan build can, which is
// the build the gate runs (`ctest --preset debug`), so the logger's cost rule is
// asserted exactly where it is asserted at all.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LESH_COUNTS_REAL_MALLOCS 1
#include <sanitizer/allocator_interface.h>
#endif
#endif

using namespace lesh;

// The allocation constraint, as tests rather than as a printout.
//
// The compass (tools/lesh_bench) shows the numbers; these assert the ones that
// must not change. Counts rather than timings, because a count is deterministic:
// it needs no quiet machine and it fails the same way on every run.
//
// A heap_allocations increase is the one that matters. It means the arena
// overflowed and fell back to malloc, which is the failure the whole design
// exists to avoid.

namespace {

class AllocationTest : public ::testing::Test {
protected:
	tl::buffer_pool pool{BUFFER_POOL_SIZE};

	void SetUp() override { tl::metrics::allocations().reset(); }

	static size_t heap() { return tl::metrics::allocations().heap_allocations; }
	static size_t pooled() { return tl::metrics::allocations().pool_allocations; }
};

} // namespace

TEST_F(AllocationTest, ParsingNeverFallsBackToTheHeap) {
	for (const char* src : {"echo",
	                        "echo hello world",
	                        "cat f | grep p | wc -l",
	                        "a && b || c",
	                        "cmd arg > out 2>&1",
	                        "ls -la -h -R /usr /var /etc /tmp",
	                        // A command substitution's interior is parsed recursively
	                        // (#104) - into the same arena, out of the same pool.
	                        "echo $(ls -l foo | grep bar)",
	                        "echo $(echo $(date)) \"$(uname -a)\""}) {
		tl::metrics::allocations().reset();
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src);
		EXPECT_EQ(heap(), 0u) << "parsing \"" << src << "\" fell back to malloc";
		EXPECT_GT(t.node_count(), 0u);
	}
}

TEST_F(AllocationTest, TheHighlightParseUnderTheShellsGrammarNeverFallsBackToTheHeap) {
	// #452: the highlighter parses every keystroke with the preset's options.
	class options_only final : public syntax::alias_source {
	public:
		explicit options_only(uint16_t options) : _options(options) {}
		bool lookup_alias(std::string_view, std::string_view&) const override { return false; }
		[[nodiscard]] uint16_t grammar_options() const noexcept override { return _options; }

	private:
		uint16_t _options;
	};
	const runtime::shell_state state;
	const options_only grammar{state.grammar_options()};
	for (const char* src : {"echo hello world", "e() { exit 7 }; echo hi", "for x (a b) { echo $x }",
	                        "repeat 3 echo x", "{ :; } always { :; }", "ls *(N) &>out",
	                        "diff <(ls a) =(ls b)", "echo $(echo $(date))"}) {
		tl::metrics::allocations().reset();
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src, &grammar, syntax::parse_context::reactor);
		EXPECT_EQ(heap(), 0u) << "parsing \"" << src << "\" fell back to malloc";
		EXPECT_FALSE(t.has_errors()) << src;
	}
}

// The words of a long `for` list fill the pool; the commands of its body still
// have one to run in (#334).
TEST_F(AllocationTest, ALongWordListLeavesTheLoopsBodyOffTheHeap) {
	std::string words;
	for (int i = 0; i < 1000; ++i)
		words += " word" + std::to_string(i);
	const auto cost_of = [&](std::string_view body) {
		const std::string source = "y=abc; for i in" + words + "; do " + std::string{body} + "; done";
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		runtime::shell_state state;
		runtime::tree_walking_executor ex{fresh, state};
		const syntax::tree t = syntax::parse(fresh, source);
		tl::metrics::allocations().reset();
		EXPECT_EQ(ex.run(t), 0);
		return heap();
	};
	const size_t one = cost_of("x=$y");
	EXPECT_LT(cost_of("x=$y; x=$y$i; : \"$x\"; x=${y%c}"), one + 100);
	EXPECT_LT(cost_of("for j in 1 2; do x=$y; done"), one + 100);
}

TEST_F(AllocationTest, ParseCostIsFlatInInputComplexity) {
	// Four blocks - nodes, children, tokens, scratch - regardless of what is being
	// parsed. If this grows, growth is no longer amortised and the arena is being
	// used as a general allocator.
	auto allocations_for = [](const char* src) {
		tl::metrics::allocations().reset();
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src);
		(void)t.node_count();
		return tl::metrics::allocations().pool_allocations;
	};

	const size_t simple = allocations_for("echo");
	const size_t complex_input = allocations_for("a b c | d e f && g h || i j > k 2>&1");
	EXPECT_EQ(simple, complex_input)
		<< "parse allocations should not scale with input complexity";
}

TEST_F(AllocationTest, LiteralWordsExpandWithoutAllocatingAtAll) {
	// The literal fast path. A word with no quoting, no expansion and no glob
	// characters is handed back as a view into the source. Most words in most
	// command lines are literal, so this is the common case, and paying an
	// allocation for it would defeat the constraint outright.
	tl::buffer_pool fresh{BUFFER_POOL_SIZE};
	const syntax::tree t = syntax::parse(fresh, "echo hello world");
	const syntax::node_index cmd = t.child_of(t[t.root()], 0);

	runtime::shell_state state;
	runtime::expander ex{fresh, state};
	tl::arena_array<std::string_view> fields{fresh, 8};

	tl::metrics::allocations().reset();
	for (uint32_t i = 0; i < t[cmd].children_count; ++i)
		ex.expand_word(t, t.child_of(t[cmd], i), fields);

	EXPECT_EQ(pooled(), 0u) << "literal words must expand with no allocation";
	EXPECT_EQ(heap(), 0u);
	ASSERT_EQ(fields.size(), 3u);
	EXPECT_EQ(fields[0], "echo");
}

TEST_F(AllocationTest, ExpansionNeverFallsBackToTheHeap) {
	runtime::shell_state state;
	std::ignore = state.set("VAR", "value");
	for (const char* src : {"echo $VAR", "echo pre$VAR-post", "echo \"a $VAR b\"",
	                        "echo '$VAR'", "echo $VAR$VAR"}) {
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src);
		const syntax::node_index cmd = t.child_of(t[t.root()], 0);

		tl::metrics::allocations().reset();
		runtime::expander ex{fresh, state};
		tl::arena_array<std::string_view> fields{fresh, 8};
		for (uint32_t i = 0; i < t[cmd].children_count; ++i)
			ex.expand_word(t, t.child_of(t[cmd], i), fields);

		EXPECT_EQ(heap(), 0u) << "expanding \"" << src << "\" fell back to malloc";
	}
}

TEST_F(AllocationTest, CaseFlagsAndClassesBeyondAsciiNeverFallBackToTheHeap) {
	// #397: (U) (L) (C), :u :l and [[:class:]] on text that is not ASCII read
	// the substrate's tables and write into the arena, as the ASCII path does.
	runtime::shell_state state;
	std::ignore = state.set("VAR", "t\xc3\xa9n\xc3\xa9" "breux \xce\xa9\xce\xbc\xce\xad \xc4\xb0 \xe2\xb1\xa5");
	for (const char* src : {"echo ${(U)VAR}", "echo ${(L)VAR}", "echo ${(C)VAR}", "echo ${VAR:u}",
	                        "echo ${VAR:l}", "echo ${VAR//[[:alpha:]]/x}", "echo ${VAR#[[:upper:]]}"}) {
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src);
		const syntax::node_index cmd = t.child_of(t[t.root()], 0);

		tl::metrics::allocations().reset();
		runtime::expander ex{fresh, state};
		tl::arena_array<std::string_view> fields{fresh, 8};
		for (uint32_t i = 0; i < t[cmd].children_count; ++i)
			ex.expand_word(t, t.child_of(t[cmd], i), fields);

		EXPECT_EQ(heap(), 0u) << "expanding \"" << src << "\" fell back to malloc";
		EXPECT_GE(fields.size(), 2u) << src;
	}
}

TEST_F(AllocationTest, LexingAllocatesNothingWhatsoever) {
	// The lexer owns no memory at all - that is what makes it safe to run on every
	// keystroke over a buffer the editor owns.
	tl::metrics::allocations().reset();
	syntax::lexer lx{"echo \"hello $USER\" | grep x > out"};
	while (lx.next().kind != syntax::token_kind::end) {}
	EXPECT_EQ(pooled(), 0u);
	EXPECT_EQ(heap(), 0u);
}

// ---------------------------------------------------------------------------
// The logger's half of the constraint (#109's cost rule, #120).
//
// The counters above see the ARENA - they answer "did the pool overflow into
// malloc". The logger allocates from neither: its buffers are thread-local
// arrays and its sinks are raw descriptors, so an accidental `std::string` on
// the logging path would be invisible to `heap()` and would still be exactly the
// defect the cost rule forbids.
//
// So this section counts REAL mallocs, through the sanitizer's own hook. That
// buys two things a replaced `operator new` would have cost: ASan keeps its
// allocator semantics intact for every other test in this binary, and the count
// includes allocations from inside libc++ rather than only the ones our code
// spells with `new`.
//
// The hook is process-wide once installed, and its cost outside a measured
// window is a relaxed load and a not-taken branch per allocation.
// ---------------------------------------------------------------------------

#ifdef LESH_COUNTS_REAL_MALLOCS

namespace {

std::atomic<size_t> g_mallocs{0};
std::atomic<bool> g_counting{false};

void note_malloc(const volatile void*, size_t) noexcept {
	if (g_counting.load(std::memory_order_relaxed))
		g_mallocs.fetch_add(1, std::memory_order_relaxed);
}
void note_free(const volatile void*) noexcept {}

// ONE INSTALL FOR THE WHOLE FILE, and it has to be one.
//
// ASan keeps a FIXED-SIZE array of malloc hooks - five, in compiler-rt - and
// `__sanitizer_install_malloc_and_free_hooks` APPENDS to it rather than
// replacing. A `static` inside the template below is per-INSTANTIATION, so it
// burned one slot per call site, and the sixth `mallocs_during` in the file
// silently got a zero back and then measured nothing at all. Found by adding
// the loop's two numbers below and watching them pass alone and fail in the
// full binary (#129).
const bool g_hooks_installed =
	__sanitizer_install_malloc_and_free_hooks(note_malloc, note_free) != 0;

// Every malloc the process makes while `work` runs.
template <typename Work>
size_t mallocs_during(Work&& work) {
	EXPECT_TRUE(g_hooks_installed) << "the sanitizer allocator hook is what this measures with";
	g_mallocs.store(0, std::memory_order_relaxed);
	g_counting.store(true, std::memory_order_relaxed);
	work();
	g_counting.store(false, std::memory_order_relaxed);
	return g_mallocs.load(std::memory_order_relaxed);
}

} // namespace

TEST_F(AllocationTest, TheMallocCounterCountsAMallocWhenThereIsOne) {
	// The positive control, and it is not optional: every assertion below is a
	// ZERO, and a broken instrument reports zero for everything. No gtest macro
	// inside the window - an assertion that allocated would be measuring itself.
	size_t observed = 0;
	const size_t counted = mallocs_during([&observed] {
		const std::string big(4096, 'x');
		observed = big.size();
	});
	EXPECT_EQ(observed, 4096u);
	EXPECT_GT(counted, 0u);
}

TEST_F(AllocationTest, FollowingTheLineAKeyAtATimeNeverReachesTheHeap) {
	// #455: the line's one parse, and where the cursor stands in it.
	const std::string line = "if true; then g log --oneline $(echo a | cat) \"$HOME\" >out; fi";
	class one_alias final : public syntax::alias_source {
	public:
		bool lookup_alias(std::string_view name, std::string_view& value) const override {
			value = "git --no-pager";
			return name == "g";
		}
	};
	const one_alias aliases;
	ui::line_context lines;
	ui::word_list words;
	syntax::cursor_role role{};
	const auto type_it = [&] {
		for (std::size_t i = 0; i <= line.size(); ++i) {
			const std::string_view typed = std::string_view{line}.substr(0, i);
			(void)lines.follow(typed, i);
			const ui::line_context::place at = lines.at(typed, i);
			ui::line_context::words_before(at.tree, at.facts, words);
		}
	};
	type_it();
	type_it();
	EXPECT_EQ(mallocs_during(type_it), 0u);
	EXPECT_EQ(lines.parses(), 3 * (line.size() + 1));
	// What an alias stands for is asked when a provider is, not on every key: the
	// parser's list of the aliases it is inside of is the one block it takes.
	const std::string_view typed = std::string_view{line}.substr(0, 20);
	(void)lines.stands_for(lines.at(typed, 20), aliases, role, words);
	EXPECT_LE(mallocs_during([&] { (void)lines.stands_for(lines.at(typed, 20), aliases, role, words); }),
	          1u);
	const std::string_view plain = "git log --oneline";
	EXPECT_EQ(mallocs_during([&] { (void)lines.stands_for(lines.at(plain, 17), aliases, role, words); }),
	          0u);
}

TEST_F(AllocationTest, LoggingOffAllocatesNothingAndEvaluatesNothing) {
	// #109's cost rule, as the number it is stated in. Every level times every
	// category, with an argument that both allocates and counts itself - so the
	// two ways this can go wrong, evaluating early and formatting early, are told
	// apart by which of the two expectations below fails.
	log::shutdown();

	int evaluations = 0;
	std::string held;
	const auto expensive = [&evaluations, &held]() -> const char* {
		++evaluations;
		held = std::string(4096, 'x');
		return held.c_str();
	};

	const size_t counted = mallocs_during([&] {
		for (int in = 0; in < static_cast<int>(log::category::count_); ++in) {
			for (int of = 1; of < static_cast<int>(log::level::count_); ++of) {
				LESH_LOG(static_cast<log::level>(of), static_cast<log::category>(in), "%s",
				         expensive());
			}
		}
	});

	EXPECT_EQ(counted, 0u) << "a disabled log allocated";
	EXPECT_EQ(evaluations, 0) << "a disabled log evaluated its arguments";
}

TEST_F(AllocationTest, LoggingOffCostsTheCommandPathNoHeapAllocation) {
	// THE ASSERTION THE TICKET ASKS FOR, isolated so it can only be about the
	// hook. A signal event is the one input the editor deliberately does nothing
	// with - no buffer change, no effect pushed, no pending input drained - so
	// every allocation this counts belongs to `log_event` and to nothing else.
	//
	// It goes non-zero the moment somebody builds a record, formats a message, or
	// copies a string on the way to the gate check instead of past it.
	using namespace lesh::leshper;
	log::shutdown();

	state s;
	step(s, signal_event{28});   // warm: the first turn touches lazily-built state

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i)
			step(s, signal_event{28});
	});
	EXPECT_EQ(counted, 0u) << "the event hook allocates with logging off";
}

TEST_F(AllocationTest, EvenLoggingOnFormatsWithoutTheHeap) {
	// Not required by the cost rule - a user who turned logging on has accepted
	// its cost - but it is the property the fixed thread-local buffers exist to
	// have, and "a log line that reallocates is an allocation-gate suspect" is
	// only checkable here.
	// A private scratch directory rather than a fixed name in the shared one:
	// parallel agents run this binary at the same time (#60).
	const lesh::testing::temp_path scratch;
	const std::string text = scratch.file("log");
	const std::string replay = scratch.file("replay.jsonl");
	ASSERT_TRUE(log::configure(
		log::settings_from_env("trace", text.c_str(), replay.c_str(), nullptr, nullptr), {}));
	ASSERT_TRUE(log::enabled(log::level::info, log::category::exec));
	ASSERT_TRUE(log::recording());

	// Warm what initialises once: the timezone database `localtime_r` reads, and
	// this thread's cached id.
	LESH_LOG(log::level::info, log::category::exec, "warm %d", 0);
	log::record{log::category::event}.text("kind", "warm").commit();

	const size_t counted = mallocs_during([] {
		for (int i = 0; i < 200; ++i)
			LESH_LOG(log::level::info, log::category::exec, "line %d of %s", i, "a session");
		for (int i = 0; i < 200; ++i)
			log::record{log::category::event}
				.text("kind", "key")
				.number("cp", int64_t{97})
				.flag("named", false)
				.commit();
	});
	EXPECT_EQ(counted, 0u) << "formatting a log line reached the heap";

	log::shutdown();
}

// --- The exported environment (#288) ---------------------------------------
//
// The envp an external command is handed is cached in the parent. Before #288
// every launch built it in the child - about two mallocs per exported variable
// per command. What the launch path asks for is `environment_block()`, with an
// empty prefix for a command that has none; warm and unchanged, it is free.

namespace {

void export_many(runtime::shell_state& state, int count) {
	for (int i = 0; i < count; ++i)
		ASSERT_TRUE(state.set_exported("ALLOC_ENV_" + std::to_string(i),
		                               "a value long enough to be on the heap " +
		                                   std::to_string(i)));
}

} // namespace

TEST_F(AllocationTest, AWarmUnchangedEnvironmentBuildsNothing) {
	runtime::shell_state state;
	export_many(state, 64);
	(void)state.environment_block();  // warm: the first launch builds it
	const uint64_t built = state.environment_rebuilds();
	char** seen = nullptr;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i)
			seen = state.environment_block(std::span<const std::string_view>{});
	});
	EXPECT_EQ(counted, 0u) << "a warm launch's environment reached the heap";
	EXPECT_EQ(state.environment_rebuilds(), built);
	EXPECT_EQ(seen, state.environment_block());
}

TEST_F(AllocationTest, OneExportedAssignmentIsOneRebuildOfAtMostTwoAllocations) {
	runtime::shell_state state;
	export_many(state, 64);
	(void)state.environment_block();
	const uint64_t built = state.environment_rebuilds();
	// Outside the window: the variable's own storage is the table's cost.
	ASSERT_TRUE(state.set_exported("ALLOC_ENV_NEW", "one more exported value, on the heap"));
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			(void)state.environment_block();
	});
	EXPECT_LE(counted, 2u) << "a rebuild is one byte buffer and one pointer vector";
	EXPECT_EQ(state.environment_rebuilds(), built + 1);
}

// `local x` of a name with no global binding, in a function called in a loop
// (#350 stage 2): the node map made a node at `local` and freed it at return,
// one malloc per local per call. The name table's free list hands the same slot
// back, so a warm call allocates nothing.
TEST_F(AllocationTest, AWarmLocalOfAFreshNameAllocatesNothing) {
	runtime::shell_state state;
	const auto call = [&state] {
		state.enter_function_scope();
		(void)state.make_local("loop_local");
		(void)state.make_local("a_local_name_longer_than_the_inline_room");
		(void)state.set("loop_local", "1");
		state.leave_function_scope();
	};
	call();  // warm: the scope stacks and the slots grow once
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i)
			call();
	});
	EXPECT_EQ(counted, 0u) << "a warm `local` of a fresh name reached the heap";
	std::string_view gone;
	EXPECT_FALSE(state.lookup("loop_local", gone));
}

// #331 phase 2: the layer a `$( )` will run in costs nothing to open and
// close, and a write of a short value inside one copies into warm stacks.
TEST_F(AllocationTest, AWarmEmptyLayerAllocatesNothing) {
	runtime::shell_state state;
	(void)state.set("kept", "1");
	const auto layer = [&state] {
		ASSERT_TRUE(state.enter_layer());
		(void)state.leave_layer();
	};
	layer();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i)
			layer();
	});
	EXPECT_EQ(counted, 0u) << "entering and leaving an empty layer reached the heap";
}

TEST_F(AllocationTest, AWarmLayerWriteOfAShortValueAllocatesNothing) {
	runtime::shell_state state;
	(void)state.set("kept", "parent");
	const auto layer = [&state] {
		ASSERT_TRUE(state.enter_layer());
		(void)state.set("kept", "child");
		(void)state.set("fresh_in_layer", "1");
		(void)state.leave_layer();
	};
	layer();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i)
			layer();
	});
	EXPECT_EQ(counted, 0u) << "a warm layer's save-on-first-write reached the heap";
	std::string_view v;
	ASSERT_TRUE(state.lookup("kept", v));
	EXPECT_EQ(v, "parent");
	EXPECT_FALSE(state.lookup("fresh_in_layer", v));
}

TEST_F(AllocationTest, AWarmPrefixOverlayAllocatesNothing) {
	runtime::shell_state state;
	export_many(state, 64);
	const std::string_view prefix[] = {"ALLOC_ENV_3=overridden", "ALLOC_PREFIX=1"};
	(void)state.environment_block(prefix);  // warm: the overlay's buffers grow once
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			(void)state.environment_block(prefix);
	});
	EXPECT_EQ(counted, 0u) << "a warm `x=1 cmd` overlay reached the heap";
}

// --- The event loop (#129) -------------------------------------------------
//
// HERE RATHER THAN IN ui_loop_tests.cpp, and the reason is the instrument:
// ASan permits ONE malloc-hook pair per process, and this file claims it. A
// second `__sanitizer_install_malloc_and_free_hooks` in another translation
// unit does not fail loudly, it just never counts - which would be a green
// allocation test measuring nothing. So the loop's two numbers live beside
// every other number the gate asserts.

namespace {

// A pipe standing in for a terminal, the way ui_loop_tests.cpp drives the
// loop everywhere: never the process's own tty.
class loop_over_a_pipe {
public:
	explicit loop_over_a_pipe(bool truecolor = false) {
		[&] { ASSERT_EQ(::pipe(_in), 0); }();
		[&] { ASSERT_EQ(::pipe(_out), 0); }();
		::fcntl(_in[0], F_SETFL, O_NONBLOCK);
		::fcntl(_out[0], F_SETFL, O_NONBLOCK);
		ui::loop_options options;
		options.manage_terminal = false;
		options.prompt = "> ";
		if (truecolor)
			options.capabilities.colors = leshper::color_depth::truecolor;
		_loop = std::make_unique<ui::event_loop>(ui::loop_fds{_in[0], _out[1]},
		                                             std::move(options));
		_loop->enter_read();
	}
	~loop_over_a_pipe() {
		_loop.reset();
		for (int fd : {_in[0], _in[1], _out[0], _out[1]})
			::close(fd);
	}

	loop_over_a_pipe(const loop_over_a_pipe&) = delete;
	loop_over_a_pipe& operator=(const loop_over_a_pipe&) = delete;

	[[nodiscard]] ui::event_loop& loop() const { return *_loop; }

	// Bytes into the pipe the loop reads as its terminal.
	void type(std::string_view bytes) const {
		[&] {
			ASSERT_EQ(::write(_in[1], bytes.data(), bytes.size()),
			          static_cast<ssize_t>(bytes.size()));
		}();
	}

	void drain_output() const { (void)output(); }

	[[nodiscard]] std::string output() const {
		std::string all;
		char chunk[4096];
		for (ssize_t n; (n = ::read(_out[0], chunk, sizeof(chunk))) > 0;)
			all.append(chunk, static_cast<std::size_t>(n));
		return all;
	}

private:
	int _in[2]{-1, -1};
	int _out[2]{-1, -1};
	std::unique_ptr<ui::event_loop> _loop;
};

} // namespace

TEST_F(AllocationTest, AWarmIdleLoopTurnCostsNoHeap) {
	// N-2 for the loop's OWN machinery: the pollfd array, the read buffer, the
	// event vector, the signal-number vector and the blitter's output string are
	// all members with capacity taken in the constructor, and this is what says
	// so.
	//
	// It measures THE LOOP, not the editor. The editor's two former per-keystroke
	// costs are gone and each has its own number below: `step` returning
	// `effects` by value as a `std::vector` (`AKeystrokeStepCostsNoHeap`), and
	// `apply_edit`'s undo entry owning its texts in fresh allocations
	// (`ATypedCharacterCostsTheEditorNoHeap`, #173).
	loop_over_a_pipe driven;
	for (int i = 0; i < 4; ++i)
		driven.loop().turn(0);

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			driven.loop().turn(0);
	});
	EXPECT_EQ(counted, 0u) << "an idle loop turn reached the heap";
}

TEST_F(AllocationTest, DispatchingTheWatchTopicCostsNoHeap) {
	// #247: the topic is a fixed array of registrations, so neither attaching a
	// consumer, re-targeting one nor draining every one of them in a turn may
	// reach the allocator.
	struct counted_pipe {
		int fds[2]{-1, -1};
		std::size_t runs = 0;
		static void on_readable(void* userdata) {
			auto* self = static_cast<counted_pipe*>(userdata);
			++self->runs;
			char sink[16];
			while (::read(self->fds[0], sink, sizeof(sink)) > 0) {
			}
		}
	};
	std::array<counted_pipe, ui::event_loop::kMaxWatches> pipes;
	for (counted_pipe& one : pipes) {
		ASSERT_EQ(::pipe(one.fds), 0);
		ASSERT_EQ(::fcntl(one.fds[0], F_SETFL, O_NONBLOCK), 0);
	}

	loop_over_a_pipe driven;
	for (int i = 0; i < 4; ++i)
		driven.loop().turn(0);

	std::size_t attached = 0;
	const size_t counted = mallocs_during([&] {
		for (counted_pipe& one : pipes)
			attached += driven.loop().attach_watch(one.fds[0], &counted_pipe::on_readable, &one)
			                ? 1
			                : 0;
		// The same consumer again: a re-target, in place.
		(void)driven.loop().attach_watch(pipes[0].fds[0], &counted_pipe::on_readable, &pipes[0]);
		for (int round = 0; round < 10; ++round) {
			for (counted_pipe& one : pipes)
				(void)::write(one.fds[1], "x", 1);
			driven.loop().turn(0);
		}
	});
	EXPECT_EQ(attached, pipes.size());
	EXPECT_EQ(counted, 0u) << "the watch topic reached the heap";
	for (counted_pipe& one : pipes) {
		EXPECT_GT(one.runs, 0u);
		driven.loop().detach_watch(&one);
		::close(one.fds[0]);
		::close(one.fds[1]);
	}
}

TEST_F(AllocationTest, ATimerExpiryCostsNoHeap) {
	// N-2 ON THE ONE PATH THAT REPEATS FOREVER (#168). A `{time}` prompt arms a
	// one-second timer for the life of the session, so every byte the expiry path
	// allocates is a malloc and a free per second until the shell exits.
	//
	// The first shape of the timer effect and event carried the action's NAME as a
	// `std::string` - one allocation to arm and one on every fire. They carry an
	// interned handle now (`registry::timer_actions`), and the name is resolved by
	// an indexed read at dispatch and only there, which is what this counts.
	//
	// THE NAME IS DELIBERATELY LONGER THAN A SHORT STRING. libc++ keeps up to 22
	// bytes inside the object, so a name shorter than that would have passed under
	// the old `std::string` shape too and this test would have asserted nothing.
	//
	// THE ACTION IS DELIBERATELY UNREGISTERED. What is asserted is the CHANNEL -
	// notice, event, dispatch attempt - and not what an action does once it runs:
	// a dispatch that reaches a real action allocates for reasons `step` and
	// `apply_edit` own (see the idle-turn test above), and folding those in here
	// would measure something else and assert nothing.
	loop_over_a_pipe driven;
	leshper::registry& actions = context_of(driven.loop().editor()).actions();
	driven.loop().attach_registry(actions);

	std::uint64_t id = 0;
	ASSERT_EQ(lesh_timer_start(&actions, 1, "nobody_registered_this_long_action_name", &id), LESH_OK);

	// Warm: the arm is taken, the first paint happens, and every reused buffer
	// takes its capacity - including the ones only an expiry touches, which is why
	// this spins until the timer has actually come due at least twice rather than
	// turning a fixed number of times (a zero-timeout turn is faster than a
	// millisecond, so a fixed count would measure a table that never fired).
	for (int i = 0; i < 200000 && driven.loop().timer_dispatches() < 2u; ++i)
		driven.loop().turn(0);
	driven.drain_output();
	ASSERT_GE(driven.loop().timer_dispatches(), 2u);

	const std::size_t before = driven.loop().timer_dispatches();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 200000 && driven.loop().timer_dispatches() < before + 3; ++i)
			driven.loop().turn(0);
	});
	EXPECT_GE(driven.loop().timer_dispatches(), before + 3)
		<< "the timer never came due; the count below would be measuring nothing";
	EXPECT_EQ(counted, 0u) << "a timer expiry reached the heap";

	EXPECT_EQ(lesh_timer_stop(&actions, id), LESH_OK);
}

// --- An animating reactor's frame (#424) ------------------------------------

namespace {

// The rainbow word, in C: one span per byte, its style picked from a table
// interned before the first frame by the virtual tick, and a rerun asked for
// on every frame. What a Lua reactor animating with `req:again` does, minus the
// interpreter.
struct rainbow {
	std::array<std::uint32_t, 8> wheel{};
	std::size_t frames = 0;
};

std::int32_t rainbow_frame(lesh_request* request, void* userdata) {
	auto& self = *static_cast<rainbow*>(userdata);
	std::uint64_t tick = 0;
	lesh_request_tick(request, &tick);
	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	for (std::size_t i = 0; i < length; ++i)
		lesh_emit_span(request, i, i + 1, self.wheel[(tick + i) % self.wheel.size()]);
	lesh_request_wake_in(request, 1);
	++self.frames;
	return LESH_OK;
}

} // namespace

TEST_F(AllocationTest, AnAnimatingReactorsFrameCostsNoHeap) {
	// #424's acceptance: a reactor that runs again every tick through
	// `lesh_request_wake_in` reaches the heap zero times per frame on lesh's
	// side - the one deadline, the timer send, the snapshot into the lane's own
	// storage, the compute, the apply, the sweep and the paint.
	//
	// EVERY FRAME CHANGES EVERY SPAN'S STYLE, so the sweep and the paint have
	// real work each time; the line is the same, so their storage is warm.
	rainbow wheel;  // before the loop: `~event_loop` drains the emitters, which reads it
	loop_over_a_pipe driven;
	leshper::registry& actions = context_of(driven.loop().editor()).actions();
	driven.loop().attach_registry(actions);
	for (std::size_t i = 0; i < wheel.wheel.size(); ++i) {
		char name[16];
		std::snprintf(name, sizeof(name), "rainbow_%zu", i);
		ASSERT_EQ(lesh_style_intern(&actions, name, &wheel.wheel[i]), LESH_OK);
	}
	ASSERT_EQ(lesh_reactor_register(&actions, "rainbow", LESH_EVENT_BUFFER_CHANGED,
	                                &rainbow_frame, &wheel),
	          LESH_OK);

	const auto wait_turn = [&] {
		int timeout = driven.loop().poll_timeout_ms();
		if (timeout < 0 || timeout > 50)
			timeout = 50;
		driven.loop().turn(timeout);
	};

	driven.type("lesh is a shell");
	for (int i = 0; i < 400 && driven.loop().reactor_reruns("rainbow") < 6u; ++i)
		wait_turn();
	driven.drain_output();
	ASSERT_GE(driven.loop().reactor_reruns("rainbow"), 6u) << "the reactor never animated";

	const std::size_t before = driven.loop().reactor_reruns("rainbow");
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 400 && driven.loop().reactor_reruns("rainbow") < before + 10; ++i)
			wait_turn();
	});
	driven.drain_output();
	EXPECT_GE(driven.loop().reactor_reruns("rainbow"), before + 10)
		<< "the frames never came; the count below would be measuring nothing";
	EXPECT_EQ(counted, 0u) << "an animating reactor's frame reached the heap";
}

// --- The shell-state reactor's round (the reorg cleanup; #201) -------------

namespace {

// The highlighter's shape without the highlighter: one span over the line, which
// is what makes the batch's vectors real rather than empty.
std::int32_t one_span_reactor(lesh_request* request, void*) {
	std::size_t length = 0;
	lesh_request_buffer_length(request, &length);
	if (length > 0)
		lesh_emit_span(request, 0, length, LESH_STYLE_NONE + 1);
	return LESH_OK;
}

} // namespace

TEST_F(AllocationTest, AWarmShellReactorRoundCostsNoHeap) {
	// THE ONE REACTOR EVERY SESSION RUNS. ADR-0009 runs the highlighter where
	// shell state is owned, because it reads the alias, function and builtin
	// tables - so this round happens once per keystroke for the whole life of a
	// shell.
	//
	// AND IT IS TWO CALLS NOW (#201). It was post-take-serve-reply-drain-recycle
	// across a thread; `event_loop::run_shell_reactor_here` is `take_snapshot`
	// into a retained member and `run_reactor_here` out of it, which is what this
	// drives. The three things that keep it at zero are unchanged and each was
	// separately worth a malloc per keystroke: the snapshot is ASSIGNED into
	// storage the caller already has rather than built and moved, the batch's
	// vectors are CLEARED rather than replaced, and `run_reactor_here` HANDS THE
	// BUFFER BACK when the reactor returns instead of letting the token's
	// destructor free what it borrowed.
	//
	// WHAT IS NOT MEASURED HERE is the apply and the `step` that follows, which
	// `ApplyingAWarmHighlightBatchCostsNoHeap` and `AKeystrokeStepCostsNoHeap`
	// pin separately - so a regression lands on the number that named it.
	//
	// THE LINE IS LONGER THAN A SHORT STRING (libc++ keeps 22 bytes inside the
	// object) and every round uses the same one, so a zero means capacity was
	// reused rather than never needed.
	using namespace lesh::leshper;
	log::shutdown();

	state s;
	apply_edit(s, position{}, position{},
	           "git log --oneline --graph --decorate --all | head -40");

	// The loop's two members, by the same names.
	ui::request_snapshot snapshot;
	reactor_batch batch;
	const std::atomic<bool> superseded{false};
	std::size_t rounds = 0;

	const auto round = [&] {
		ui::take_snapshot(snapshot, s, LESH_EVENT_BUFFER_CHANGED);
		snapshot.host = nullptr;
		ui::run_reactor_here("highlighter", &one_span_reactor, nullptr, snapshot,
		                     superseded, batch);
		++rounds;
	};

	// Warm: the snapshot's buffer, the batch's span vector and its reactor name
	// all take their capacity in the first few rounds.
	for (int i = 0; i < 4; ++i)
		round();
	ASSERT_EQ(rounds, 4u) << "the rounds below would be measuring nothing";
	ASSERT_EQ(batch.spans.size(), 1u) << "the reactor emitted nothing to keep";

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	EXPECT_EQ(counted, 0u) << "a warm shell-state reactor round reached the heap";
	EXPECT_EQ(rounds, 104u);
}

// --- The keystroke path (the reorg cleanup) --------------------------------

TEST_F(AllocationTest, AKeystrokeStepCostsNoHeap) {
	// `effects` USED TO BE A `std::vector`, and `step` returns it BY VALUE. So
	// every key pressed cost one malloc and one free for a list that is almost
	// always two elements long. It is `inline_vector<effect, 8>` now - eight
	// being four per dispatch times the two dispatches an operator-pending verb
	// takes - and this is the number that says so.
	//
	// A CURSOR MOTION AND NOT AN INSERT. An insertion is warm only once the
	// undo history's storage has seen a line as long, which is a warm-up of its
	// own; `ATypedCharacterCostsTheEditorNoHeap` below owns that number (#173),
	// and folding it in here would make this test fail for a reason it does not
	// exist for.
	//
	// The line is long enough that the motions have somewhere to go, and the pair
	// of them returns the cursor to where it started, so the hundred rounds below
	// are a hundred identical rounds rather than a walk off the end.
	using namespace lesh::leshper;

	state s;
	apply_edit(s, position{}, position{}, "echo hello world");

	// BACKWARD, AND ONLY BACKWARD. Every forward motion in the default table is
	// one of #140's accept-suggestion-or-move actions, which reads the proposal
	// store and allocates there - a real cost, and not this channel's. So the
	// cursor is put back by assignment, which is two integers and costs nothing,
	// and the KEY under measurement is `backward_char`: bound, dispatched,
	// moving, and therefore emitting the `render_request` this counts the
	// carriage of.
	for (int i = 0; i < 8; ++i) {
		s.cursor = s.buffer.end_position();
		(void)step(s, key_event::of(named_key::left));
	}

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i) {
			s.cursor = s.buffer.end_position();
			(void)step(s, key_event::of(named_key::left));
		}
	});
	EXPECT_EQ(counted, 0u) << "a cursor-motion keystroke reached the heap";
}

TEST_F(AllocationTest, ATypedCharacterCostsTheEditorNoHeap) {
	// #173. Every key that types recorded an undo entry, and the entry cost the
	// heap three ways: the first key of a run allocated its step's own
	// `std::vector` of records (and grew the step vector), and every coalesced
	// key after it appended to the record's own `std::string`, which reallocated
	// each time it outgrew its capacity. Nothing of it was ever reused, because
	// the history outlived the line.
	//
	// The history is flat now - one text arena, one record vector, one vector of
	// step boundaries - and the loop resets it at accept, keeping the storage.
	// So the WHOLE run is measured, first key included: after a few lines of the
	// same length, typing one more costs nothing.
	//
	// THE LINE IS LONGER THAN A SHORT STRING (libc++ keeps 22 bytes inside the
	// object), so a zero means capacity was reused rather than never needed.
	using namespace lesh::leshper;
	log::shutdown();

	state s;
	const std::string line = "git log --oneline --graph --decorate --all | head -40";
	const auto type_line = [&] {
		for (const char c : line)
			(void)step(s, key_event::of(static_cast<char32_t>(c)));
	};
	// What `accept_current_line` does to the editor.
	const auto accept = [&] {
		apply_edit(s, position{}, s.buffer.end_position(), "");
		s.undo.reset();
	};

	for (int i = 0; i < 4; ++i) {
		type_line();
		accept();
	}

	const size_t counted = mallocs_during([&] { type_line(); });
	EXPECT_EQ(counted, 0u) << "typing a line on a warm editor reached the heap";
	EXPECT_EQ(std::string{s.buffer.text()}, line);
	EXPECT_EQ(s.undo.step_count(), 1u) << "the run was recorded, and as one step";

	// And the accept that follows is warm too: it records the clear into the
	// same arena before resetting it.
	EXPECT_EQ(mallocs_during([&] { accept(); }), 0u) << "the accept reached the heap";
}

TEST_F(AllocationTest, EditingALineOnAWarmEditorCostsNoHeap) {
	// #350 stage 6b. `ATypedCharacterCostsTheEditorNoHeap` covers the insert;
	// this covers the rest of what a hand does to a line: delete back a
	// character and a word, kill to either end, yank it back, undo, move to the
	// start. Each of those writes the buffer, the undo arena or the kill store,
	// and all three are leshtl containers that keep their capacity, so after a
	// few lines of the same shape the next one costs nothing.
	using namespace lesh::leshper;
	log::shutdown();

	state s;
	const std::string line = "git log --oneline --graph --decorate --all | head -40";
	const key_modifiers ctrl{.ctrl = true};
	const auto press = [&](char32_t c, key_modifiers with = {}) {
		(void)step(s, key_event::of(c, with));
	};
	const auto edit_line = [&] {
		for (const char c : line)
			press(static_cast<char32_t>(c));
		for (int i = 0; i < 3; ++i)
			press(U'w', ctrl);                              // delete_backward_word
		press(U'y', ctrl);                                  // yank
		for (int i = 0; i < 5; ++i)
			(void)step(s, key_event::of(named_key::backspace));
		press(U'_', ctrl);                                  // undo
		press(U'_', ctrl);
		for (int i = 0; i < 4; ++i)
			(void)step(s, key_event::of(named_key::left));
		press(U'k', ctrl);                                  // kill_line
		press(U'a', ctrl);                                  // beginning_of_line
		press(U'y', ctrl);
		press(U'u', ctrl);                                  // unix_line_discard
		press(U'u', ctrl);
	};
	// What `accept_current_line` does to the editor.
	const auto accept = [&] {
		apply_edit(s, position{}, s.buffer.end_position(), "");
		s.undo.reset();
	};

	std::string edited;
	for (int i = 0; i < 4; ++i) {
		edit_line();
		edited = std::string{s.buffer.text()};
		accept();
	}
	ASSERT_NE(edited, line) << "the edits below would be measuring nothing";

	const size_t counted = mallocs_during([&] { edit_line(); });
	EXPECT_EQ(counted, 0u) << "editing a line on a warm editor reached the heap";
	EXPECT_EQ(std::string{s.buffer.text()}, edited) << "the measured round edited differently";
}

TEST_F(AllocationTest, DecodingKittyKeysAndTerminalReportsCostsNoHeap) {
	// #278: the `CSI ... u` grammar is parsed into fixed-size fields and the
	// query's answers are one bit each, so a warm decoder - its held-prefix
	// string and the caller's event vector both at capacity - allocates nothing
	// for a kitty key, a release, a keypad key, a non-Latin Ctrl chord, a legacy
	// key between them, or the two reports.
	using namespace lesh::leshper;
	input_decoder decoder;
	std::vector<event> out;
	out.reserve(64);
	constexpr std::string_view keys = "\x1B[97;5u\x1B[103:71;6:1u\x1B[27u\x1B[46:62;4u"
	                                  "\x1B[57414u\x1B[1089::99;5u\x1B[97;5:3u"
	                                  "x\x1B[1;5D\x1B[?1u\x1B[?62;22c";
	const auto round = [&] {
		decoder.feed(keys, {}, out);
		out.clear();
		(void)decoder.take_reports();
	};
	round();
	decoder.feed(keys, {}, out);
	ASSERT_EQ(out.size(), 8u) << "the decode below would be measuring something else";
	out.clear();

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	EXPECT_EQ(counted, 0u) << "decoding kitty keys reached the heap";
}

// --- The fan-out (#202, where the submit path was) -------------------------

namespace {

// A reactor that does nothing, so what is measured is the CHANNEL and the token
// mint and not a reactor's own work.
std::int32_t idle_reactor(lesh_request*, void*) { return LESH_OK; }

} // namespace

TEST_F(AllocationTest, TwoReactorFibersAddNothingToWhatAKeystrokeAlreadyCost) {
	// THE TICKET'S OWN NUMBER, AND IT IS A DELTA (#202). What the ticket asks is
	// that the steady-state keystroke "must not allocate more than before", and the
	// honest way to say that is to run the SAME keystroke through two loops that
	// differ in one thing - whether any reactor is registered - and compare.
	//
	// WHY A DELTA AND NOT ONLY A ZERO: when this landed a keystroke through the
	// real loop cost TWO mallocs per key that had nothing to do with fibers. They
	// were blamed on `input_decoder::feed`; they were the repaint's fresh
	// `surface` - its cells and its row flags - and #293's double buffer took
	// them to zero, which the absolute pin at the bottom now says. The isolated
	// compute is pinned at zero separately by `AWarmShellReactorRoundCostsNoHeap`,
	// and the editor's own half by `AKeystrokeStepCostsNoHeap`; this is the
	// channel between them, and its contribution is what this measures.
	//
	// EACH HALF OF THAT ZERO WAS SEPARATELY WORTH A MALLOC PER KEYSTROKE, and each
	// is a decision this test is the pin for:
	//
	//   - the snapshot is ASSIGNED into the lane's own storage (`take_snapshot`),
	//     never built at the call site and moved in;
	//   - the slot carries the EVENT MASK and not the snapshot, because
	//     `slot<T>::send` takes `T` by value and a moved-from `std::string` has
	//     given its capacity away - so the lane owns two snapshots and SWAPS them
	//     at `recv`, which is where the compute's storage comes back;
	//   - `run_reactor_here` HANDS THE BUFFER BACK when the reactor returns rather
	//     than letting the token's destructor free what it borrowed;
	//   - the batch's vectors are SWAPPED into the decoration layer rather than
	//     copied, so the storage cycles both ways.
	//
	// A CURSOR MOTION AND NOT AN INSERT, for the reason
	// `AKeystrokeStepCostsNoHeap` gives: an insertion's cost depends on how
	// warm the undo history is, which is not this channel's. So the key is Ctrl-B -
	// `backward_char`, one byte, no escape sequence to disambiguate - the cursor is
	// put back by assignment between rounds (two integers), and the reactors are
	// registered for `cursor_moved`.
	//
	// THE LINE IS LONGER THAN A SHORT STRING (libc++ keeps 22 bytes inside the
	// object) and every round uses the same one, so a matching pair of numbers
	// means capacity was reused rather than never needed.
	using namespace lesh::leshper;
	log::shutdown();

	// How many mallocs 100 identical keystrokes cost a loop with `reactors`
	// reactors registered, and how many computes those keystrokes reached.
	const auto measure = [&](int reactors, std::size_t& computes) {
		registry reg;
		if (reactors >= 1) {
			EXPECT_EQ(lesh_reactor_register(&reg, "highlighter", LESH_EVENT_CURSOR_MOVED,
			                                &idle_reactor, nullptr),
			          LESH_OK);
		}
		if (reactors >= 2) {
			EXPECT_EQ(lesh_reactor_register(&reg, "autosuggester", LESH_EVENT_CURSOR_MOVED,
			                                &idle_reactor, nullptr),
			          LESH_OK);
		}
		loop_over_a_pipe driven;
		driven.loop().attach_registry(reg);
		apply_edit(driven.loop().editor(), position{}, position{},
		           "git log --oneline --graph --decorate --all | head -40");
		const position end = driven.loop().editor().buffer.end_position();

		const auto round = [&] {
			driven.loop().editor().cursor = end;
			driven.type("\x02");
			(void)driven.loop().turn(0);
		};
		// Warm: the two lanes, their fibers, their snapshots and their batches all
		// take their capacity here. The fibers are SPAWNED in one of these rounds,
		// which mmaps a stack - not a malloc, and once.
		for (int i = 0; i < 8; ++i)
			round();
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				round();
		});
		computes = driven.loop().reactor_computes("highlighter");
		return counted;
	};

	std::size_t none_computed = 0;
	std::size_t both_computed = 0;
	const size_t without = measure(0, none_computed);
	const size_t with = measure(2, both_computed);

	EXPECT_EQ(none_computed, 0u) << "the control loop ran a reactor";
	EXPECT_GE(both_computed, 100u) << "the rounds did not each reach the reactor";
	EXPECT_EQ(with, without)
		<< "two reactor fibers added " << (with - without)
		<< " allocations to a keystroke that already cost " << without;
	// AND THE ABSOLUTE NUMBER IS PINNED TOO, so that a cost cannot grow behind the
	// delta: zero since #293 (two per key before it, the repaint's surface). A
	// change here is a finding either way and belongs in whatever moves it, not
	// in a number nobody re-derives.
	EXPECT_EQ(without, 0u) << "a keystroke's own allocation count moved";
}

// --- The reactor channel and the completion channel (#168 Phase B) ---------

TEST_F(AllocationTest, ApplyingAWarmHighlightBatchCostsNoHeap) {
	// THE APPLY, ISOLATED FROM THE COMPUTE, AND IT IS ZERO. #168 Phase B moved
	// the highlighter and the autosuggester out of the editor and into `src/ui/`;
	// what stayed is the half that takes their answer - `apply_batch`,
	// `decorations::rebuild`, `state::proposals` - and this is the number that
	// says the editor's half of a keystroke reaches the heap not at all.
	//
	// IT WAS NOT ZERO UNTIL THIS TICKET. `rebuild` declared its three sweep
	// buffers as locals and `_texts` was cleared and rebuilt, so a warm line cost
	// three mallocs for the sweep plus one per redrawn suggestion, per reactor,
	// per character typed. The buffers are members cleared in place now
	// (`decorations::rebuild_scratch`) and `_texts` is assigned over rather than
	// cleared, so the steady state grows nothing.
	//
	// COMPUTING may allocate and does: a parse, a `$PATH` sweep, a history walk.
	// All of it is the host's now and none of it is inside the window below.
	//
	// TWO LAYERS, BECAUSE THERE ARE TWO REACTORS. The highlighter's batch is
	// spans; the autosuggester's is a virtual text and a proposal. A keystroke
	// applies one of each, and the two go into different layers - so measuring
	// only one of them would miss the flattening `rebuild` does across both.
	//
	// PING-PONG RATHER THAN A REPEATED APPLY. `apply_batch` SWAPS: the batch goes
	// home carrying the storage the layer had. Applying two batches alternately
	// therefore rotates their storage through the layer, which is exactly the
	// steady state a keystroke produces. THE PRIMER exists because of that swap:
	// the layer starts with EMPTY vectors, and without one apply to push those out
	// of the rotation the empty set would keep coming back round, `_texts` would
	// shrink to nothing every other turn, and the string it had grown would be
	// freed and reallocated - measuring the warm-up, not the steady state.
	using namespace lesh::leshper;

	state s;
	s.gen.bump();

	const auto painted_batch = [&](const char* reactor) {
		reactor_batch batch;
		batch.reactor = reactor;
		batch.computed_against = s.gen;
		// NESTED AND OVERLAPPING ON PURPOSE: `rebuild`'s edge sweep is what the
		// scratch buffers are for, and a set of disjoint spans would never enter
		// it. This is the shape `paint_segments` emits for a quoted run with an
		// expansion inside it.
		for (std::size_t i = 0; i < 8; ++i)
			batch.spans.push_back(
				decoration_span{i * 4, i * 4 + 9, static_cast<std::uint32_t>(i + 1)});
		return batch;
	};
	const auto suggested_batch = [&] {
		reactor_batch batch;
		batch.reactor = "autosuggester";
		batch.computed_against = s.gen;
		// Long enough to miss libc++'s inline buffer, so a `_texts` that cleared
		// instead of assigning would show up as one malloc per apply.
		batch.texts.push_back(
			virtual_text{32, "a suggestion long enough not to fit inline", 7});
		batch.proposals.push_back(proposal{
			LESH_PROPOSAL_AUTOSUGGESTION, "a history entry long enough not to fit inline"});
		return batch;
	};

	reactor_batch painted_a = painted_batch("highlighter");
	reactor_batch painted_b = painted_batch("highlighter");
	reactor_batch suggested_primer = suggested_batch();
	reactor_batch suggested_a = suggested_batch();
	reactor_batch suggested_b = suggested_batch();

	// Warm. The primer pushes the layer's initial empty vectors out of the
	// rotation and is not used again; the four applies after it give every
	// rotating buffer, and every buffer `rebuild` keeps, the capacity a line of
	// this size needs.
	ASSERT_TRUE(apply_batch(s, painted_a));
	ASSERT_TRUE(apply_batch(s, suggested_primer));
	for (int i = 0; i < 2; ++i) {
		ASSERT_TRUE(apply_batch(s, painted_b));
		ASSERT_TRUE(apply_batch(s, suggested_a));
		ASSERT_TRUE(apply_batch(s, painted_a));
		ASSERT_TRUE(apply_batch(s, suggested_b));
	}
	ASSERT_EQ(s.marks.texts().size(), 1u) << "the suggestion is not on screen; nothing is measured";
	ASSERT_FALSE(s.marks.spans().empty()) << "no spans painted; the sweep never ran";
	ASSERT_FALSE(s.proposals.empty()) << "no proposal applied; half the channel is untested";

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1000; ++i) {
			(void)apply_batch(s, painted_b);
			(void)apply_batch(s, suggested_a);
			(void)apply_batch(s, painted_a);
			(void)apply_batch(s, suggested_b);
		}
	});
	EXPECT_EQ(counted, 0u) << "applying a warm reactor batch reached the heap";
}

namespace {

// A host that has ALREADY DECIDED. `carry_out` hands back a view of a list built
// once in the constructor and never touched again, which is what makes the
// window below leshper's own cost and nothing else's - the real completer walks
// directories and the shell's tables, and none of that is what #168 Phase B
// changed.
class settled_host final : public lesh::leshper::host {
public:
	settled_host() {
		for (int i = 0; i < 32; ++i)
			_candidates.push_back(lesh::leshper::pager_candidate{
				"a-candidate-name-long-enough-not-to-fit-inline-" + std::to_string(i),
				lesh::leshper::pager_kind::word});
	}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}

	// The history overload keeps the base's "no history" (#253).
	using lesh::leshper::host::carry_out;
	[[nodiscard]] bool carry_out(const lesh::leshper::want_completion& what,
	                             lesh::leshper::completion_candidates& answer) override {
		answer.computed_against = what.computed_against;
		answer.items = _candidates.data();
		answer.count = _candidates.size();
		answer.replace_from = what.cursor;
		answer.replace_to = what.cursor;
		return true;
	}

private:
	std::vector<lesh::leshper::pager_candidate> _candidates;
};

// One action that asks and reads back, the way `complete_word` does.
std::int32_t ask_and_read(lesh_editor* editor, const lesh_invocation*, void*) {
	std::size_t count = 0;
	if (lesh_complete(editor, &count) != LESH_OK)
		return LESH_ERR_INVAL;
	std::size_t from = 0;
	std::size_t to = 0;
	(void)lesh_completion_range(editor, &from, &to);
	char text[256];
	for (std::size_t i = 0; i < count; ++i) {
		std::size_t length = 0;
		std::uint32_t kind = 0;
		(void)lesh_completion_candidate(editor, i, text, sizeof(text), &length, &kind);
	}
	return LESH_OK;
}

} // namespace

TEST_F(AllocationTest, ACompletionRoundTripCostsLeshperNoHeap) {
	// THE OTHER HALF OF PHASE B'S CHANNEL RULE, and the number that says the move
	// was worth making. `lesh_complete` used to fill a `completion_result` LIVING
	// INSIDE `lesh_editor` - a `std::vector<pager_candidate>`, every candidate's
	// text copied into the editor handle on every Tab. The candidates are the
	// host's storage now and what crosses is `want_completion` out and
	// `completion_candidates` back: a generation, a pointer, three sizes, and the
	// compiler's `is_trivially_copyable_v` on both.
	//
	// THE HOST IS PRE-DECIDED ON PURPOSE. What a real completer costs is a readdir
	// and a `$PATH` sweep, which #168 Phase B did not change and which the ticket
	// explicitly leaves to the host. What is measured here is the crossing.
	using namespace lesh::leshper;

	registry actions;
	settled_host host;
	actions.host = &host;
	ASSERT_EQ(lesh_action_register(&actions, "ask_and_read", ask_and_read, nullptr), LESH_OK);

	loop_harness harness{actions};
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                 std::string("a line with something being completed at the end"));
	s.cursor = s.buffer.end_position();
	s.gen.bump();

	// Warm: the handle's staging string takes the buffer's capacity, the keymap
	// and the dispatch path touch what they lazily build.
	for (int i = 0; i < 4; ++i)
		ASSERT_EQ(harness.invoke(s, "ask_and_read", invocation{}).status, LESH_OK);

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 200; ++i)
			(void)harness.invoke(s, "ask_and_read", invocation{});
	});
	EXPECT_EQ(counted, 0u) << "a completion round trip reached the heap on leshper's side";
}

TEST_F(AllocationTest, TypingWithTheAutomaticPopupOnOrOffCostsNoHeap) {
	// #453. On, a typed word also raises `popup_pause`, a plain effect, and an
	// open popup whose host cannot filter it is marked stale: the completer runs
	// on the pause and not on the key. Off, one branch.
	using namespace lesh::leshper;
	log::shutdown();
	for (const bool on : {false, true}) {
		state s;
		registry& reg = context_of(s).actions();
		settled_host host;
		reg.host = &host;
		reg.completion.auto_open = on;
		const std::string line = "git log --oneline --graph --decorate --all | head -40";
		std::size_t pauses = 0;
		const auto type_line = [&](std::string_view text) {
			for (const char c : text)
				for (const effect& one : step(s, key_event::of(static_cast<char32_t>(c))))
					pauses += std::holds_alternative<popup_pause>(one) ? 1 : 0;
		};
		const auto accept = [&] {
			apply_edit(s, position{}, s.buffer.end_position(), "");
			s.undo.reset();
		};
		for (int i = 0; i < 4; ++i) {
			type_line(line);
			accept();
		}
		pauses = 0;
		EXPECT_EQ(mallocs_during([&] { type_line(line); }), 0u) << on;
		EXPECT_EQ(pauses > 0, on);
		accept();
		if (!on)
			continue;
		type_line("git lo");
		(void)step(s, timer_fired{0, intern_timer_action(reg, "popup_open_automatically")});
		ASSERT_TRUE(s.pager.showing());
		EXPECT_EQ(mallocs_during([&] { type_line("g--oneline"); }), 0u) << "over an open popup";
		EXPECT_TRUE(s.pager.showing());
	}
}

// Tab held down in an open list: each press swaps the name in the line, and that
// is one undo step however long it is held.
TEST_F(AllocationTest, SwappingTheNameInTheLineCostsNoHeap) {
	using namespace lesh::leshper;
	log::shutdown();
	const lesh::testing::temp_path scratch;
	for (int i = 0; i < 300; ++i)
		std::ofstream{scratch.file((i % 2 == 0 ? "name-" : "name-longer-than-it-has-inline-")
		                           + std::to_string(i))} << "x";
	lesh::ui::directory_cache cache;
	lesh::ui::shell_completer completer{nullptr, cache};
	lesh::ui::editor_host host{nullptr, &completer, &cache};
	state s;
	s.columns = 80;
	s.rows = 24;
	registry& reg = context_of(s).actions();
	reg.host = &host;
	reg.completion.menu = complete_menu::popup;
	std::string tab;
	ASSERT_TRUE(parse_key_notation("<Tab>", tab));
	context_of(s).keymaps().find(keymap_registry::emacs)->bind(tab, "complete_word");
	apply_edit(s, position{}, position{}, "cat " + scratch.dir() + "/n");
	s.cursor = s.buffer.end_position();
	const std::string typed{s.buffer.text()};
	cluster_pool pool;
	layout reused;
	const auto press = [&] {
		(void)step(s, key_event::of(U'\t'));
		layout_input in = input_for(s, "$ ");
		lay_out(pool, in, reused);
	};
	press();
	ASSERT_TRUE(s.pager.written);
	const std::size_t steps = s.undo.step_count();
	for (int i = 0; i < 310; ++i)
		press();
	const std::size_t reads = cache.reads();
	EXPECT_EQ(mallocs_during([&] {
		for (int i = 0; i < 600; ++i)
			press();
	}), 0u);
	EXPECT_EQ(cache.reads(), reads);
	EXPECT_EQ(s.undo.step_count(), steps);
	(void)step(s, key_event::of(U'\x1b'));
	EXPECT_EQ(s.buffer.text(), typed);
}

// #457: a letter and a Backspace in the open automatic popup filter the list in
// the key's turn - the real host and completer over a real directory, and the
// frame laid out and drawn after it.
TEST_F(AllocationTest, AKeyThatFiltersTheAutomaticPopupCostsNoHeap) {
	using namespace lesh::leshper;
	log::shutdown();
	const lesh::testing::temp_path scratch;
	for (int i = 0; i < 300; ++i)
		std::ofstream{scratch.file((i % 2 == 0 ? "name-" : "nasty-a-name-longer-than-it-has-inline-")
		                           + std::to_string(i))} << "x";
	for (const bool fuzzy : {false, true}) {
		lesh::ui::directory_cache cache;
		lesh::ui::shell_completer completer{nullptr, cache};
		lesh::ui::editor_host host{nullptr, &completer, &cache};
		state s;
		s.columns = 80;
		s.rows = 24;
		registry& reg = context_of(s).actions();
		reg.host = &host;
		reg.completion.auto_open = true;
		reg.completion.fuzzy = fuzzy;
		apply_edit(s, position{}, position{}, "cat " + scratch.dir() + "/");
		s.cursor = s.buffer.end_position();
		// Fuzzy from its first letters on: `a` starts no name, and `e` is in all.
		const std::string_view opened = fuzzy ? "ame" : "n";
		const std::string_view typed = fuzzy ? "-1" : "ame-1";
		for (const char c : opened)
			(void)step(s, key_event::of(static_cast<char32_t>(c)));
		(void)step(s, timer_fired{0, intern_timer_action(reg, "popup_open_automatically")});
		ASSERT_TRUE(s.pager.showing()) << fuzzy;
		give_automatic_popup_its_keys(s);
		cluster_pool pool;
		layout reused;
		bool followed = true;
		const auto key = [&](char32_t which) {
			(void)step(s, key_event::of(which));
			followed = followed && s.pager.showing() && !s.pager.stale;
			layout_input in = input_for(s, "$ ");
			lay_out(pool, in, reused);
		};
		const auto there_and_back = [&] {
			for (const char c : typed)
				key(static_cast<char32_t>(c));
			for (std::size_t i = 0; i < typed.size(); ++i)
				key(0x7F);
		};
		const std::size_t before = s.pager.candidates.size();
		// Ten rounds of undo records too: each key adds one, whatever the popup does.
		for (int i = 0; i < 10; ++i)
			there_and_back();
		s.undo.reset();
		ASSERT_NE(reused.popup_rect.rows, 0u);
		const std::size_t reads = cache.reads();
		EXPECT_EQ(mallocs_during([&] {
			for (int i = 0; i < 10; ++i)
				there_and_back();
		}), 0u) << fuzzy;
		EXPECT_TRUE(followed) << fuzzy;
		EXPECT_EQ(cache.reads(), reads);
		EXPECT_EQ(s.pager.candidates.size(), before);
	}
}

TEST_F(AllocationTest, AWarmLoopRepaintAllocatesNothing) {
	// #293. The loop double-buffers its layout: it lays out into the frame
	// before last, diffs against the last, and swaps - so a repaint of a frame
	// no larger than the last two reaches no heap. Before #293 this was a
	// constant per repaint, the fresh `surface` every `lay_out` minted.
	//
	// Layout-as-value (#123) still holds: `lay_out` resets every field of the
	// layout it is handed before it reads anything, so the frame is a function
	// of the input alone. `LeshperLayoutReuse` asserts that half.
	loop_over_a_pipe driven;
	for (int i = 0; i < 4; ++i)
		driven.loop().render();
	driven.drain_output();

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 150; ++i)
			driven.loop().render();
	});
	EXPECT_EQ(counted, 0u) << "a warm repaint reached the heap";
}

TEST_F(AllocationTest, ASynchronizedKeystrokeRepaintAllocatesNothing) {
	// #411: the bracket is sixteen bytes in the buffer the frame already has,
	// and a frame that writes nothing takes its begin back out.
	loop_over_a_pipe driven;
	driven.loop().tty().assume_synchronized_output(true);
	leshper::state& s = driven.loop().editor();
	const auto key = [&](int i) {
		const leshper::position end = s.buffer.end_position();
		if (i % 2 == 0)
			leshper::apply_edit(s, end, end, "x");
		else
			leshper::apply_edit(s, leshper::position::from_byte_offset(end.byte_offset() - 1),
			                    end, "");
		s.cursor = s.buffer.end_position();
	};
	for (int i = 0; i < 8; ++i) {
		key(i);
		driven.loop().render();
	}
	driven.drain_output();
	std::size_t total = 0;
	for (int i = 0; i < 100; ++i) {
		key(i);
		total += mallocs_during([&] { driven.loop().render(); });
		driven.drain_output();
	}
	EXPECT_EQ(total, 0u) << "a bracketed keystroke repaint reached the heap";
}

namespace {

// Renders `times` frames, calling `change` before each, and answers how many
// mallocs the RENDERS made - the change itself is outside the window, since an
// edit's undo entry is the editor's cost and not the repaint's. The output is
// drained between frames so the pipe never fills.
template <typename Change>
size_t render_mallocs(const loop_over_a_pipe& driven, int times, Change&& change) {
	size_t total = 0;
	for (int i = 0; i < times; ++i) {
		change(i);
		total += mallocs_during([&] { driven.loop().render(); });
		driven.drain_output();
	}
	return total;
}

// Puts `text` in the editor's buffer with the cursor at its end.
void set_buffer(leshper::state& s, std::string_view text) {
	leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), text);
	s.cursor = s.buffer.end_position();
}

} // namespace

TEST_F(AllocationTest, ARepaintThatChangesTheFrameAllocatesNothingOnceWarm) {
	// The empty diff above is the cheap case. These are frames that DIFFER
	// from the one before - a key typed, a cursor moved, a selection moved -
	// in each shape the layout has: one line, a soft-wrapped line, a
	// multi-line buffer, an open completion menu and an autosuggestion. Every
	// one of them is a keystroke's repaint, and every one is zero once both
	// buffers have held a frame that size.
	struct shape {
		const char* name;
		std::function<void(leshper::state&)> set;
		std::function<void(leshper::state&, int)> change;
	};
	const auto type_and_erase = [](leshper::state& s, int i) {
		if (i % 2 == 0) {
			leshper::apply_edit(s, s.buffer.end_position(), s.buffer.end_position(), "x");
		} else {
			const leshper::position end = s.buffer.end_position();
			leshper::apply_edit(s, leshper::position::from_byte_offset(end.byte_offset() - 1),
			                    end, "");
		}
		s.cursor = s.buffer.end_position();
	};
	const auto move_cursor = [](leshper::state& s, int i) {
		s.cursor = i % 2 == 0 ? s.buffer.begin_position() : s.buffer.end_position();
	};
	std::vector<shape> shapes{
		{"one line", [](leshper::state& s) { set_buffer(s, "echo one two | grep three"); },
		 type_and_erase},
		{"soft-wrapped",
		 [](leshper::state& s) { set_buffer(s, std::string(300, 'w')); }, type_and_erase},
		{"multi-line",
		 [](leshper::state& s) { set_buffer(s, "for f in *\ndo\n  echo \"$f\"\ndone"); },
		 move_cursor},
		{"completion menu",
		 [](leshper::state& s) {
			 set_buffer(s, "ls ");
			 s.pager.open = true;
			 for (const char* name : {"alpha", "beta", "gamma", "delta", "epsilon", "zeta",
			                          "eta", "theta", "iota", "kappa", "lambda", "mu"})
				 s.pager.candidates.push_back({name, leshper::pager_kind::file});
		 },
		 [](leshper::state& s, int i) {
			 s.pager.selected = static_cast<std::size_t>(i) % s.pager.candidates.size();
		 }},
		{"Ctrl-R picker",
		 [](leshper::state& s) {
			 set_buffer(s, "draft");
			 leshper::picker_state& picker = s.picker;
			 picker.active = true;
			 picker.label = "global";
			 picker.query = "git";
			 picker.cursor = 3;
			 for (const char* one : {"git status --short", "git log\n--oneline", "git\tdiff",
			                         "git commit -m 'a message long enough to clip'"}) {
				 picker.rows.push_back({one, static_cast<std::uint32_t>(picker.spans.size()), 1});
				 picker.spans.push_back({0, 3});
			 }
			 picker.row_count = picker.rows.size();
			 picker.total = 40;
		 },
		 [](leshper::state& s, int i) {
			 s.picker.selected = static_cast<std::size_t>(i) % s.picker.row_count;
			 s.picker.cursor = static_cast<std::size_t>(i) % 4;
		 }},
		{"autosuggestion",
		 [](leshper::state& s) {
			 set_buffer(s, "git com");
			 lesh::tl::vector<leshper::decoration_span> spans{leshper::decoration_span{0, 3, 1}};
			 lesh::tl::vector<leshper::virtual_text> texts{
				 leshper::virtual_text{7, "mit -m \"a message\"", 1}};
			 s.marks.apply("autosuggester", spans, texts);
		 },
		 move_cursor},
	};

	for (const shape& one : shapes) {
		SCOPED_TRACE(one.name);
		loop_over_a_pipe driven;
		leshper::state& s = driven.loop().editor();
		s.columns = 80;
		s.rows = 24;
		one.set(s);
		s.gen.bump();
		const auto change = [&](int i) {
			one.change(s, i);
			s.gen.bump();
		};
		// Warm: both buffers take a frame of each of the two pictures, the
		// blitter's output string its capacity, the pool every cluster.
		(void)render_mallocs(driven, 8, change);

		EXPECT_EQ(render_mallocs(driven, 100, change), 0u)
			<< "a keystroke's repaint reached the heap";
	}
}

TEST_F(AllocationTest, AResizeAllocatesOnlyForASizeLargerThanAnySeen) {
	// A resize repaints from the frame's top rather than diffing, and asks
	// `lay_out` once more for where that top now is (`frame_top_above_cursor`,
	// into a third reused layout). Growing past every frame so far is the one
	// time the buffers must grow; going back and forth between sizes already
	// seen costs nothing at all.
	loop_over_a_pipe driven;
	leshper::state& s = driven.loop().editor();
	set_buffer(s, "printf '%s\\n' one two three four five six seven eight nine ten");
	s.gen.bump();
	const auto resize_to = [&](std::uint16_t columns, std::uint16_t rows) {
		s.columns = columns;
		s.rows = rows;
	};
	resize_to(40, 10);
	(void)render_mallocs(driven, 4, [](int) {});

	// Larger than anything so far: the buffers grow, and the first repaint at
	// the new size is where they do it.
	EXPECT_GT(render_mallocs(driven, 1, [&](int) { resize_to(200, 60); }), 0u)
		<< "a zero here would mean nothing grew, so the resizes below prove nothing";
	(void)render_mallocs(driven, 4, [](int) {});

	// Back and forth between seen sizes, a resize every frame.
	EXPECT_EQ(render_mallocs(driven, 40,
	                         [&](int i) {
		                         if (i % 2 == 0)
			                         resize_to(40, 10);
		                         else
			                         resize_to(200, 60);
	                         }),
	          0u)
		<< "a resize to a size already seen reached the heap";
}

TEST_F(AllocationTest, ALineThatOutgrowsTheBuffersAllocatesThenIsWarmAgain) {
	// A line that grows past the rows both buffers have held needs bigger
	// cells once - per buffer, so on two repaints - and is then as free as
	// before.
	loop_over_a_pipe driven;
	leshper::state& s = driven.loop().editor();
	s.columns = 40;
	s.rows = 24;
	set_buffer(s, "short");
	s.gen.bump();
	(void)render_mallocs(driven, 4, [](int) {});

	const size_t growing = render_mallocs(driven, 1, [&](int) {
		set_buffer(s, std::string(200, 'g'));  // five rows where there was one
		s.gen.bump();
	});
	EXPECT_GT(growing, 0u) << "the frame grew past both buffers and nothing was allocated";

	(void)render_mallocs(driven, 2, [](int) {});
	EXPECT_EQ(render_mallocs(driven, 50,
	                         [&](int i) {
		                         s.cursor = i % 2 == 0 ? s.buffer.begin_position()
		                                               : s.buffer.end_position();
		                         s.gen.bump();
	                         }),
	          0u)
		<< "the grown line stayed expensive";
}

namespace {

// A `shell_knowledge` holding a fixed set of variables and nothing else - what a
// session that set its colours in `~/.leshrc` looks like to the repaint.
//
// NOT `testing::fake_knowledge`. That one records every name it is asked about
// into a vector, which is an allocation per repaint per id: correct for the
// suites that assert on WHAT was asked, and the wrong instrument entirely for a
// file that counts mallocs. This one answers and remembers nothing.
class settled_variables final : public ui::shell_knowledge {
public:
	void set(std::string name, std::string value) {
		_variables.insert_or_assign(std::move(name), std::move(value));
	}

	[[nodiscard]] ui::command_kind classify(std::string_view) const override {
		return ui::command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view&) const override { return false; }
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = _variables.find(name);
		if (found == _variables.end())
			return false;
		out = found->second;
		return true;
	}

private:
	std::map<std::string, std::string, std::less<>> _variables;
};

class silent_shell final : public ui::shell_side {
public:
	std::int32_t execute(std::string_view) override { return 0; }
	std::int32_t port_call(std::string_view) override { return 0; }
};

} // namespace

TEST_F(AllocationTest, AThemeOverrideHeldConstantCostsTheRepaintNothing) {
	// #216's number, and the reason the overlay is shaped the way it is. The
	// user's colours are shell variables read LIVE - every repaint asks the shell
	// what `LESH_COLOR_KEYWORD` is now - and the whole design risk of that model is
	// that "live" turns into a string built, copied or parsed per frame.
	//
	// It does not, and this is what says so. Per repaint per interned id: one
	// lookup in the shell's own map (a transparent hash, so no key is constructed)
	// and one `string_view` compare against bytes the loop already owns. The
	// derived name was built once when the id was interned; the last-seen value is
	// copied only when it changes.
	//
	// WHAT THIS DOES NOT PROVE, said out loud so nobody leans on it: that a value
	// is parsed only when it changes. `parse_style` is `constexpr` and reaches no
	// heap, and re-assigning a string that already has the capacity does not
	// either, so a re-parse per frame would be invisible here. That claim is the
	// loop's `theme_specs_parsed` counter's, asserted in `UiLoopTheme`. What is
	// here is the other half: no string is BUILT per frame - not the derived name,
	// not a map key, not a copy of the value.
	//
	// BOTH A VALID AND A REFUSED SPEC ARE HELD, so neither branch of the parse can
	// be the one that allocates, and both values are longer than any small-string
	// buffer so a fresh string could not hide inside one.
	//
	// AND A THIRD ID WITH NO VARIABLE AT ALL, which is the ordinary case for
	// almost every name: absent, was absent, nothing to do and nothing to touch.
	using namespace lesh::leshper;

	loop_over_a_pipe driven;
	registry& reg = context_of(driven.loop().editor()).actions();
	std::uint32_t keyword = 0;
	std::uint32_t comment = 0;
	std::uint32_t untouched = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "keyword", &keyword), LESH_OK);
	ASSERT_EQ(lesh_style_intern(&reg, "comment", &comment), LESH_OK);
	ASSERT_EQ(lesh_style_intern(&reg, "string.single", &untouched), LESH_OK);

	settled_variables knowledge;
	knowledge.set("LESH_COLOR_KEYWORD", "bright-magenta.bold.underline");
	knowledge.set("LESH_COLOR_COMMENT", "not-a-colour.nor-is-this.nor-this-either");

	silent_shell shell;
	driven.loop().attach_registry(reg);
	driven.loop().attach_shell(shell, nullptr, nullptr, &knowledge);

	leshper::state& s = driven.loop().editor();
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(),
	                 std::string("one two three"));
	s.cursor = s.buffer.end_position();
	lesh::tl::vector<leshper::decoration_span> spans{
		leshper::decoration_span{0, 3, keyword},
		leshper::decoration_span{4, 7, comment},
		leshper::decoration_span{8, 13, untouched},
	};
	lesh::tl::vector<leshper::virtual_text> texts;
	s.marks.apply("test", spans, texts);
	s.gen.bump();

	// Warm: the first repaint derives three names, copies two values, parses both
	// and takes every capacity the render path wants. Everything after it is the
	// steady state this is about.
	for (int i = 0; i < 4; ++i)
		driven.loop().render();
	driven.drain_output();

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			driven.loop().render();
	});
	// The loop's own repaint is zero (#293, the pin above), so the overlay's
	// contribution is the whole count, and it must be none.
	EXPECT_EQ(counted, 0u) << "reading the theme's variables allocated on the repaint path";
}

TEST_F(AllocationTest, ADerivedAndLinkedThemeCostsAKeyNothing) {
	// #381 follow-up, the hard rule: links, derived colours and the terminal's
	// answers are resolved when an input changes, into pens a paint indexes. A
	// key and its repaint under a theme of chains, derivations and links -
	// `popup.hint` to `panel.hint` to `ui.hint`, a colour mixed from another
	// role's lightened background - allocate nothing.
	using namespace lesh::leshper;

	loop_over_a_pipe driven;
	registry& reg = context_of(driven.loop().editor()).actions();
	std::uint32_t keyword = 0;
	std::uint32_t linked = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "keyword", &keyword), LESH_OK);
	ASSERT_EQ(lesh_style_intern(&reg, "popup.hint", &linked), LESH_OK);

	settled_variables knowledge;
	knowledge.set("LESH_COLOR_UI_FLOAT", "+darken(#1e1e2e,0.02)");
	knowledge.set("LESH_COLOR_UI_MENU_SELECTION", "#ffffff+lighten(ui.float.bg,0.12).bold");
	knowledge.set("LESH_COLOR_UI_HINT", "mix(ui.menu.selection.bg,#89b4fa,40%).italic");
	knowledge.set("LESH_COLOR_KEYWORD", "saturate(ui.hint.fg,0.2)+alpha(#ffffff,ui.float.bg,0.1)");

	silent_shell shell;
	driven.loop().attach_registry(reg);
	driven.loop().attach_shell(shell, nullptr, nullptr, &knowledge);

	leshper::state& s = driven.loop().editor();
	apply_edit(s, position{}, position{}, "for x in one two; do echo $x; done");
	lesh::tl::vector<leshper::decoration_span> spans{
		leshper::decoration_span{0, 3, keyword},
		leshper::decoration_span{4, 5, linked},
	};
	lesh::tl::vector<leshper::virtual_text> texts;
	s.marks.apply("test", spans, texts);
	s.gen.bump();
	const position end = s.buffer.end_position();
	const auto round = [&] {
		driven.loop().editor().cursor = end;
		driven.type("\x02");
		(void)driven.loop().turn(0);
		driven.loop().render();
	};
	for (int i = 0; i < 8; ++i)
		round();
	driven.drain_output();
	const std::uint64_t resolved = driven.loop().theme_resolutions();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	EXPECT_EQ(counted, 0u) << "a key under a derived theme allocated";
	EXPECT_EQ(driven.loop().theme_resolutions(), resolved) << "a key resolved the theme";
}

TEST_F(AllocationTest, TheAdaptiveDefaultThemeCostsAKeyNothing) {
	// The default theme once the terminal has answered its colours (owner,
	// 2026-12-21): the card, the tinted selection and the accent are derived
	// at the answer, and a key under them allocates nothing and resolves
	// nothing.
	using namespace lesh::leshper;

	loop_over_a_pipe driven{/*truecolor=*/true};
	registry& reg = context_of(driven.loop().editor()).actions();
	std::uint32_t floating = 0;
	std::uint32_t selection = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "popup", &floating), LESH_OK);
	ASSERT_EQ(lesh_style_intern(&reg, "popup.selection.extra", &selection), LESH_OK);

	settled_variables knowledge;
	silent_shell shell;
	driven.loop().attach_registry(reg);
	driven.loop().attach_shell(shell, nullptr, nullptr, &knowledge);
	driven.loop().expect_terminal_colors();
	driven.type("\x1b]10;rgb:cdcd/d6d6/f4f4\x07\x1b]11;rgb:1e1e/1e1e/2e2e\x07");
	(void)driven.loop().turn(0);

	leshper::state& s = driven.loop().editor();
	apply_edit(s, position{}, position{}, "for x in one two; do echo $x; done");
	lesh::tl::vector<leshper::decoration_span> spans{
		leshper::decoration_span{0, 3, floating},
		leshper::decoration_span{4, 5, selection},
	};
	lesh::tl::vector<leshper::virtual_text> texts;
	s.marks.apply("test", spans, texts);
	s.gen.bump();
	const position end = s.buffer.end_position();
	const auto round = [&] {
		driven.loop().editor().cursor = end;
		driven.type("\x02");
		(void)driven.loop().turn(0);
		driven.loop().render();
	};
	driven.loop().invalidate();
	for (int i = 0; i < 8; ++i)
		round();
	const std::string painted = driven.output();
	ASSERT_NE(painted.find("48;2;44;44;61"), std::string::npos) << "the card was not derived: " << painted;
	const std::uint64_t resolved = driven.loop().theme_resolutions();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	EXPECT_EQ(counted, 0u) << "a key under the adaptive default allocated";
	EXPECT_EQ(driven.loop().theme_resolutions(), resolved) << "a key resolved the theme";
}

TEST_F(AllocationTest, PaintingDecorationsAddsNothingToWhatALayoutAlreadyCosts) {
	// #141's half of the repaint pin above, and the reason `decoration.h`
	// normalizes at application time rather than in the walk.
	//
	// Into a reused layout (#293) a warm `lay_out` is zero, and HIGHLIGHTING
	// KEEPS IT ZERO: the spans arrive sorted and disjoint, so the walk resolves
	// a pen with a cursor that only moves forward and needs no scratch
	// structure, and the virtual text is painted straight out of the storage
	// the batch already carries. So the same picture with a dozen spans and a
	// suggestion in it costs nothing either. A count would mean the walk grew a
	// container.
	leshper::cluster_pool pool;

	lesh::tl::vector<leshper::decoration_span> spans;
	for (std::size_t word = 0; word < 12; ++word)
		spans.push_back(leshper::decoration_span{word * 3, word * 3 + 2, 1});
	// One nested pair as well, so the normal form is doing real work.
	spans.push_back(leshper::decoration_span{4, 20, 1});
	lesh::tl::vector<leshper::virtual_text> texts{leshper::virtual_text{38, " --colour", 1}};
	leshper::decorations marks;
	marks.apply("highlighter", spans, texts);

	leshper::style_table table;
	table.bind(1, leshper::style{leshper::color::of_rgb(0x5F, 0xAF, 0x5F)});

	leshper::layout_input plain;
	plain.columns = 40;
	plain.rows = 6;
	plain.buffer = "echo one two three four five six seven";
	plain.cursor = leshper::position::from_byte_offset(38);
	leshper::layout_input decorated = plain;
	decorated.marks = &marks;
	decorated.theme = &table;

	leshper::layout reused;
	for (int i = 0; i < 4; ++i) {
		lay_out(pool, plain, reused);
		lay_out(pool, decorated, reused);
	}

	const auto cost = [&](const leshper::layout_input& in) {
		return mallocs_during([&] {
			for (int i = 0; i < 20; ++i)
				lay_out(pool, in, reused);
		});
	};
	// The control: a layout minted fresh does allocate, so a zero below is the
	// reuse and not a broken hook.
	EXPECT_GT(mallocs_during([&] { (void)lay_out(pool, plain); }), 0u);
	EXPECT_EQ(cost(plain), 0u) << "a warm layout into a reused one reached the heap";
	EXPECT_EQ(cost(decorated), 0u) << "painting the decorations reached the heap";
}

// A sample overlay producer written against the ABI alone (#270): a multi-row
// ASCII box while the whole buffer is exactly `lesh`, nothing on any other line.
constexpr std::string_view kSampleBox =
	" _           _\n"
	"| | ___  ___| |__\n"
	"| |/ _ \\/ __| '_ \\\n"
	"| |  __/\\__ \\ | | |\n"
	"|_|\\___||___/_| |_|\n"
	"a sample box";

int32_t sample_overlay(lesh_request* request, void*) {
	char bytes[4];
	std::size_t length = 0;
	std::size_t got = 0;
	if (lesh_request_buffer_length(request, &length) != LESH_OK || length != sizeof bytes
	    || lesh_request_buffer(request, bytes, sizeof bytes, &got) != LESH_OK
	    || std::string_view{bytes, got} != "lesh")
		return LESH_OK;
	return lesh_emit_overlay(request, 0, kSampleBox.data(), kSampleBox.size(),
	                         LESH_STYLE_NONE);
}

TEST_F(AllocationTest, AWarmOverlayRoundCostsNoHeap) {
	// #270's keystroke, end to end on the editor's side: the sample overlay
	// reactor computes its box into the loop's retained batch, the one applier
	// swaps it into the layer, and the visible overlay is asked for. The emit
	// ASSIGNS into a string that already has the capacity - the layer's old one,
	// rotated back by the swap - so the steady state reaches the heap not at all.
	using namespace lesh::leshper;
	log::shutdown();

	registry reg;
	ASSERT_EQ(lesh_reactor_register(&reg, "sample_overlay", LESH_EVENT_BUFFER_CHANGED,
	                                sample_overlay, nullptr), LESH_OK);
	const auto entry = reg.reactors.find(std::string_view{"sample_overlay"});
	ASSERT_NE(entry, nullptr);

	state s;
	apply_edit(s, position{}, position{}, "lesh");

	ui::request_snapshot snapshot;
	reactor_batch batch;
	const std::atomic<bool> superseded{false};
	const auto round = [&] {
		ui::take_snapshot(snapshot, s, LESH_EVENT_BUFFER_CHANGED);
		ui::run_reactor_here("sample_overlay", entry->fn, entry->userdata, snapshot,
		                     superseded, batch);
		batch.priority = entry->priority;
		(void)apply_batch(s, batch);
		return visible_overlay(s) != nullptr;
	};

	for (int i = 0; i < 4; ++i)
		ASSERT_TRUE(round()) << "the box is not on screen; nothing is measured";

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			(void)round();
	});
	EXPECT_EQ(counted, 0u) << "a warm overlay round reached the heap";
}

TEST_F(AllocationTest, PaintingAnOverlayAddsNothingToWhatALayoutAlreadyCosts) {
	// The box's half of the repaint pin. Measuring, clipping and painting a
	// multi-row box walks string views over the borrowed text and interns its
	// glyphs into the pool once; so the same picture with the sample box on it
	// costs what the bare one costs into a reused layout (#293), which is
	// nothing. A count would mean the box grew a container per repaint.
	leshper::cluster_pool pool;

	leshper::layout_input plain;
	plain.columns = 40;
	plain.rows = 12;
	plain.prompt = "$ ";
	plain.buffer = "lesh";
	plain.cursor = leshper::position::from_byte_offset(4);
	leshper::layout_input boxed = plain;
	boxed.overlay.text = kSampleBox;
	boxed.right_prompt = "\x1b[31m[r]\x1b[0m";

	leshper::layout reused;
	for (int i = 0; i < 4; ++i) {
		lay_out(pool, plain, reused);
		lay_out(pool, boxed, reused);
	}
	ASSERT_GT(lay_out(pool, boxed).screen.rows(), lay_out(pool, plain).screen.rows())
		<< "the box was not drawn; nothing is measured";

	const auto cost = [&](const leshper::layout_input& in) {
		return mallocs_during([&] {
			for (int i = 0; i < 20; ++i)
				lay_out(pool, in, reused);
		});
	};
	EXPECT_GT(mallocs_during([&] { (void)lay_out(pool, plain); }), 0u)
		<< "a zero here would mean the hook, not the layout, is broken";
	EXPECT_EQ(cost(plain), 0u) << "a warm layout into a reused one reached the heap";
	EXPECT_EQ(cost(boxed), 0u) << "painting the overlay reached the heap";
}

// ADR-0023 step 3, #381: a key in the open completion popup - the step that
// moves the selection and the repaint that draws it - allocates nothing once
// warm. The popup is built into scratch the layout keeps (its definition,
// window and slot), so a count here would mean a paint grew a container.
TEST_F(AllocationTest, AKeyInTheCompletionPopupAllocatesNothing) {
	using namespace lesh::leshper;
	state s;
	apply_edit(s, position{}, position{}, "git ch");
	s.columns = 60;
	s.rows = 24;
	for (const char* name : {"checkout", "cherry", "cherry-pick", "check-attr", "check-ignore",
	                         "check-mailmap", "check-ref-format", "checkout-index", "chmod",
	                         "chown", "chroot", "chsh"}) {
		pager_candidate one;
		one.text.assign(name);
		one.kind = pager_kind::word;
		one.origin = static_cast<std::uint8_t>(pager_origin::command);
		one.first_span = static_cast<std::uint32_t>(s.pager.spans.size());
		one.span_count = 1;
		s.pager.spans.push_back(panel_span{0, 2});
		s.pager.candidates.push_back(one);
	}
	s.pager.open = true;
	s.pager.menu = complete_menu::popup;
	s.pager.replace_from = position::from_byte_offset(4);
	s.pager.replace_to = s.buffer.end_position();
	s.keymaps.push(keymap_registry::pager);

	cluster_pool pool;
	layout reused;
	const auto key = [&](named_key which) {
		(void)step(s, key_event::of(which));
		layout_input in = input_for(s, "$ ");
		lay_out(pool, in, reused);
	};
	// Warm: down past the window's end and back, so the scroll has moved.
	for (int i = 0; i < 14; ++i)
		key(named_key::down);
	for (int i = 0; i < 14; ++i)
		key(named_key::up);
	ASSERT_TRUE(s.pager.open);
	ASSERT_FALSE(s.pager.unselected) << "the keys did not reach the popup";
	ASSERT_NE(reused.popup_rect.rows, 0u) << "no popup was drawn; nothing is measured";

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 14; ++i)
			key(named_key::down);
		for (int i = 0; i < 14; ++i)
			key(named_key::up);
	});
	EXPECT_EQ(counted, 0u) << "a key in the warm popup reached the heap";

	// #381, owner 2026-12-21: the configured look - every column, the theme's
	// Nerd glyphs, a narrowed description, the scrollbar and the documentation
	// window - is no more expensive in the heap's terms.
	for (pager_candidate& one : s.pager.candidates) {
		const std::string_view text = "a description long enough to be cut and wrapped";
		std::size_t length = text.size();
		(void)one.set_description(s.pager.descriptions.size(), length);
		s.pager.descriptions.append(text);
	}
	completion_settings set;
	ASSERT_EQ(set_completion_setting(set, "popup.columns", "kind;label,description;source,origin:2"),
	          setting_status::ok);
	set.popup.doc = true;
	set.popup.max_height = 6;
	kind_glyphs kinds;
	kinds.preset = kind_preset::nerd;
	const auto styled = [&](named_key which) {
		(void)step(s, key_event::of(which));
		layout_input in = input_for(s, "$ ");
		in.popup_look = &set.popup;
		in.kinds = &kinds;
		in.frame_top = 20;
		lay_out(pool, in, reused);
	};
	for (int i = 0; i < 14; ++i)
		styled(named_key::down);
	for (int i = 0; i < 14; ++i)
		styled(named_key::up);
	ASSERT_NE(reused.doc_rect.rows, 0u) << "no documentation window was drawn";
	const size_t styled_count = mallocs_during([&] {
		for (int i = 0; i < 14; ++i)
			styled(named_key::down);
		for (int i = 0; i < 14; ++i)
			styled(named_key::up);
	});
	EXPECT_EQ(styled_count, 0u) << "a key in the configured popup reached the heap";

	// #414: a ROW TEMPLATE - a literal column, a field's prefix and postfix
	// around its value (the label's matched letters moved past the prefix), an
	// inline style - fills the same reused cells: the affixes are appended into
	// the capacity the cell already has.
	ASSERT_EQ(set_completion_setting(set, "popup.row",
	                                 "{kind:kind} │ {label:match::‹:›} {source:cyan.italic::(:)} "
	                                 "{description:extra}"),
	          setting_status::ok);
	ASSERT_FALSE(set.popup.row.empty());
	for (int i = 0; i < 14; ++i)
		styled(named_key::down);
	for (int i = 0; i < 14; ++i)
		styled(named_key::up);
	const size_t templated = mallocs_during([&] {
		for (int i = 0; i < 14; ++i)
			styled(named_key::down);
		for (int i = 0; i < 14; ++i)
			styled(named_key::up);
	});
	EXPECT_EQ(templated, 0u) << "a key in the templated popup reached the heap";

	// #431: a group per row, width rules, a shrink order and `fill`: the
	// groups are a bit mask and the widths stack arrays, so no heap either.
	ASSERT_EQ(set_completion_setting(set, "popup.row",
	                                 "{kind} {label:match:max=30% shrink=2}( · {source:extra:min=4})"
	                                 " {description:extra:fill shrink=1}"),
	          setting_status::ok);
	ASSERT_EQ(set.popup.row.groups, 1u);
	for (int i = 0; i < 14; ++i)
		styled(named_key::down);
	for (int i = 0; i < 14; ++i)
		styled(named_key::up);
	const size_t grouped = mallocs_during([&] {
		for (int i = 0; i < 14; ++i)
			styled(named_key::down);
		for (int i = 0; i < 14; ++i)
			styled(named_key::up);
	});
	EXPECT_EQ(grouped, 0u) << "a key in the grouped, width-ruled popup reached the heap";
}

// ADR-0023 section 8, #381: a warm repaint with panels open allocates nothing,
// for each placement alone and with three open at once (a band below, one
// above, a float). Each panel renders into its own reused surface in the
// layout and is composited cell for cell, so a count here would mean a panel
// grew a container per paint.
TEST_F(AllocationTest, AWarmRepaintWithPanelsOpenAllocatesNothing) {
	leshper::cluster_pool pool;
	const auto definition = [](leshper::panel_placement placement) {
		leshper::panel_definition def;
		def.config.placement = placement;
		def.config.row = 1;
		def.config.chrome.set = leshper::panel_chrome_override::border;
		def.config.chrome.values.border = leshper::border_style::rounded;
		def.slots[0] = leshper::panel_slot_spec{leshper::panel_slot_kind::literal,
		                                        lesh::tl::small_string{"title"}};
		def.slots[5] = leshper::panel_slot_spec{leshper::panel_slot_kind::position, {}};
		leshper::panel_view_def view;
		const std::uint16_t box = view.tree.add(leshper::panel_node{});
		leshper::panel_node list;
		list.kind = leshper::panel_component::list;
		list.numbers = true;
		const std::uint16_t node = view.tree.add(list, box);
		leshper::panel_column right;
		right.width.fixed = leshper::panel_extent{4, 0};
		right.align = leshper::panel_align::right;
		view.tree.add_column(node, right);
		view.tree.add_column(node, leshper::panel_column{});
		def.views.push_back(std::move(view));
		return def;
	};
	const leshper::panel_definition below = definition(leshper::panel_placement::below);
	const leshper::panel_definition above = definition(leshper::panel_placement::above);
	const leshper::panel_definition floating = definition(leshper::panel_placement::floating);
	leshper::panel_window window;
	window.begin();
	for (const char* one : {"git status", "git commit -m wip", "make test"}) {
		window.add_row();
		window.add_cell("12ms");
		window.add_cell(one);
		window.add_span(0, 3);
	}
	window.total = 3;
	leshper::panel_slot_state slot;
	slot.selected = 1;

	leshper::layout_input plain;
	plain.columns = 40;
	plain.rows = 24;
	plain.prompt = "$ ";
	plain.buffer = "git";
	plain.cursor = leshper::position::from_byte_offset(3);
	const auto with = [&](std::initializer_list<const leshper::panel_definition*> defs) {
		leshper::layout_input in = plain;
		for (const leshper::panel_definition* def : defs) {
			const bool first = in.panel_count == 0;
			in.panels[in.panel_count++] =
				leshper::layout_input::panel_input{def, &slot, &window, first};
		}
		return in;
	};
	const leshper::layout_input shapes[] = {with({&below}), with({&above}), with({&floating}),
	                                        with({&below, &above, &floating})};

	leshper::layout reused;
	for (int i = 0; i < 4; ++i)
		for (const leshper::layout_input& in : shapes) {
			lay_out(pool, plain, reused);
			lay_out(pool, in, reused);
		}
	for (const leshper::layout_input& in : shapes)
		ASSERT_GT(lay_out(pool, in).screen.rows(), 1u) << "no panel was drawn; nothing is measured";

	int shape = 0;
	for (const leshper::layout_input& in : shapes) {
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 20; ++i) {
				lay_out(pool, in, reused);
				lay_out(pool, plain, reused);
			}
		});
		EXPECT_EQ(counted, 0u) << "shape " << shape << ": a warm repaint with panels reached the heap";
		++shape;
	}
}

TEST_F(AllocationTest, AWarmRepaintOfTheFullHistoryPanelAllocatesNothing) {
	// ADR-0023 step 5: `history_up`'s look - header with hints, the strip, a
	// duration and an age column, numbers, the marker, the reversed list and
	// the query row. The definition its options make is built once and kept;
	// a selection that moves inside the window repaints from the copy; the
	// Inspect view refills its lines into strings that already held them.
	leshper::cluster_pool pool;
	leshper::panel_definition base;
	leshper::make_picker_panel(base);
	base.hints.assign("<esc>: exit, <tab>: edit, <enter>: run, <c-o>: view, <c-r>: filter");
	leshper::picker_state picker;
	picker.active = true;
	picker.definition = LESH_PANEL_HISTORY;
	picker.options.height = 35;
	picker.options.max_permille = 1000;
	picker.options.input_on_line = false;
	picker.options.reverse = true;
	picker.options.numbers = true;
	picker.options.hints = true;
	picker.options.tabs = true;
	picker.options.query = leshper::panel_query::prefix;
	picker.options.column_count = 3;
	picker.options.columns = {leshper::panel_field::duration, leshper::panel_field::age,
	                          leshper::panel_field::command, leshper::panel_field::command,
	                          leshper::panel_field::command};
	picker.query.assign("git");
	picker.cursor = 3;
	picker.label.assign("history · global");
	picker.mode.assign("GLOBAL");
	picker.now = 1'700'000'000;
	const char* texts[] = {"git push", "git status --short", "git commit -m wip", "git log --oneline"};
	picker.rows.resize(4);
	for (std::size_t r = 0; r < 4; ++r) {
		leshper::picker_row& row = picker.rows[r];
		row.text.assign(texts[r]);
		row.first_span = static_cast<std::uint32_t>(picker.spans.size());
		row.span_count = 1;
		picker.spans.push_back(leshper::picker_span{0, 3});
		row.time = picker.now - 600 * static_cast<std::int64_t>(r + 1);
		row.duration_ms = r == 3 ? -1 : 1500 * static_cast<std::int64_t>(r + 1);
		row.status = static_cast<std::int32_t>(r % 2);
		row.has_status = true;
		row.path.assign("/home/someone/src/lesh");
		row.time_text.assign("2023-11-14 22:13");
	}
	picker.row_count = 4;
	picker.total = 4;
	picker.answer = 42;

	leshper::layout_input in;
	in.columns = 100;
	in.rows = 30;
	in.prompt = "$ ";
	in.buffer = "git";
	in.cursor = leshper::position::from_byte_offset(3);
	in.picker = &picker;
	in.picker_definition = &base;

	leshper::layout reused;
	const auto sweep = [&] {
		for (std::uint16_t view = 0; view < 2; ++view) {
			picker.view = view;
			for (std::size_t at = 0; at < 4; ++at) {
				picker.selected = at;
				picker.cursor = at % 4;
				lay_out(pool, in, reused);
			}
		}
	};
	for (int i = 0; i < 3; ++i)
		sweep();
	ASSERT_EQ(reused.screen.rows(), 30u) << "the panel is drawn: the edit line and 29 rows";

	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 10; ++i)
			sweep();
	});
	EXPECT_EQ(counted, 0u) << "a warm repaint of the full history panel reached the heap";

	// #414: A TEMPLATED ROW REFILLED EVERY KEY. A new answer (a keystroke in
	// the query) refills the window; the row template's literal and affixed
	// cells are assigned into the strings the last fill left.
	ASSERT_NE(leshper::parse_panel_option(picker.options, "row",
	                                      "{duration:::: run} {age:extra::(:)} · {command:match::$ } "
	                                      "{exit:red} {cwd:extra}",
	                                      nullptr),
	          0u);
	std::uint64_t answer = 100;
	const auto refill = [&] {
		for (std::size_t at = 0; at < 4; ++at) {
			picker.view = 0;
			picker.selected = at;
			picker.answer = ++answer;
			lay_out(pool, in, reused);
		}
	};
	for (int i = 0; i < 3; ++i)
		refill();
	const size_t refilled = mallocs_during([&] {
		for (int i = 0; i < 10; ++i)
			refill();
	});
	EXPECT_EQ(refilled, 0u) << "refilling a templated history row reached the heap";

	// #431: groups that hide with their fields, width rules and a shrink
	// order: a blank cell for a hidden item, a column rule and an order array
	// on the stack - still no heap.
	ASSERT_NE(leshper::parse_panel_option(picker.options, "row",
	                                      "{command:match:min=10 shrink=1}( · {duration::max=6 ellipsis})"
	                                      "( {exit:red}) {cwd:extra:fill}",
	                                      nullptr),
	          0u);
	for (int i = 0; i < 3; ++i)
		refill();
	const size_t grouped = mallocs_during([&] {
		for (int i = 0; i < 10; ++i)
			refill();
	});
	EXPECT_EQ(grouped, 0u) << "refilling a grouped, width-ruled history row reached the heap";
}

// §6.10's steady-state cost for the prompt composer (#157), as the number it is
// stated in: a WARM render allocates nothing at all.
//
// WHY THIS IS A NUMBER AND NOT A COMMENT. The prompt is drawn once per command
// and, with a clock or a spinner on it, up to a hundred times a second while the
// user is doing nothing; an allocation on that path is a page fault and a lock in
// the middle of a keystroke's latency budget. The old engine hung a `sink` off
// every heap node and looked its memo up by `std::string` comparison, so this was
// a claim about code nobody could check. The placement model makes it checkable:
// the program is a flat vector, the scratch is one entry per step found by index,
// and the memo compares a pointer and a byte range - nothing on the path
// constructs a string.
//
// EVERY ALLOCATION HAPPENS AT CONFIGURATION TIME, which is where it belongs:
// `set_template` parses, sizes the scratch and the slots, and hands the surface
// two containers. The warm renders below are what the shell actually does.
TEST_F(AllocationTest, AWarmPromptRenderNeverReachesTheHeap) {
	namespace prompt = ui::prompt;

	prompt::engine which;
	// `git` below is leshnici's since #163, so the engine has to be handed the
	// shipped extension set the way the wiring site hands it to the session's.
	leshnici::install_prompt_modules(which);
	lesh::tl::small_string error;
	// The owner's own example: a short cyan path, a magenta branch in a group that
	// vanishes with it, red brackets round `$?` that vanish with the number, and
	// an unconditional arrow.
	ASSERT_TRUE(which.set_template(prompt::surface_id::left,
	                               "{path:cyan:s}( on {git:magenta}){status:red::[:]}> ", error))
		<< error;
	ASSERT_TRUE(which.set_template(prompt::surface_id::continuation, "> ", error)) << error;

	prompt::state facts;
	facts.pwd = "/home/u/src";
	facts.home = "/home/u";
	facts.status = 2;
	facts.tick = 0;
	// NO FILESYSTEM, and that is what is being measured rather than dodged: this
	// test is about the composer's own cost, and `git`'s budgeted probe has its
	// own cases. `fs_allowed` false is the same guard the compiled default renders
	// under.
	facts.fs_allowed = false;

	// WARM IT. The first render is where the slots take their strings, the memo
	// takes its entries and the sinks take their capacity - all of it kept, none
	// of it given back.
	for (int i = 0; i < 4; ++i)
		which.render_full(facts);

	const size_t full = mallocs_during([&] { which.render_full(facts); });
	const size_t tick = mallocs_during([&] { (void)which.render_tick(facts); });
	EXPECT_EQ(full, 0u) << "a new prompt reached the heap";
	EXPECT_EQ(tick, 0u) << "a tick reached the heap";
	EXPECT_EQ(which.output(prompt::surface_id::left), "\x1b[36msrc\x1b[0m\x1b[31m[2]\x1b[0m> ");

	// The same with a right side (#516).
	ASSERT_TRUE(which.set_template(prompt::surface_id::left, "{path}> {right}{status:red}{path:cyan}", error))
		<< error;
	for (int i = 0; i < 4; ++i)
		which.render_full(facts);
	EXPECT_EQ(mallocs_during([&] { which.render_full(facts); }), 0u);
	EXPECT_NE(which.right(prompt::surface_id::left), "");

	// AND A TICK THAT ACTUALLY RECOMPUTES SOMETHING, because the tick above had
	// nothing due and a loop that does nothing is a poor witness. A clock arms a
	// deadline, the tick re-invokes it, the slot is rewritten and the surface is
	// rebuilt - the whole path, still off the heap.
	prompt::engine ticking;
	ASSERT_TRUE(ticking.set_template(prompt::surface_id::left, "{time::24hs} {path}> ", error))
		<< error;
	ASSERT_TRUE(ticking.set_template(prompt::surface_id::continuation, "> ", error)) << error;

	facts.hours = 9;
	facts.minutes = 5;
	for (int i = 0; i < 4; ++i) {
		facts.tick += 100;
		facts.seconds = static_cast<uint8_t>((facts.seconds + 1) % 60);
		ticking.render_full(facts);
		(void)ticking.render_tick(facts);
	}

	facts.tick += 100;
	facts.seconds = static_cast<uint8_t>((facts.seconds + 1) % 60);
	bool moved = false;
	const size_t animated = mallocs_during([&] { moved = ticking.render_tick(facts); });
	EXPECT_TRUE(moved) << "the clock did not advance, so this measured nothing";
	EXPECT_EQ(animated, 0u) << "animating the prompt reached the heap";
}

TEST_F(AllocationTest, ACachedGitPromptInAnUnchangedRepositoryNeverReachesTheHeap) {
	// #247: with the filesystem allowed, a warm `{git}` render in a repository
	// nothing has touched is a drain of the cache's watch and a copy of bytes it
	// already holds. The uncached walk built four strings per render.
	namespace prompt = ui::prompt;
	lesh::testing::temp_path scratch;
	const std::string repo = scratch.file("repo");
	std::filesystem::create_directories(repo + "/.git/refs/heads");
	{
		std::ofstream head{repo + "/.git/HEAD"};
		head << "ref: refs/heads/main\n";
		std::ofstream ref{repo + "/.git/refs/heads/main"};
		ref << std::string(40, 'a') << "\n";
	}

	prompt::engine which;
	leshnici::install_prompt_modules(which);
	lesh::tl::small_string error;
	ASSERT_TRUE(which.set_template(prompt::surface_id::left, "{git}> ", error)) << error;
	prompt::state facts;
	facts.pwd = repo;
	facts.fs_allowed = true;
	for (int i = 0; i < 4; ++i)
		which.render_full(facts);
	ASSERT_EQ(which.output(prompt::surface_id::left), "main> ");

	const size_t warm = mallocs_during([&] {
		for (int i = 0; i < 10; ++i)
			which.render_full(facts);
	});
	EXPECT_EQ(warm, 0u) << "a cached git prompt reached the heap";
	EXPECT_EQ(which.output(prompt::surface_id::left), "main> ");
}

TEST_F(AllocationTest, AnUpStepOnAHeldWalkNeverReachesTheHeap) {
	// #253's cost rule, from the allocator's side. The first Up of a walk opens a
	// cursor - a view by refcount, a dedup table of its own - and that is one
	// allocation burst per WALK, at the speed of a human pressing Up. Every step
	// after it, up or down, is an index into what the cursor has already yielded
	// or one more `next` over the held view: no copy of an entry, no new view.
	//
	// Within one capacity step of the warm-up, so this measures the step and not
	// the amortised doubling of the walked-entries vector or the dedup table,
	// both of which grow a handful of times per process and never per keypress.
	ui::history::store storage;   // memory-only: nothing to open
	for (int at = 0; at < 300; ++at) {
		ASSERT_EQ(storage.add("command number " + std::to_string(at), "/tmp", false),
		          ui::history::add_status::added);
	}
	ui::editor_host host;
	host.set_history(&storage);
	lesh::leshper::history_entry answer{};
	ASSERT_TRUE(host.carry_out(lesh::leshper::want_history{{}, 1, true, {}}, answer));
	for (std::size_t index = 2; index <= 100; ++index)
		ASSERT_TRUE(host.carry_out(lesh::leshper::want_history{{}, index, false, {}}, answer));

	const size_t stepped = mallocs_during([&] {
		for (std::size_t index = 101; index <= 120; ++index)
			(void)host.carry_out(lesh::leshper::want_history{{}, index, false, {}}, answer);
		for (std::size_t index = 120; index >= 1; --index)
			(void)host.carry_out(lesh::leshper::want_history{{}, index, false, {}}, answer);
	});
	EXPECT_EQ(stepped, 0u) << "an Up or Down step on a held walk reached the heap";
	EXPECT_EQ(std::string_view(answer.text, answer.length), "command number 299");
}

TEST_F(AllocationTest, RecordingACommandOnAWarmStoreNeverReachesTheHeap) {
	// #350 stage 5. Until then every `add` and every `resolve_pending` built a
	// new view - a `make_shared` of the item, another of the view, and a vector
	// with a pointer per session item - so a command cost O(session) and three
	// or more heap blocks. Now a view is a value and an item is a row: within
	// the capacity the first 200 commands grew, ten more cost nothing at all.
	ui::history::store storage;   // memory-only: nothing to open
	for (int at = 0; at < 200; ++at) {
		ASSERT_EQ(storage.add("command number " + std::to_string(at), "/tmp"),
		          ui::history::add_status::added);
		storage.resolve_pending(0);
	}
	std::vector<std::string> later;
	for (int at = 0; at < 10; ++at)
		later.push_back("late " + std::to_string(at));
	later.push_back("late 9");   // an adjacent duplicate: the merge path too

	const size_t recorded = mallocs_during([&] {
		for (const std::string& one : later) {
			(void)storage.add(one, "/tmp");
			storage.resolve_pending(0);
		}
	});
	EXPECT_EQ(recorded, 0u) << "recording a command on a warm store reached the heap";
	EXPECT_EQ(storage.session_items(), 210u);
}

TEST_F(AllocationTest, ACtrlRKeystrokeOnAWarmPickerNeverReachesTheHeap) {
	// #251's steady path. Opening the picker copies the history's folded bytes
	// into an arena once per Ctrl-R - at the speed of a human pressing it. Every
	// keystroke after that narrows into a level whose vector is reused, answers
	// a window into a reused row and span vector, and copies no entry. So a
	// query typed, erased and typed again costs nothing the second time.
	ui::history::store storage;   // memory-only: nothing to open
	for (int at = 0; at < 2000; ++at) {
		const std::string cmd = (at % 7 == 0 ? "git status --short " : "make test ")
		                        + std::to_string(at);
		ASSERT_EQ(storage.add(cmd, "/tmp", false), ui::history::add_status::added);
	}
	ui::editor_host host;
	host.set_history(&storage);
	lesh::leshper::picker_rows answer{};
	const std::string query = "git status sh";
	const auto ask = [&](std::size_t length, bool fresh) {
		return host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
		                                                  .query = query.data(),
		                                                  .query_length = length,
		                                                  .count = 10,
		                                                  .fresh = fresh},
		                      answer);
	};
	const auto type_and_erase = [&] {
		for (std::size_t length = 1; length <= query.size(); ++length)
			(void)ask(length, false);
		for (std::size_t length = query.size(); length-- > 0;)
			(void)ask(length, false);
	};
	ASSERT_TRUE(ask(0, true));
	type_and_erase();
	type_and_erase();

	const size_t typed = mallocs_during([&] {
		type_and_erase();
		for (std::size_t length = 1; length <= query.size(); ++length)
			(void)ask(length, false);
	});
	EXPECT_EQ(typed, 0u) << "a keystroke on a warm picker reached the heap";
	EXPECT_EQ(answer.total, 286u);
}

TEST_F(AllocationTest, AZiKeystrokeOnAWarmPickerNeverReachesTheHeap) {
	// #251's `zi`. Opening snapshots the store's existing directories into an
	// arena once per `zi`; every keystroke after that re-runs the keyword rule
	// into a reused match vector, parses the query into reused word strings and
	// answers a window into reused row and span vectors. So a query typed,
	// erased and typed again costs nothing the second time - words added and
	// taken away included.
	lesh::testing::temp_path scratch;
	ui::history::directory_store store;   // memory-only: nothing to open
	std::vector<ui::history::imported_directory> rows;
	for (int project = 0; project < 20; ++project)
		for (int sub = 0; sub < 10; ++sub) {
			const std::string path = scratch.dir() + "/src/project-" + std::to_string(project)
			                         + "/module-" + std::to_string(sub);
			std::filesystem::create_directories(path);
			rows.push_back({path, 1.0 + project + sub, 1'800'000'000});
		}
	(void)store.import(rows);
	ui::editor_host host;
	host.set_visited(&store);
	lesh::leshper::picker_rows answer{};
	const std::string query = "Project-1 mod 3";
	const auto ask = [&](std::size_t length, bool fresh) {
		return host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_DIRECTORIES,
		                                                  .query = query.data(),
		                                                  .query_length = length,
		                                                  .count = 10,
		                                                  .fresh = fresh},
		                      answer);
	};
	const auto type_and_erase = [&] {
		for (std::size_t length = 1; length <= query.size(); ++length)
			(void)ask(length, false);
		for (std::size_t length = query.size(); length-- > 0;)
			(void)ask(length, false);
	};
	ASSERT_TRUE(ask(0, true));
	ASSERT_EQ(answer.total, 200u);
	type_and_erase();
	type_and_erase();

	const size_t typed = mallocs_during([&] {
		type_and_erase();
		for (std::size_t length = 1; length <= query.size(); ++length)
			(void)ask(length, false);
	});
	EXPECT_EQ(typed, 0u) << "a keystroke on a warm `zi` picker reached the heap";
	// project-1 and project-10..19, each with module-3 alone.
	EXPECT_EQ(answer.total, 11u);
}

TEST_F(AllocationTest, AHistoryDrainThatFindsNoChangeNeverReachesTheHeap) {
	// #248: the history's watch covers the data directory and the log, so a
	// sibling creating a vacuum temp file - or anything else in the directory -
	// wakes every terminal. Such a wake is a `stat` of each file and nothing
	// else: no tail read, no view, no allocation.
	lesh::testing::temp_path scratch;
	const std::string dir = scratch.file("history");
	ui::history::store storage;
	storage.set_automatic_vacuum(false);
	ASSERT_TRUE(storage.open(dir).log_watched);
	ASSERT_EQ(storage.add("echo warm", "/tmp"), ui::history::add_status::added);
	storage.resolve_pending(0);

	// Our own append has queued a wake; take it, so the next one is the probe.
	for (int round = 0; round < 8; ++round) {
		struct ::pollfd waiting {};
		waiting.fd = storage.watch_fd();
		waiting.events = POLLIN;
		if (::poll(&waiting, 1, 50) <= 0)
			break;
		storage.drain_watch();
	}

	{
		std::ofstream unrelated{dir + "/somebody-elses-file"};
		unrelated << "x";
	}
	struct ::pollfd waiting {};
	waiting.fd = storage.watch_fd();
	waiting.events = POLLIN;
	ASSERT_EQ(::poll(&waiting, 1, 2000), 1) << "the directory watch never fired";

	const std::size_t read_before = storage.log_bytes_read();
	const size_t drained = mallocs_during([&] { storage.drain_watch(); });
	EXPECT_EQ(drained, 0u) << "a drain that found nothing reached the heap";
	EXPECT_EQ(storage.log_bytes_read(), read_before);
	EXPECT_EQ(storage.reloads(), 0u);
}

TEST_F(AllocationTest, AWarmDirectoryVisitAndQueryNeverReachTheHeap) {
	// #251: a visit runs at every command boundary that moved, and `z` asks at
	// every jump. A visit to a directory the store already knows is a lookup,
	// a frame encoded into a kept buffer, the locked append and the tail read
	// into another kept buffer - and a warm query reuses its candidate heap.
	lesh::testing::temp_path scratch;
	ui::history::directory_store store;
	ASSERT_TRUE(store.open(scratch.file("lesh")).log_writable);
	for (int i = 0; i < 64; ++i)
		store.visit("/w/dir-" + std::to_string(i), 1'800'000'000);
	store.visit("/w/dir-7", 1'800'000'001);

	const std::vector<std::string_view> words{"w", "DIR-7"};
	ui::history::directory_query question;
	question.words = words;
	question.now = 1'800'000'002;
	question.existing_only = false;
	std::size_t seen = 0;
	const std::function<bool(std::string_view, double)> count = [&seen](std::string_view, double) {
		++seen;
		return true;
	};
	store.query(question, count);

	const size_t visited = mallocs_during([&] {
		for (int i = 0; i < 20; ++i)
			store.visit("/w/dir-7", 1'800'000'003);
	});
	EXPECT_EQ(visited, 0u) << "a visit to a known directory reached the heap";
	const size_t asked = mallocs_during([&] { store.query(question, count); });
	EXPECT_EQ(asked, 0u) << "a warm query reached the heap";
	EXPECT_EQ(seen, 2u);
	EXPECT_DOUBLE_EQ(store.entry("/w/dir-7")->first, 22.0);
}

TEST_F(AllocationTest, ADirectoryCacheHitCostsNoHeap) {
	// #249's rule: the highlighter's "is this a command" and Tab's listing,
	// answered from the cache, are a drain, a compare and binary searches over
	// storage the cache already owns - per keystroke, so not one allocation.
	const lesh::testing::temp_path scratch;
	const std::string a = scratch.file("a");
	const std::string b = scratch.file("b");
	std::filesystem::create_directories(a);
	std::filesystem::create_directories(b);
	for (const std::string& one : {a + "/tool", b + "/other", b + "/zz"}) {
		std::ofstream{one} << "#!/bin/sh\n";
		std::filesystem::permissions(one, std::filesystem::perms::owner_all);
	}
	const std::string path = a + ":" + b + ":" + scratch.file("absent");
	lesh::ui::directory_cache cache;
	// Warm: every element established and read, every kind resolved once.
	ASSERT_TRUE(cache.path_has_command(path, "tool"));
	ASSERT_TRUE(cache.path_has_command(path, "zz"));
	ASSERT_FALSE(cache.path_has_command(path, "nothing"));
	ASSERT_NE(cache.listing(b), nullptr);
	ASSERT_NE(cache.listing(""), nullptr);
	ASSERT_TRUE(cache.path_watching());

	bool all = true;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i) {
			all = all && cache.path_has_command(path, "tool");
			all = all && cache.path_has_command(path, "zz");
			all = all && !cache.path_has_command(path, "nothing");
			all = all && cache.listing(b) != nullptr;
			all = all && cache.listing("") != nullptr;
		}
	});
	EXPECT_TRUE(all);
	EXPECT_EQ(counted, 0u) << "a directory cache hit reached the heap";
}

// --- config-time batches (#276, ADR-0013's config-time class) ----------------
//
// A table form is one call to a batch verb, measured here at the verb: what
// lesh's side spends on the crossing, apart from the Lua that fills the
// arrays. The rule: at most one allocation per stored value, none for the
// crossing itself, and none for re-setting a name to a value that fits.

namespace {

// N names and values, laid out as the verbs take them, built outside any
// measured window. `width` pads each value, so a test can choose one that does
// or does not fit a string's inline buffer.
struct batch {
	std::vector<std::string> name_text, value_text;
	std::vector<const char*> names, values;
	std::vector<size_t> name_lens, value_lens;
	std::vector<int32_t> status;

	batch(const char* prefix, size_t n, size_t width = 0, char fill = 'v') {
		for (size_t i = 0; i < n; ++i) {
			name_text.push_back(prefix + std::to_string(i));
			std::string v = "v" + std::to_string(i);
			if (v.size() < width)
				v.append(width - v.size(), fill);
			value_text.push_back(std::move(v));
		}
		for (size_t i = 0; i < n; ++i) {
			names.push_back(name_text[i].data());
			name_lens.push_back(name_text[i].size());
			values.push_back(value_text[i].data());
			value_lens.push_back(value_text[i].size());
		}
		status.assign(n, 0);
	}
	[[nodiscard]] size_t size() const { return names.size(); }
};

constexpr lesh_origin kInitLua{"init.lua", 8, 1};

int32_t set_aliases(runtime::shell_state& state, batch& b) {
	return lesh_alias_set(runtime::abi_handle(state), b.names.data(), b.name_lens.data(),
	                      b.values.data(), b.value_lens.data(), b.size(), &kInitLua, b.status.data());
}

int32_t set_variables(runtime::shell_state& state, batch& b, bool exported) {
	auto* const fn = exported ? &lesh_env_set : &lesh_var_set;
	return fn(runtime::abi_handle(state), b.names.data(), b.name_lens.data(), b.values.data(),
	          b.value_lens.data(), b.size(), &kInitLua, b.status.data());
}

} // namespace

// Since #350 stage 4 the alias table is slots in chunks of 64 as well: 64 new
// names after 4 take one chunk, or two when the first is nearly full. Values
// this short live in the string's own bytes.
TEST_F(AllocationTest, AWarmAliasTableFormOfNNewNamesCostsAChunkNotANodePerAlias) {
	runtime::shell_state state;
	batch first{"warm", 4};
	batch fresh{"a", 64};
	// Warm: the origin's file interned, the table already sized for the batch.
	ASSERT_EQ(set_aliases(state, first), 0);
	state.reserve_aliases(fresh.size());
	int32_t failed = -1;
	const size_t counted = mallocs_during([&] { failed = set_aliases(state, fresh); });
	EXPECT_EQ(failed, 0);
	EXPECT_GE(counted, 1u);
	EXPECT_LE(counted, 2u) << "an alias cost an allocation of its own, or the crossing allocated";
	std::string_view value;
	ASSERT_TRUE(state.lookup_alias("a63", value));
	EXPECT_EQ(value, "v63");
}

TEST_F(AllocationTest, AColdTableFormIsSizedInOneStep) {
	// From an empty alias table: ONE index for the whole batch, one chunk of
	// slots and its list, and one slot for the origin's file name - not a rehash
	// per doubling, which 64 entries would otherwise take several of.
	runtime::shell_state state;
	batch fresh{"a", 64};
	const size_t counted = mallocs_during([&] { (void)set_aliases(state, fresh); });
	EXPECT_LE(counted, 5u);
}

// Since #350 the variable table is slots in chunks of 64, not a node per name:
// 64 new names take one chunk, or two when the current one is nearly full.
// Values this short are inline.
//
// The table's first two chunks live inside shell_state, so where the batch lands
// depends on how many names the shell's seeds and the ENVIRONMENT already took:
// macOS's login environment pushed 4 + 64 past them, a container's short one did
// not, and the batch cost nothing on Linux (#364). 130 warm names fill both
// inline chunks whatever the environment holds, and the chunk list's first
// growth to 8 is paid there too, so the batch measures heap chunks only.
TEST_F(AllocationTest, AWarmVariableTableFormOfNNewNamesCostsAChunkNotANodePerVariable) {
	for (const bool exported : {false, true}) {
		runtime::shell_state state;
		batch first{"WARM", 130};
		batch fresh{exported ? "E" : "V", 64};
		ASSERT_EQ(set_variables(state, first, exported), 0);
		state.reserve_variables(fresh.size());
		int32_t failed = -1;
		const size_t counted = mallocs_during([&] { failed = set_variables(state, fresh, exported); });
		EXPECT_EQ(failed, 0);
		EXPECT_GE(counted, 1u) << (exported ? "env" : "var");
		EXPECT_LE(counted, 2u) << (exported ? "env" : "var");
		EXPECT_EQ(state.is_exported(exported ? "E7" : "V7"), exported);
	}
}

TEST_F(AllocationTest, TheCrossingItselfAllocatesNothing) {
	runtime::shell_state state;
	// Every entry refused or a no-op, so what is left is the crossing.
	batch absent{"never_defined", 64};
	for (auto& v : absent.values)
		v = nullptr;  // removing aliases that do not exist
	const char* const option_names[] = {"bogus", "noclobber", "pipefail", "nonsense"};
	const size_t option_lens[] = {5, 9, 8, 8};
	const int32_t enable[] = {1, 1, 1, 0};
	int32_t option_status[4] = {};
	ASSERT_EQ(lesh_option_set(runtime::abi_handle(state), option_names, option_lens, enable, 4,
	                          &kInitLua, option_status),
	          2);
	int32_t unknown = 0;
	int32_t options = 0;
	const size_t counted = mallocs_during([&] {
		unknown = set_aliases(state, absent);
		options = lesh_option_set(runtime::abi_handle(state), option_names, option_lens, enable, 4,
		                          &kInitLua, option_status);
	});
	EXPECT_EQ(unknown, 64);
	EXPECT_EQ(options, 2);
	EXPECT_EQ(option_status[0], LESH_ERR_NOTFOUND);
	EXPECT_EQ(option_status[1], LESH_OK);
	EXPECT_EQ(counted, 0u);
}

// #262: the editor's settings are option rows, so writing them stores a bool
// and nothing else - a `lesh.opt{ vi = true, autosuggest = false, ... }` warm
// costs the heap nothing, the exclusion between vi and emacs included.
TEST_F(AllocationTest, WritingTheEditorSettingsAllocatesNothing) {
	runtime::shell_state state;
	const char* const names[] = {"vi", "emacs", "autosuggest", "highlight", "vi"};
	const size_t lens[] = {2, 5, 11, 9, 2};
	const int32_t enable[] = {1, 1, 0, 0, 1};
	int32_t status[5] = {};
	ASSERT_EQ(lesh_option_set(runtime::abi_handle(state), names, lens, enable, 5, &kInitLua,
	                          status),
	          0);
	int32_t failed = -1;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 50; ++i)
			failed = lesh_option_set(runtime::abi_handle(state), names, lens, enable, 5,
			                         &kInitLua, status);
	});
	EXPECT_EQ(failed, 0);
	EXPECT_TRUE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs);
	EXPECT_FALSE(state.opts().autosuggest);
	EXPECT_EQ(counted, 0u);
}

// #262: with `set -o vi` every fresh line starts in vi_insert
// (`event_loop::start_line_mode`), so the reset runs once per command. The mode
// name fits a short string and the base layer keeps its storage: no heap.
TEST_F(AllocationTest, AFreshViLinesModeResetCostsNoHeap) {
	using namespace lesh::leshper;
	state s;
	s.keymaps.set_mode(keymap_registry::vi_command);
	s.keymaps.set_mode(keymap_registry::vi_insert);
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i) {
			s.keymaps.set_mode(keymap_registry::vi_command);
			s.keymaps.set_mode(keymap_registry::vi_insert);
		}
	});
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_insert);
	EXPECT_EQ(counted, 0u);
}

TEST_F(AllocationTest, ReSettingANameToAValueThatFitsReusesItsStorage) {
	// Values past any inline buffer, so the storage reused is a heap one; the
	// second values are shorter, so each fits where the first one was.
	runtime::shell_state state;
	batch first_aliases{"a", 32, 48, 'x'};
	batch again_aliases{"a", 32, 40, 'y'};
	batch first_vars{"V", 32, 48, 'x'};
	batch again_vars{"V", 32, 40, 'y'};
	ASSERT_EQ(set_aliases(state, first_aliases), 0);
	ASSERT_EQ(set_variables(state, first_vars, false), 0);
	int32_t failed = -1;
	const size_t counted = mallocs_during([&] {
		failed = set_aliases(state, again_aliases) + set_variables(state, again_vars, true);
	});
	EXPECT_EQ(failed, 0);
	EXPECT_EQ(counted, 0u) << "a re-set reallocated storage it could have reused";
	std::string_view value;
	ASSERT_TRUE(state.lookup_alias("a5", value));
	EXPECT_EQ(value, again_aliases.value_text[5]);
	ASSERT_TRUE(state.lookup("V5", value));
	EXPECT_EQ(value, again_vars.value_text[5]);
	EXPECT_TRUE(state.is_exported("V5"));
}

// --- #259: Lua key bindings ---------------------------------------------------
//
// "LESH'S SIDE" is every malloc in the window minus the ones the Lua heap made:
// the runtime counts its own allocator (`key_bindings::lua_allocations`), and
// the debug LuaJIT is built with the system allocator, so both halves land in
// the same hook. A binding's own Lua - a table it builds, a string it concatenates
// - is the user's cost and not this channel's.

namespace {

// Lesh's share of `counted`. Where the Lua heap is the system allocator (the
// macOS debug LuaJIT) its allocations are in `counted` and come off; where it
// is LuaJIT's own (Linux), none of them reached malloc and `counted` is all
// lesh's. Fewer mallocs than Lua allocations can only mean the second.
size_t lesh_side(size_t counted, std::uint64_t lua_made) {
	return counted >= lua_made ? counted - static_cast<size_t>(lua_made) : counted;
}

// Rounds before a count that includes Lua's own heap: what is hot is compiled
// once, traces and side traces (#423), and that is not what a round costs.
constexpr int kUntilCompiled = 200;

struct lua_editor {
	lesh::testing::temp_path dir;
	tl::buffer_pool pool{BUFFER_POOL_SIZE};
	runtime::shell_state shell;
	runtime::tree_walking_executor executor{pool, shell};
	lua::runtime lua{shell, executor, lua::locations{dir.file("config"), dir.file("cache")}};
	leshper::state s;

	lua_editor() {
		lua.set_reporting(false);
		lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
	}
	bool run(std::string_view code) { return lua.run_string(code, "t"); }
	void press_ctrl_g() {
		s.cursor = s.buffer.end_position();
		(void)leshper::step(s, leshper::key_event::of(char32_t{0x07}));
	}
};

// A host that records, so a binding's `lesh.run` suspends.
struct quiet_host final : lua::binding_host {
	[[nodiscard]] bool kitty_keyboard() const noexcept override { return false; }
	void binding_suspended() noexcept override {}
};

} // namespace

TEST_F(AllocationTest, ANamedActionBoundFromLuaCostsAKeystrokeNoHeap) {
	// The key is bound through `lesh.keymap`, and what it reaches is the same
	// table row `bind` writes: a name, dispatched as every named action is. Lua
	// is not on the path at all.
	lua_editor e;
	ASSERT_TRUE(e.run("lesh.keymap.set('emacs', 'ctrl+g', lesh.actions.backward_char)"))
		<< e.lua.last_error();
	leshper::apply_edit(e.s, leshper::position{}, leshper::position{}, "echo hello world");
	for (int i = 0; i < 8; ++i)
		e.press_ctrl_g();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			e.press_ctrl_g();
	});
	EXPECT_EQ(counted, 0u) << "a Lua-bound named action reached the heap";
}

TEST_F(AllocationTest, ALuaBoundKeyCostsLeshNoHeap) {
	// The trampoline, the pooled coroutine, the view, the invocation table and
	// the timing wrapper: none allocate once a slot is warm. The function reads
	// through every allocation-free view method.
	lua_editor e;
	ASSERT_TRUE(e.run("lesh.keymap.set('emacs', 'ctrl+g', function(buf, inv)\n"
	                  "  local n = buf:len() + buf:cursor() + (buf:byte(1) or 0)\n"
	                  "  local p = buf:has_prefix('echo')\n"
	                  "end)"))
		<< e.lua.last_error();
	leshper::apply_edit(e.s, leshper::position{}, leshper::position{}, "echo hello world");
	for (int i = 0; i < 8; ++i)
		e.press_ctrl_g();
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			e.press_ctrl_g();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a Lua-bound key reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, SuspendingAndResumingABindingCostsLeshNoHeap) {
	// `lesh.run` from a binding: the yield, the request the host takes, the
	// outcome it fills and the `lua_resume` that hands it back. The program is
	// not run - the host plays its part with a canned outcome - because a spawn
	// is the program's cost and not the suspension's. Building the result table
	// is Lua's, and subtracted.
	lua_editor e;
	quiet_host host;
	e.lua.attach_editor(&leshper::context_of(e.s).actions(), &host);
	ASSERT_TRUE(e.run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                  "  local r = lesh.run{ 'true' }\n"
	                  "  local ok = r.ok\n"
	                  "end)"))
		<< e.lua.last_error();
	leshper::registry& actions = leshper::context_of(e.s).actions();
	const auto round = [&] {
		e.press_ctrl_g();
		std::uint32_t slot = 0;
		const lua::run_spec* spec = nullptr;
		(void)e.lua.bindings()->take_request(slot, spec, e.s.gen.value());
		lua::run_outcome& outcome = e.lua.bindings()->outcome_of(slot);
		outcome.started = true;
		outcome.code = 0;
		e.lua.bindings()->complete(slot, outcome);
		(void)leshper::context_of(e.s).loop().invoke(e.s, lua::kResumeAction, {});
	};
	(void)actions;
	for (int i = 0; i < 8; ++i)
		round();
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a suspend and resume reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, ComposingAKeyWithKCostsNoHeapAtAll) {
	// `K(...)` is `bit.bor` over its arguments: numbers in, a number out. Not
	// lesh's side only - the whole of it, Lua included.
	lua_editor e;
	ASSERT_TRUE(e.run("K = lesh.keys\n"
	                  "function compose()\n"
	                  "  local k\n"
	                  "  for i = 1, 100 do k = K(K.ctrl, K.alt, K.g) end\n"
	                  "  return k\n"
	                  "end\n"
	                  "compose()"))
		<< e.lua.last_error();
	for (int i = 0; i < kUntilCompiled; ++i)
		(void)e.run("compose()");
	const size_t counted = mallocs_during([&] { (void)e.run("compose()"); });
	// `run_string` loads a chunk, which is Lua's and not the composition's: the
	// same call with an empty body is the baseline.
	ASSERT_TRUE(e.run("function compose() end")) << e.lua.last_error();
	const size_t baseline = mallocs_during([&] { (void)e.run("compose()"); });
	EXPECT_EQ(counted, baseline) << "K(...) allocated (" << counted << " against " << baseline << ")";
}

TEST_F(AllocationTest, AWarmLuaReactorEmitCostsNoHeapAtAll) {
	// #309: a Lua reactor's compute, run against a snapshot as the shell-state
	// round above is - the pcall, the runaway guard armed and cleared around it
	// and around the poll, and one emit of each kind with a style NAME, which is
	// interned on the first round and read from the cache after. Not lesh's side
	// only: the reactor builds nothing, so the whole count is zero, Lua included.
	lua_editor e;
	ASSERT_TRUE(e.run("lesh.reactor{ name = 'warm', events = { 'buffer_changed' },\n"
	                  "  run = function(req)\n"
	                  "    req:span(1, 4, 'comment')\n"
	                  "    req:virtual_text(5, '~', 'suggestion')\n"
	                  "    req:overlay(1, 'box', 'overlay')\n"
	                  "    if req:superseded() then return end\n"
	                  "    req:span(6, 10, 'keyword')\n"
	                  "  end }"))
		<< e.lua.last_error();
	log::shutdown();
	leshper::apply_edit(e.s, leshper::position{}, leshper::position{},
	                    "git log --oneline --graph --decorate --all | head -40");
	leshper::registry& reg = leshper::context_of(e.s).actions();
	const auto found = reg.reactors.find("warm");
	ASSERT_NE(found, nullptr);

	ui::request_snapshot snapshot;
	leshper::reactor_batch batch;
	const std::atomic<bool> superseded{false};
	const auto round = [&] {
		ui::take_snapshot(snapshot, e.s, LESH_EVENT_BUFFER_CHANGED);
		snapshot.host = nullptr;
		ui::run_reactor_here("warm", found->fn, found->userdata, snapshot, superseded,
		                     batch);
	};
	for (int i = 0; i < kUntilCompiled; ++i)
		round();
	ASSERT_EQ(batch.spans.size(), 2u) << "the reactor emitted nothing to keep";
	ASSERT_EQ(batch.texts.size(), 1u);

	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(counted, 0u) << "a warm Lua reactor emit reached the heap (" << lua_made << " Lua's)";
	EXPECT_EQ(lua_made, 0u) << "a warm Lua reactor emit allocated on the Lua heap";
}

TEST_F(AllocationTest, AWarmLuaReactorEmitWithAStylesValueCostsNoHeapAtAll) {
	// #310: the same round with `lesh.styles` numbers. The first round decodes
	// each through the prelude and interns its literal pen; every later one is a
	// number-keyed `rawget` in #309's cache. `S(S.cyan, S.bold)` is computed in
	// `run` on purpose: two numbers combine by arithmetic, with no table read.
	lua_editor e;
	ASSERT_TRUE(e.run("local S = lesh.styles\n"
	                  "local on_grey = S(S.red, S.bg(S.hex(0x303030)))\n"
	                  "lesh.reactor{ name = 'warm_pen', events = { 'buffer_changed' },\n"
	                  "  run = function(req)\n"
	                  "    req:span(1, 4, S(S.cyan, S.bold))\n"
	                  "    req:virtual_text(5, '~', S.dim)\n"
	                  "    req:overlay(1, 'box', on_grey)\n"
	                  "    if req:superseded() then return end\n"
	                  "    req:span(6, 10, S.hex(0x89dceb))\n"
	                  "  end }"))
		<< e.lua.last_error();
	log::shutdown();
	leshper::apply_edit(e.s, leshper::position{}, leshper::position{},
	                    "git log --oneline --graph --decorate --all | head -40");
	leshper::registry& reg = leshper::context_of(e.s).actions();
	const auto found = reg.reactors.find("warm_pen");
	ASSERT_NE(found, nullptr);

	ui::request_snapshot snapshot;
	leshper::reactor_batch batch;
	const std::atomic<bool> superseded{false};
	const auto round = [&] {
		ui::take_snapshot(snapshot, e.s, LESH_EVENT_BUFFER_CHANGED);
		snapshot.host = nullptr;
		ui::run_reactor_here("warm_pen", found->fn, found->userdata, snapshot, superseded,
		                     batch);
	};
	for (int i = 0; i < kUntilCompiled; ++i)
		round();
	ASSERT_EQ(batch.spans.size(), 2u) << "the reactor emitted nothing to keep";
	ASSERT_EQ(reg.literal_pens.size(), 4u);

	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(counted, 0u) << "a warm literal-pen emit reached the heap (" << lua_made << " Lua's)";
	EXPECT_EQ(lua_made, 0u) << "a warm literal-pen emit allocated on the Lua heap";
	EXPECT_EQ(reg.literal_pens.size(), 4u) << "a warm emit interned again";
}

TEST_F(AllocationTest, TheKeyBatchCostsLeshAtMostOneMallocPerStoredBinding) {
	// One crossing for the whole batch: the scratch it decodes into is warm, so
	// the crossing itself is free, and what remains is the keymap storing each
	// binding - its entry, at most one allocation each.
	lua_editor e;
	ASSERT_TRUE(e.run("local K, M = lesh.keys, lesh.keymaps\n"
	                  "flat = {}\n"
	                  "for d = 0, 9 do\n"
	                  "  for _, m in ipairs{ K.ctrl, K.alt } do\n"
	                  "    for _, x in ipairs{ K.x, K.y } do\n"
	                  "      local f = flat\n"
	                  "      f[#f+1] = M.emacs; f[#f+1] = lesh.actions.backward_char; f[#f+1] = 2\n"
	                  "      f[#f+1] = K(m, x); f[#f+1] = K(K.alt, 48 + d)\n"
	                  "    end\n"
	                  "  end\n"
	                  "end\n"
	                  "assert(lesh.api.keymap_bind(flat) == 0)"))
		<< e.lua.last_error();
	constexpr size_t kBindings = 40;
	// Warm, rebinding the same keys: the crossing alone.
	ASSERT_TRUE(e.run("assert(lesh.api.keymap_bind(flat) == 0)")) << e.lua.last_error();
	const size_t baseline = mallocs_during([&] { (void)e.run("local x = 0"); });
	std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t rebinding = mallocs_during([&] { (void)e.run("lesh.api.keymap_bind(flat)"); });
	std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_LE(lesh_side(rebinding, lua_made), baseline) << "the warm crossing reached the heap";

	// New bindings: a fresh keymap copied from nothing, the same forty keys.
	ASSERT_TRUE(e.run("local id = lesh.keymap.new('fresh')\n"
	                  "for i = 1, #flat, 5 do flat[i] = id end"))
		<< e.lua.last_error();
	lua_before = lua::key_bindings::lua_allocations();
	const size_t storing = mallocs_during([&] { (void)e.run("lesh.api.keymap_bind(flat)"); });
	lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_LE(lesh_side(storing, lua_made), kBindings + baseline)
		<< "more than one allocation per stored binding (" << lesh_side(storing, lua_made) << " for "
		<< kBindings << ")";
}


// --- #260: hooks, Lua builtins, prompt modules and typed prompts ---------------

namespace {

constexpr lua::prompt_abi kPromptVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

struct lua_prompted : lua_editor {
	ui::prompt::engine engine;
	lua_prompted() {
		leshper::context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
		lua.attach_prompt(&kPromptVerbs);
	}
};

ui::prompt::state prompt_facts() {
	ui::prompt::state facts;
	facts.pwd = "/home/u/src";
	facts.home = "/home/u";
	return facts;
}

} // namespace

TEST_F(AllocationTest, AWarmHookDispatchCostsLeshNoHeap) {
	// The flag, the row walk, the trampoline, the event table refreshed in place.
	lua_editor e;
	ASSERT_TRUE(e.run("n = 0\n"
	                  "lesh.on('precmd', function(ev) n = n + ev.status end)\n"
	                  "lesh.on('preexec', function(ev) local l = ev.line end)"))
		<< e.lua.last_error();
	lesh_hook_event post{};
	post.event = LESH_HOOK_PRECMD;
	post.status = 1;
	post.duration_ms = 5;
	lesh_hook_event pre{};
	pre.event = LESH_HOOK_PREEXEC;
	pre.line = "echo hello";
	pre.line_len = 10;
	for (int i = 0; i < 8; ++i) {
		e.shell.run_hooks(pre);
		e.shell.run_hooks(post);
	}
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i) {
			e.shell.run_hooks(pre);
			e.shell.run_hooks(post);
		}
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a hook dispatch reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, AWarmLuaBuiltinDispatchCostsLeshNoHeap) {
	// From the extension row down: the trampoline, the name lookup, the argv
	// table reused, the pcall and the status. The executor's own cost of a
	// command line is its own channel's.
	lua_editor e;
	ASSERT_TRUE(e.run("lesh.builtin('count_args', function(argv) return #argv end)")) << e.lua.last_error();
	const runtime::extension_builtin* row = nullptr;
	for (const runtime::extension_builtin& one : e.shell.extension_builtins())
		if (one.name == "count_args")
			row = &one;
	ASSERT_NE(row, nullptr);
	ASSERT_NE(row->abi_fn, nullptr);
	char name[] = "count_args";
	char a[] = "a";
	char b[] = "b";
	char* argv[] = {name, a, b, nullptr};
	const lesh_builtin_context* const handle = &e.shell.builtin_context_for_call();
	for (int i = 0; i < 8; ++i)
		ASSERT_EQ(row->abi_fn(handle, argv, row->userdata), 3);
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	int sum = 0;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			sum += row->abi_fn(handle, argv, row->userdata);
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(sum, 300);
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a Lua builtin reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, ATypedPromptWithALuaModuleRendersWithNoHeap) {
	// `P.set` built the engine's program through the builder; a render of it -
	// path, char, a group, and a Lua module returning a constant - is the
	// engine's warm path plus the module trampoline's.
	lua_prompted e;
	ASSERT_TRUE(e.run("local P, S = lesh.prompt, lesh.styles\n"
	                  "local tag = P.module('tag', function(ctx) return 'ok' end)\n"
	                  "P.set(P(P.path(S(S.cyan, S.bold)), P.group(' (', tag(S.magenta), ')'), ' ',\n"
	                  "        P.char('>', '#', S(S.blue, S.bold)), ' '),\n"
	                  "      P(P.literal('\\\\', S.red), ' '))"))
		<< e.lua.last_error();
	const ui::prompt::state facts = prompt_facts();
	for (int i = 0; i < 8; ++i)
		e.engine.render_full(facts);
	ASSERT_NE(e.engine.output(ui::prompt::surface_id::left).find("ok"), std::string_view::npos);
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			e.engine.render_full(facts);
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a typed prompt render reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, TheCharModuleRendersWithNoHeap) {
	ui::prompt::engine which;
	lesh::tl::small_string error;
	ASSERT_TRUE(which.set_template(ui::prompt::surface_id::left, "{char:blue.bold:> #} ", error)) << error;
	const ui::prompt::state facts = prompt_facts();
	for (int round = 0; round < 2; ++round) {
		which.set_privileged(round == 1);
		which.render_full(facts);
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				which.render_full(facts);
		});
		EXPECT_EQ(counted, 0u) << "char reached the heap (root: " << round << ")";
	}
}

TEST_F(AllocationTest, ComposingATypedPromptCostsNothingWarm) {
	// #284: a leaf is a number worked out in Lua, an aggregate a record on the
	// scratch stack, and `P.set` the one crossing, releasing what it read. With
	// no engine attached `set` is that crossing alone - the walk and the
	// release - so the README's prompt, composed and handed over, costs nothing
	// on either side once the stack has reached its high-water mark. (With an
	// engine, `set` also compiles the program the engine stores.) Each count is
	// a chunk's, cancelled by a same-shaped chunk calling a function that does
	// nothing.
	lua_editor e;
	ASSERT_TRUE(e.run("local P, S = lesh.prompt, lesh.styles\n"
	                  "function compose()\n"
	                  "  P.set(P(P.path(S(S.cyan, S.bold)),\n"
	                  "          P.group(' ', P.literal('\\u{e0a0}', S(S.magenta, S.bold)), ' ',\n"
	                  "                  P.git(S(S.magenta, S.bold))),\n"
	                  "          ' ', P.char('\xc2\xbb', '#', S(S.blue, S.bold)), ' '),\n"
	                  "        P(P.literal('\\\\', S.red), ' '))\n"
	                  "end\n"
	                  "function nothing() end\n"
	                  "function many(f) for i = 1, 100 do f() end end\n"
	                  "many(compose); many(nothing)"))
		<< e.lua.last_error();
	for (int i = 0; i < kUntilCompiled; ++i)
		(void)e.run("many(compose) many(nothing)");
	ASSERT_TRUE(e.run("collectgarbage('stop')")) << e.lua.last_error();
	std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t with = mallocs_during([&] { ASSERT_TRUE(e.run("many(compose)")) << e.lua.last_error(); });
	const std::uint64_t lua_with = lua::key_bindings::lua_allocations() - lua_before;
	lua_before = lua::key_bindings::lua_allocations();
	const size_t without = mallocs_during([&] { ASSERT_TRUE(e.run("many(nothing)")) << e.lua.last_error(); });
	const std::uint64_t lua_without = lua::key_bindings::lua_allocations() - lua_before;
	std::printf("composing and setting the README's typed prompt 100 times: %zu mallocs and %llu Lua "
	            "allocations beyond an empty loop\n",
	            with - std::min(with, without),
	            static_cast<unsigned long long>(lua_with - std::min(lua_with, lua_without)));
	EXPECT_EQ(lua_with, lua_without) << "composing reached the Lua heap";
	EXPECT_EQ(with, without) << "composing or the crossing reached the heap";
	(void)e.run("collectgarbage('restart')");
}

TEST_F(AllocationTest, SettingThePromptFromEitherFormCostsOnlyTheEngine) {
	// What the docs quote (#284): with an engine attached, a set compiles a
	// program the engine stores, whichever form it came from; the template's
	// scanner allocates on top of that (measured: 6 a set typed, 11 from the
	// template). Neither form costs the Lua heap anything - the template's
	// strings are constants.
	lua_prompted e;
	leshnici::install_prompt_modules(e.engine);  // `git`
	ASSERT_TRUE(e.run("local P, S = lesh.prompt, lesh.styles\n"
	                  "function typed()\n"
	                  "  P.set(P(P.path(S(S.cyan, S.bold)),\n"
	                  "          P.group(' ', P.literal('\\u{e0a0}', S(S.magenta, S.bold)), ' ',\n"
	                  "                  P.git(S(S.magenta, S.bold))),\n"
	                  "          ' ', P.char('\xc2\xbb', '#', S(S.blue, S.bold)), ' '),\n"
	                  "        P(P.literal('\\\\', S.red), ' '))\n"
	                  "end\n"
	                  "function templ()\n"
	                  "  P.set('{path:cyan.bold}( {literal:magenta.bold::\\u{e0a0}} {git:magenta.bold})"
	                  " {char:blue.bold:\xc2\xbb #} ', '{literal:red::\\\\\\\\} ')\n"
	                  "end\n"
	                  "function nothin() end\n"
	                  "function many(f) for i = 1, 100 do f() end end\n"
	                  "many(typed); many(templ); many(nothin)"))
		<< e.lua.last_error();
	for (int i = 0; i < kUntilCompiled; ++i)
		(void)e.run("many(typed) many(templ) many(nothin)");
	ASSERT_TRUE(e.run("collectgarbage('stop')")) << e.lua.last_error();
	const auto measure = [&](const char* chunk, std::uint64_t& lua_made) {
		const std::uint64_t before = lua::key_bindings::lua_allocations();
		const size_t counted = mallocs_during([&] { ASSERT_TRUE(e.run(chunk)) << e.lua.last_error(); });
		lua_made = lua::key_bindings::lua_allocations() - before;
		return counted;
	};
	std::uint64_t lua_typed = 0;
	std::uint64_t lua_templ = 0;
	std::uint64_t lua_none = 0;
	const size_t typed = measure("many(typed)", lua_typed);
	const size_t templ = measure("many(templ)", lua_templ);
	const size_t none = measure("many(nothin)", lua_none);
	std::printf("one set with an engine, beyond an empty loop: typed %.1f mallocs (%.1f Lua), "
	            "template %.1f mallocs (%.1f Lua)\n",
	            static_cast<double>(typed - none) / 100.0,
	            static_cast<double>(lua_typed - lua_none) / 100.0,
	            static_cast<double>(templ - none) / 100.0,
	            static_cast<double>(lua_templ - lua_none) / 100.0);
	EXPECT_EQ(lua_typed, lua_none) << "composing reached the Lua heap";
	EXPECT_EQ(lua_templ, lua_none) << "a template set reached the Lua heap";
	EXPECT_LE(typed, templ) << "a typed set allocated more than the template's scan";
	(void)e.run("collectgarbage('restart')");
}

// --- #261: timers, lesh.sleep and lesh.async --------------------------------------

TEST_F(AllocationTest, AWarmTimerTickCostsLeshNoHeap) {
	// The timer's action, the pooled task slot, the event table refreshed in
	// place: what one tick of the timer topic runs.
	lua_editor e;
	ASSERT_TRUE(e.run("n = 0\n"
	                  "lesh.timer(1000, function(ev) n = n + ev.missed + 1 end)"))
		<< e.lua.last_error();
	auto& loop = leshper::context_of(e.s).loop();
	for (int i = 0; i < 8; ++i)
		(void)loop.invoke(e.s, "lua_timer_0", {});
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			(void)loop.invoke(e.s, "lua_timer_0", {});
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a timer tick reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, AWarmJobCallbackDispatchCostsLeshNoHeap) {
	// `yes` keeps the pipe full: each round reads what is there into the job's
	// buffer (capped at 64 KiB, so its capacity settles) and hands it to the
	// stdout callback as one chunk, on a pooled task. The chunk's Lua string is
	// Lua's.
	lua_editor e;
	ASSERT_TRUE(e.run("n = 0\n"
	                  "h = lesh.job({ 'yes' }, { max_bytes = 65536,\n"
	                  "  stdout = function(chunk) n = n + #chunk end })"))
		<< e.lua.last_error();
	lua::jobs& jobs = *e.lua.shell_jobs();
	const auto round = [&] {
		for (;;) {
			jobs.service();
			if (!jobs.records()[0].outcome.out.empty())
				break;
		}
		jobs.dispatch();
	};
	for (int i = 0; i < 16; ++i)
		round();
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 50; ++i)
			round();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a job callback reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, DeliveringALineBacklogCostsLeshNoHeap) {
	// #314: a backlog read while nobody dispatched, then handed over a line at
	// a time across turns. Delivery reads from an offset and compacts in place,
	// so once the task slot is warm no turn allocates on lesh's side.
	lua_editor e;
	ASSERT_TRUE(e.run("n = 0\n"
	                  "h = lesh.job({ 'seq', '20000' }, { lines = true,\n"
	                  "  stdout = function(l) n = n + 1 end })"))
		<< e.lua.last_error();
	lua::jobs& jobs = *e.lua.shell_jobs();
	while (jobs.active() != 0)
		jobs.service();
	for (int i = 0; i < 4; ++i)
		jobs.dispatch();
	std::size_t turns = 0;
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		while (jobs.owed() && turns < 100000) {
			jobs.dispatch();
			++turns;
		}
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_GT(turns, 10u) << "the backlog went in too few turns to measure";
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a line backlog reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, ASleepAndItsWakeCostLeshNoHeap) {
	// A timer callback that sleeps: the yield, `next_due`, `wake` and the
	// `lua_resume` that brings it back.
	lua_editor e;
	ASSERT_TRUE(e.run("lesh.timer(1000, function() lesh.sleep(0) end)")) << e.lua.last_error();
	auto& loop = leshper::context_of(e.s).loop();
	const auto round = [&] {
		(void)loop.invoke(e.s, "lua_timer_0", {});
		(void)e.lua.bindings()->next_due();
		const std::size_t woken = e.lua.bindings()->wake(std::chrono::steady_clock::now());
		for (std::size_t i = 0; i < woken; ++i)
			(void)loop.invoke(e.s, lua::kResumeAction, {});
	};
	for (int i = 0; i < 8; ++i)
		round();
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			round();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a sleep reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}

TEST_F(AllocationTest, AWarmRequireAtRunTimeCostsLeshNoHeap) {
	// #282: a module loaded after startup is read into the buffer the runtime
	// keeps - the entry, its path and the chunk's name. What is left is LuaJIT's:
	// the chunk, its strings, the module's table.
	lua_editor e;
	const std::string modules = e.dir.file("config/lua");
	std::filesystem::create_directories(modules + "/deep/er");
	std::ofstream{modules + "/a_module_with_a_long_enough_name.lua"} << "return { 1, 2, 3 }\n";
	std::ofstream{modules + "/deep/er/init.lua"} << "return { 4 }\n";
	ASSERT_TRUE(e.run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                  "  for _, name in ipairs{ 'a_module_with_a_long_enough_name', 'deep.er' } do\n"
	                  "    package.loaded[name] = nil\n"
	                  "    LAST = require(name)\n"
	                  "  end\n"
	                  "end)"))
		<< e.lua.last_error();
	const lua::cache::counters before = lua::cache::stats();
	for (int i = 0; i < kUntilCompiled; ++i)
		e.press_ctrl_g();
	ASSERT_EQ(lua::cache::stats().parses, before.parses + 2);
	const std::uint64_t lua_before = lua::key_bindings::lua_allocations();
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			e.press_ctrl_g();
	});
	const std::uint64_t lua_made = lua::key_bindings::lua_allocations() - lua_before;
	EXPECT_EQ(lua::cache::stats().parses, before.parses + 2);
	EXPECT_EQ(lesh_side(counted, lua_made), 0u) << "lesh's side of a warm require reached the heap ("
	                                  << counted << " in all, " << lua_made << " Lua's)";
}


// --- #283: arrays -------------------------------------------------------------
//
// A scalar pays nothing for arrays existing - the `static_assert` beside
// `shell_state::variable` holds that, and the two variable-table tests above
// still pass unchanged. What follows is what an Array itself costs: two heap
// blocks whatever its length, reused when a new value fits.

namespace {

std::vector<std::string> numbered(size_t n) {
	std::vector<std::string> out;
	out.reserve(n);
	for (size_t i = 0; i < n; ++i)
		out.push_back("element-" + std::to_string(i));
	return out;
}

std::vector<std::string_view> views_of(const std::vector<std::string>& in) {
	return {in.begin(), in.end()};
}

} // namespace

TEST_F(AllocationTest, AnArrayOfNElementsCostsAConstantNumberOfAllocations) {
	const std::vector<std::string> ten_text = numbered(10);
	const std::vector<std::string> thousand_text = numbered(1000);
	const std::vector<std::string_view> ten = views_of(ten_text);
	const std::vector<std::string_view> thousand = views_of(thousand_text);
	runtime::shell_state small_state;
	runtime::shell_state large_state;
	// One array first in each, so the side table itself is warm in both.
	ASSERT_TRUE(small_state.set_array("warm", ten));
	ASSERT_TRUE(large_state.set_array("warm", ten));
	bool ok_small = false;
	bool ok_large = false;
	const size_t small = mallocs_during([&] { ok_small = small_state.set_array("f", ten); });
	const size_t large = mallocs_during([&] { ok_large = large_state.set_array("f", thousand); });
	EXPECT_TRUE(ok_small);
	EXPECT_TRUE(ok_large);
	EXPECT_EQ(small, large) << "an array's cost grew with its length";
	EXPECT_LE(large, 4u);
}

TEST_F(AllocationTest, ReassigningAnArrayThatFitsReusesItsStorage) {
	const std::vector<std::string> first_text = numbered(64);
	const std::vector<std::string> again_text = numbered(48);
	const std::vector<std::string_view> first = views_of(first_text);
	const std::vector<std::string_view> again = views_of(again_text);
	runtime::shell_state state;
	ASSERT_TRUE(state.set_array("f", first));
	bool ok = false;
	const size_t counted = mallocs_during([&] { ok = state.set_array("f", again); });
	EXPECT_TRUE(ok);
	EXPECT_EQ(counted, 0u) << "a reassignment that fits reallocated";
	EXPECT_EQ(state.array_length("f"), 48u);
}

TEST_F(AllocationTest, AppendingIsAmortized) {
	runtime::shell_state state;
	const std::string_view first[] = {"seed"};
	ASSERT_TRUE(state.set_array("f", first));
	bool ok = true;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 1024; ++i) {
			const std::string_view one[] = {"element"};
			ok = state.append_array("f", one) && ok;
		}
	});
	EXPECT_TRUE(ok);
	EXPECT_EQ(state.array_length("f"), 1025u);
	EXPECT_LE(counted, 2u * 10u + 4u) << "appends are not amortized";
}

TEST_F(AllocationTest, AnArrayAssignmentCommandIsArenaOnly) {
	runtime::shell_state state;
	runtime::tree_walking_executor executor{pool, state};
	const syntax::tree t = syntax::parse(pool, "f=(a b c)");
	ASSERT_EQ(executor.run(t), 0);
	tl::metrics::allocations().reset();
	int status = -1;
	const size_t counted = mallocs_during([&] { status = executor.run(t); });
	EXPECT_EQ(status, 0);
	EXPECT_EQ(heap(), 0u);
	EXPECT_EQ(counted, 0u) << "a warm array assignment reached malloc";
	EXPECT_EQ(state.array_length("f"), 3u);
}

// #350 stage 3: a function call's arguments go into the positional frame
// stack, which a warm call reuses. With a vector of strings this was one
// malloc for the vector and one per argument past the small-string limit.
TEST_F(AllocationTest, AWarmFunctionCallWithArgumentsAllocatesNothing) {
	runtime::shell_state state;
	runtime::tree_walking_executor executor{pool, state};
	const syntax::tree define = syntax::parse(pool, "f() { :; }");
	ASSERT_EQ(executor.run(define), 0);
	const syntax::tree t = syntax::parse(
		pool, "f a an-argument-well-past-the-small-string-limit-of-libc++ c");
	ASSERT_EQ(executor.run(t), 0);
	int status = -1;
	const size_t counted = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			status = executor.run(t);
	});
	EXPECT_EQ(status, 0);
	EXPECT_EQ(counted, 0u) << "a warm `f a b c` reached malloc";
	EXPECT_EQ(state.positional_depth(), 1u);
}

TEST_F(AllocationTest, ExpandingAnArrayNeverFallsBackToTheHeap) {
	runtime::shell_state state;
	const std::string_view elements[] = {"one", "t\xc3\xa9o", "three", "four"};
	ASSERT_TRUE(state.set_array("f", elements));
	for (const char* src : {"echo $f", "echo \"$f[@]\"", "echo ${f[2]}", "echo ${f[2][1,2]}",
	                        "echo $#f", "echo $f[2,3]", "echo \"$f\""}) {
		// The lesh preset, and the same with an element split and globbed
		// (shwordsplit, globsubst) - not the sh preset, whose ksharrays makes
		// `$f[2,3]` a glob that reads a directory.
		namespace zo = runtime::zsh_opt;
		const uint64_t lesh = zo::preset_flags(runtime::emulation::lesh);
		const uint64_t split = zo::flag(zo::opt::shwordsplit) | zo::flag(zo::opt::globsubst);
		for (const uint64_t flags : {lesh, lesh | split}) {
			tl::buffer_pool fresh{BUFFER_POOL_SIZE};
			const syntax::tree t = syntax::parse(fresh, src);
			const syntax::node_index cmd = t.child_of(t[t.root()], 0);
			tl::metrics::allocations().reset();
			runtime::expander ex{fresh, state, nullptr, true, &state, &state, false,
			                     zo::option_flags{flags}};
			tl::arena_array<std::string_view> fields{fresh, 8};
			const size_t counted = mallocs_during([&] {
				for (uint32_t i = 0; i < t[cmd].children_count; ++i)
					std::ignore = ex.expand_word(t, t.child_of(t[cmd], i), fields);
			});
			EXPECT_EQ(heap(), 0u) << "expanding \"" << src << "\" fell back to malloc";
			EXPECT_EQ(counted, 0u) << "expanding \"" << src << "\" reached malloc";
		}
	}
}

TEST_F(AllocationTest, BraceExpansionStaysInTheArena) {
	// LiteralWordsExpandWithoutAllocatingAtAll still holds for a word with no
	// `{`; one with a group leaves the fast path and must not leave the arena.
	runtime::shell_state state;
	for (const char* src : {"echo {a,b}", "echo pre{1..20}post", "echo {a,b}{1..3}"}) {
		tl::buffer_pool fresh{BUFFER_POOL_SIZE};
		const syntax::tree t = syntax::parse(fresh, src);
		const syntax::node_index cmd = t.child_of(t[t.root()], 0);
		tl::metrics::allocations().reset();
		runtime::expander ex{fresh, state, nullptr, true, &state, &state};
		tl::arena_array<std::string_view> fields{fresh, 8};
		const size_t counted = mallocs_during([&] {
			for (uint32_t i = 0; i < t[cmd].children_count; ++i)
				std::ignore = ex.expand_word(t, t.child_of(t[cmd], i), fields);
		});
		EXPECT_EQ(heap(), 0u) << "expanding \"" << src << "\" fell back to malloc";
		EXPECT_EQ(counted, 0u) << "expanding \"" << src << "\" reached malloc";
		EXPECT_GT(fields.size(), 2u);
	}
}

TEST_F(AllocationTest, AssigningAnElementInPlaceCostsNoHeap) {
	const std::vector<std::string> text = numbered(64);
	const std::vector<std::string_view> elements = views_of(text);
	runtime::shell_state state;
	ASSERT_TRUE(state.set_array("f", elements));
	bool ok = false;
	const size_t counted = mallocs_during([&] {
		ok = state.set_element("f", 10, "same-len") && state.set_element("f", 20, "short") &&
		     state.clear_element("f", 30);
	});
	EXPECT_TRUE(ok);
	EXPECT_EQ(counted, 0u) << "a same-or-shorter element write reallocated";
	EXPECT_EQ(state.array_length("f"), 64u);
}

// #478: an Array filled with `a[n]=x` doubles its two blocks; one that is
// assigned once has exactly the bytes it needs, and an exact copy of it does too.
TEST_F(AllocationTest, FillingAnArrayOneElementAtATimeGrowsGeometrically) {
	constexpr int64_t kCount = 4096;
	runtime::shell_state state;
	const std::string_view first[] = {"text"};
	ASSERT_TRUE(state.set_array("f", first));
	ASSERT_TRUE(state.set_array("g", first));
	bool ok = true;
	const size_t written = mallocs_during([&] {
		for (int64_t i = 2; i <= kCount; ++i)
			ok = ok && state.set_element("f", i, "text");
	});
	// From 1 element to 4096 is twelve doublings, of the text and of the ends.
	EXPECT_LE(written, 24u);
	const size_t inserted = mallocs_during([&] {
		for (int64_t i = 2; i <= kCount; ++i)
			ok = ok && state.splice("g", 1, 0, first);
	});
	EXPECT_LE(inserted, 24u) << "an insertion grew the Array to the exact size";
	EXPECT_TRUE(ok);
	EXPECT_EQ(state.array_length("f"), size_t{kCount});
	EXPECT_EQ(state.array_length("g"), size_t{kCount});
}

TEST_F(AllocationTest, AnArrayAssignedOnceTakesNoMoreThanItsElements) {
	constexpr size_t kCount = 4096;
	const std::vector<std::string_view> elements(kCount, "text");
	constexpr size_t kExact = kCount * (4 + sizeof(uint32_t));
	runtime::shell_state state;
	const std::string_view small[] = {"x"};
	ASSERT_TRUE(state.set_array("list", small));
	ASSERT_TRUE(state.set("scalar", "x"));
	const size_t before = __sanitizer_get_current_allocated_bytes();
	const bool listed = state.set_array("list", elements);
	const size_t after_list = __sanitizer_get_current_allocated_bytes();
	// The first write to a new name, which pads up to the element.
	const bool padded = state.set_element("padded", kCount, "text");
	const size_t after_padded = __sanitizer_get_current_allocated_bytes();
	ASSERT_TRUE(listed && padded);
	EXPECT_LE(after_list - before, kExact);
	EXPECT_LE(after_padded - after_list, kCount * sizeof(uint32_t) + 1024);
}

// --- #299: printf ---------------------------------------------------------------
//
// THE BASELINE IS `echo`: a builtin writing to standard output through stdio,
// which is the path printf shares. Whatever a warm `echo x` costs a run, a warm
// `printf '%s\n' x` may cost too and nothing more. Standard output goes to
// /dev/null for the window so the bytes do not land in the test log.

namespace {

// Mallocs for one warm run of `source`, after two runs to warm it.
size_t warm_run_mallocs(runtime::shell_state& state, tl::buffer_pool& pool, const char* source) {
	runtime::tree_walking_executor executor{pool, state};
	const syntax::tree t = syntax::parse(pool, source);
	std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	const int null = ::open("/dev/null", O_WRONLY);
	::dup2(null, STDOUT_FILENO);
	(void)executor.run(t);
	(void)executor.run(t);
	std::fflush(stdout);
	int status = -1;
	const size_t counted = mallocs_during([&] {
		status = executor.run(t);
		std::fflush(stdout);
	});
	::dup2(saved, STDOUT_FILENO);
	::close(saved);
	::close(null);
	EXPECT_EQ(status, 0) << source;
	return counted;
}

} // namespace

TEST_F(AllocationTest, AWarmPrintfCostsNoMoreThanAWarmEcho) {
	runtime::shell_state state;
	const size_t echo = warm_run_mallocs(state, pool, "echo x");
	const size_t printed = warm_run_mallocs(state, pool, "printf '%s\\n' x");
	EXPECT_LE(printed, echo) << "printf reached the heap where echo does not";
	const size_t formatted = warm_run_mallocs(state, pool, "printf '%5d|%-3s|%b\\n' 42 ab 'c\\td'");
	EXPECT_LE(formatted, echo) << "a warm conversion reached the heap";
}

// #320: `[[ ... ]]`'s common tests - a string compare, `-n`/`-z`, `-f`/`-d`, an
// integer compare and `==` against a literal or a simple pattern - reach no
// malloc once warm: one expander's pool blocks, and nothing else.
TEST_F(AllocationTest, AWarmConditionalReachesNoMalloc) {
	runtime::shell_state state;
	ASSERT_TRUE(state.set("s", "foobar"));
	ASSERT_TRUE(state.set("i", "7"));
	for (const char* src : {"[[ $s == foobar ]]", "[[ $s == foo* ]]", "[[ $s != b?r ]]",
	                        "[[ -n $s && -z '' ]]", "[[ -f /etc/passwd && -d / ]]",
	                        "[[ $i -lt 1000000 ]]", "[[ a < b || ! $s ]]"}) {
		EXPECT_EQ(warm_run_mallocs(state, pool, src), 0u) << src;
	}
}

// `=~` compiles once per shell and then only matches. A warm one measured two
// mallocs (2026-12-19) with groups or without and in either emulation, so they
// are the system regexec's own working memory, not the shell's: bounded, and
// never a compile.
//
// The bound is the C library's, so it is per C library. glibc's regexec builds
// its match context on the heap per call - the input string's buffer, the state
// log and, with a group to report, the registers it backtracks over - and a warm
// `^f(o+)` measured six there and `^fo` none (#364). The cold run, which
// compiles, measured 131 and 60.
#if defined(__APPLE__)
constexpr size_t kWarmRegexecMallocs = 2;
#else
constexpr size_t kWarmRegexecMallocs = 6;
#endif

TEST_F(AllocationTest, AWarmRegexDoesNotCompileAgain) {
	runtime::shell_state state;
	ASSERT_TRUE(state.set("s", "foobar"));
	EXPECT_LE(warm_run_mallocs(state, pool, "[[ $s =~ ^f(o+) ]]"), kWarmRegexecMallocs);
	EXPECT_LE(warm_run_mallocs(state, pool, "[[ $s =~ ^fo ]]"), kWarmRegexecMallocs);
}

// #294: `print` decodes its escapes straight to standard output, so a warm one
// costs what a warm `echo` does - escapes, -l and -N included.
TEST_F(AllocationTest, AWarmPrintCostsNoMoreThanAWarmEcho) {
	runtime::shell_state state;
	const size_t echo = warm_run_mallocs(state, pool, "echo x");
	const size_t printed = warm_run_mallocs(state, pool, "print x");
	EXPECT_LE(printed, echo) << "print reached the heap where echo does not";
	const size_t decoded = warm_run_mallocs(state, pool, "print -lN 'a\\tb\\x41\\u00e9' c");
	EXPECT_LE(decoded, echo) << "a warm escape reached the heap";
}

TEST_F(AllocationTest, PrintfMinusVCostsOnlyWhatTheVariableStores) {
	// The value is past any inline buffer, so storing it costs one allocation the
	// first time; a warm re-assignment of the same length reuses the storage, so
	// what printf itself adds on top has to be nothing.
	runtime::shell_state state;
	const size_t warm = warm_run_mallocs(state, pool, "printf -v v '%s-%040d' value 7");
	EXPECT_EQ(warm, 0u) << "printf -v reached the heap beyond the variable's own storage";
	std::string_view value;
	ASSERT_TRUE(state.lookup("v", value));
	EXPECT_EQ(value.size(), 46u);
}

// --- #292: pathname expansion builds its results in the arena ------------------
//
// THE BASELINE IS LIBC'S OWN DIRECTORY STREAM. opendir allocates its DIR and its
// read buffer, and nothing lesh does can avoid that; everything else a glob
// spends - the matches, their `dir + name` pathnames, the lists between
// components - has to come out of the arena. So a warm glob costs what a bare
// opendir/readdir/closedir over the same directories costs, and that does not
// grow with the number of entries: the same for ten as for a thousand.

namespace {

// Mallocs for one warm expansion of `pattern`, in a pool big enough to hold it,
// and the arena's own heap fallbacks during it - which must be none.
std::pair<size_t, size_t> warm_glob_mallocs(const std::string& pattern, size_t& matched) {
	tl::buffer_pool big{1 << 20};
	char* const mark = big.at();
	const auto once = [&] {
		tl::arena_blocks blocks{big};
		tl::arena_array<std::string_view> out{big, 0};
		std::ignore = runtime::expand_pathnames(blocks, pattern, out);
		matched = out.size();
	};
	once();
	big.reset(mark);
	tl::metrics::allocations().reset();
	const size_t counted = mallocs_during(once);
	return {counted, tl::metrics::allocations().heap_allocations};
}

// Mallocs for reading `dirs` with nothing but libc's directory stream.
size_t bare_directory_reads(const std::vector<std::string>& dirs) {
	size_t entries = 0;
	const auto read_all = [&] {
		for (const std::string& dir : dirs) {
			DIR* handle = ::opendir(dir.c_str());
			if (handle == nullptr)
				continue;
			while (::readdir(handle) != nullptr)
				++entries;
			::closedir(handle);
		}
	};
	read_all();
	return mallocs_during(read_all);
}

} // namespace

TEST_F(AllocationTest, AWarmGlobCostsWhatOpendirCostsWhateverTheDirectoryHolds) {
	size_t costs[2][2] = {};
	size_t index = 0;
	for (const int n : {10, 1000}) {
		const lesh::testing::temp_path scratch;
		const std::string sub = scratch.file("sub");
		std::filesystem::create_directories(sub);
		for (int i = 0; i < n; ++i)
			std::ofstream{sub + "/file-" + std::to_string(i)};

		// One wildcard component under literal ones, then two wildcard
		// components - the second passes through the walk's own lists.
		size_t matched = 0;
		const auto [flat, flat_heap] = warm_glob_mallocs(sub + "/f*", matched);
		EXPECT_EQ(matched, static_cast<size_t>(n));
		EXPECT_EQ(flat_heap, 0u) << "a glob over " << n << " entries overflowed the arena";
		const auto [deep, deep_heap] = warm_glob_mallocs(scratch.dir() + "/s*/f*", matched);
		EXPECT_EQ(matched, static_cast<size_t>(n));
		EXPECT_EQ(deep_heap, 0u) << "a glob over " << n << " entries overflowed the arena";

		EXPECT_LE(flat, bare_directory_reads({sub}))
			<< "a glob over " << n << " entries reached the heap beyond opendir's own";
		EXPECT_LE(deep, bare_directory_reads({scratch.dir(), sub}))
			<< "a two-component glob over " << n << " entries reached the heap beyond opendir's own";
		costs[index][0] = flat;
		costs[index][1] = deep;
		++index;
	}
	EXPECT_EQ(costs[0][0], costs[1][0]) << "a glob's heap cost grew with the directory";
	EXPECT_EQ(costs[0][1], costs[1][1]) << "a two-component glob's heap cost grew with the directory";
}

// --- #323: a loop's iterations reuse one command's worth of the pool -----------
//
// The pool only bumped forward, and a whole `while` loop is one command, so the
// 32 KB ran out after about twelve turns and every array of every command after
// that came from malloc - 38 malloc/free pairs a turn. Each command now gives its
// bytes back, so a warm loop reaches neither the heap fallback nor malloc,
// however many times it turns: 10,000 here, against a pool that the old code
// exhausted in twelve.

namespace {

struct warm_loop_cost {
	size_t mallocs = 0;
	size_t heap_fallbacks = 0;
};

// What 10,000 turns of `body` cost once 20 turns have warmed the shell.
warm_loop_cost warm_loop(tl::buffer_pool& pool, const char* body) {
	runtime::shell_state state;
	runtime::tree_walking_executor executor{pool, state};
	const syntax::tree define =
		syntax::parse(pool, "f() { return 0; }; g() { local v=$1; : \"$v\"; }");
	EXPECT_EQ(executor.run(define), 0);
	const std::string warm_text = std::string{"i=0; while [ $i -lt 20 ]; do "} + body +
	                              "; i=$((i+1)); done";
	const std::string loop_text = std::string{"i=0; while [ $i -lt 10000 ]; do "} + body +
	                              "; i=$((i+1)); done";
	const syntax::tree warm = syntax::parse(pool, warm_text);
	const syntax::tree loop = syntax::parse(pool, loop_text);
	EXPECT_EQ(executor.run(warm), 0) << body;
	tl::metrics::allocations().reset();
	int status = -1;
	warm_loop_cost cost;
	cost.mallocs = mallocs_during([&] { status = executor.run(loop); });
	cost.heap_fallbacks = tl::metrics::allocations().heap_allocations;
	EXPECT_EQ(status, 0) << body;
	std::string_view i;
	EXPECT_TRUE(state.lookup("i", i));
	EXPECT_EQ(i, "10000") << body;
	return cost;
}

} // namespace

TEST_F(AllocationTest, AWarmLoopReachesNoMallocHoweverManyTimesItTurns) {
	// A brace group's saved-fd array and a function call's frame are the two that
	// refilled the pool when only the simple command was scoped.
	char* const start = pool.at();
	for (const char* body : {":", "{ :; }", "f", "{ f; }"}) {
		// Rewound as the shell rewinds it between commands: a loop that finds
		// the pool nearly full takes one block for a new one (#334).
		pool.reset(start);
		const warm_loop_cost cost = warm_loop(pool, body);
		EXPECT_EQ(cost.heap_fallbacks, 0u) << "`" << body << "` in a loop overflowed the arena";
		EXPECT_EQ(cost.mallocs, 0u) << "`" << body << "` in a warm loop reached malloc";
	}
}

// An argument and a `local` each cost one malloc a call, and neither is the
// pool's: the call's `$@` is a std::vector<std::string>, and `local` inserts a
// node into the variable table. Pinned so they cannot grow unnoticed, and so the
// arena's share - zero - is asserted for a call that has both.
TEST_F(AllocationTest, AFunctionCallsArgumentsAndLocalsAreItsOnlyMallocs) {
	const warm_loop_cost cost = warm_loop(pool, "g x");
	EXPECT_EQ(cost.heap_fallbacks, 0u) << "a call with an argument overflowed the arena";
	EXPECT_LE(cost.mallocs, 2u * 10000u) << "a call grew a malloc beyond $@ and local";
}

// The shell's own input is the same loop one level up: a script of many commands
// parsed into one pool used to walk off its end just the same.
TEST_F(AllocationTest, AScriptOfManyCommandsStaysInTheArena) {
	runtime::shell_state state;
	runtime::tree_walking_executor executor{pool, state};
	std::string script;
	for (int i = 0; i < 2000; ++i)
		script += "x=" + std::to_string(i) + "; : \"$x\" a b c\n";
	tl::metrics::allocations().reset();
	EXPECT_EQ(executor.run_input(script, false), 0);
	EXPECT_EQ(heap(), 0u) << "a long script's commands overflowed the arena";
}

// A WARM TAB ON A SPEC'D COMMAND (#407). `kill` and `git` answer from specs
// built on their first Tab; after that the walk is the spec's flat tables and
// the completer's own high-water storage. Pinned at zero real mallocs for the
// option list, an option's value and a subcommand - and the first Tab is the
// only one that builds.
TEST_F(AllocationTest, AWarmTabOnASpecdCommandCostsNoHeap) {
	ui::provider_registry providers;
	ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
	completer.set_providers(&providers);
	for (const char* line : {"kill -TE", "kill -s HU", "git sw", "git remote ad"}) {
		ui::completion_result result;
		const ui::completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 4; ++i)
			completer.complete(query, result);
		ASSERT_FALSE(result.candidates.empty()) << line;
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				completer.complete(query, result);
		});
		EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a spec'd command reached the heap";
	}
}

// And for the names a repository, a package.json and a Makefile hold (#407): their
// files are looked at on each Tab, and read again only when they changed.
TEST_F(AllocationTest, AWarmTabOnAProjectsNamesCostsNoHeap) {
	lesh::testing::project_fixture f;
	const std::string hash(40, 'a');
	for (const char* name : {"main", "side", "feature/x"})
		f.put(std::string{".git/refs/heads/"} + name, hash + "\n");
	f.put(".git/packed-refs", hash + " refs/remotes/origin/topic\n" + hash + " refs/tags/v1\n");
	f.put(".git/HEAD", "ref: refs/heads/main\n");
	f.put(".git/logs/HEAD", hash + " " + hash + " A <a@b> 1 +0\tcheckout: moving from side to main\n");
	f.put(".git/logs/refs/stash", hash + " " + hash + " A <a@b> 1 +0\tOn main: something\n");
	f.put(".git/config", "[remote \"origin\"]\nurl = https://example.org/x\n[alias]\ndel = branch -d\n");
	f.put("package.json", R"({"scripts": {"build": "tsc -p .", "test": "vitest"}, "dependencies": {"a": "1"}})");
	f.put("brew/Cellar/jq/1.8/INSTALL_RECEIPT.json", "{}");
	f.shell.values["HOMEBREW_PREFIX"] = f.root + "/brew";
	f.put(".kube/config", "contexts:\n- context:\n    namespace: shop\n  name: prod\n");
	f.put("Makefile", "all: lib ## Build everything\nlib:\n\techo\n");
	f.put(".ssh/config", "Host alpha beta\n");
	f.shell.values["HOME"] = f.root;
	(void)f.ask("ls ");
	for (const char* line : {"git merge ", "git switch ", "git push ", "git push --delete origin ",
	                         "git stash pop ", "git del si", "git -C . branch -d ", "npm run ", "make ",
	                         "make -C . al", "ssh me@", "npm uninstall ", "brew upgrade ", "kill ",
	                         "kubectl --context "}) {
		ui::completion_result result;
		const ui::completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 4; ++i) {
			f.completer.complete(query, result);
			while (f.providers.read_step()) {
			}
		}
		ASSERT_FALSE(result.candidates.empty()) << line;
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				f.completer.complete(query, result);
		});
		EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a project's names reached the heap";
	}
}

// The same for a Lua table in the full shape (#407 phase 2): compiled on its
// first Tab, read from the flat spec on every later one - options, a value's
// choices, subcommands three deep, a persistent option inherited - with no
// Lua called and nothing allocated.
TEST_F(AllocationTest, AWarmTabOnALuaFullSpecCostsNoHeap) {
	lesh::testing::temp_path dir;
	tl::buffer_pool lua_pool{BUFFER_POOL_SIZE};
	runtime::shell_state shell;
	runtime::tree_walking_executor executor{lua_pool, shell};
	ui::provider_registry providers;
	const lua::complete_abi abi = ui::make_complete_abi(providers);
	lua::runtime lua{shell, executor, lua::locations{dir.file("config"), dir.file("cache")}};
	lua.set_reporting(false);
	lua.attach_completion(&abi);
	ASSERT_TRUE(lua.run_string(R"(
		lesh.complete.provider("mytool", {
			options = {
				{ "-v", "--verbose", "say more", repeatable = true, persistent = true },
				{ "-q", "--quiet", "say nothing", excludes = { "-v" } },
				{ "--color", "when to colour", arg = { "always", "never", { "auto", "on a tty" } } },
			},
			commands = {
				build = { desc = "build", positional = { { "all", "lib" } }, args = "signal" },
				remote = { desc = "remotes", commands = {
					add = { desc = "add one", commands = { now = { desc = "at once" } } },
				} },
			},
		})
	)", "t")) << lua.last_error();
	ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
	completer.set_providers(&providers);
	for (const char* line : {"mytool --", "mytool --color=a", "mytool build l", "mytool -v build -",
	                         "mytool remote add n", "mytool build all HU"}) {
		ui::completion_result result;
		const ui::completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 4; ++i)
			completer.complete(query, result);
		ASSERT_FALSE(result.candidates.empty()) << line;
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				completer.complete(query, result);
		});
		EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a Lua spec reached the heap";
	}
}

// A LUA BUILTIN'S SPEC (#422): once compiled, the check before every call -
// options, values joined and separate, a closed choice, a short cluster, a
// subcommand, a persistent option below it - and a warm Tab on the builtin's
// line read the flat spec and allocate nothing.
TEST_F(AllocationTest, ACheckedBuiltinCallAndAWarmTabOnItsSpecCostNoHeap) {
	lesh::testing::temp_path dir;
	tl::buffer_pool lua_pool{BUFFER_POOL_SIZE};
	runtime::shell_state shell;
	runtime::tree_walking_executor executor{lua_pool, shell};
	ui::provider_registry providers;
	const lua::complete_abi abi = ui::make_complete_abi(providers);
	lua::runtime lua{shell, executor, lua::locations{dir.file("config"), dir.file("cache")}};
	lua.set_reporting(false);
	lua.attach_completion(&abi);
	ASSERT_TRUE(lua.run_string(R"(
		lesh.builtin{
			name = "music", desc = "play",
			options = {
				{ "-v", "--volume", "volume", arg = { placeholder = "N" }, persistent = true },
				{ "-q", "--quiet", "quiet" }, { "-l", "--loud", "loud", repeatable = true },
				{ "--color", "colour", arg = { "always", "never" } },
			},
			commands = { play = { desc = "play one", args = "file" }, stop = { desc = "stop" } },
			run = function() end,
		}
	)", "t")) << lua.last_error();
	ASSERT_NE(lua.shell_callbacks(), nullptr);
	lua::callbacks& calls = *lua.shell_callbacks();
	const char* argv[] = {"music", "-v", "3", "--color=never", "-ql", "--loud", "play", "-v2", "a", nullptr};
	char** const words = const_cast<char**>(argv);
	ASSERT_EQ(calls.spec_gate(nullptr, words), -1);  // compiles it
	const size_t gated = mallocs_during([&] {
		for (int i = 0; i < 100; ++i)
			(void)calls.spec_gate(nullptr, words);
	});
	EXPECT_EQ(gated, 0u) << "the check before a spec'd builtin's call reached the heap";
	// A builtin with no spec pays nothing either.
	const char* other[] = {"plain", "--x", nullptr};
	EXPECT_EQ(calls.spec_gate(nullptr, const_cast<char**>(other)), -1);
	EXPECT_EQ(mallocs_during([&] { (void)calls.spec_gate(nullptr, const_cast<char**>(other)); }), 0u);

	ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
	completer.set_providers(&providers);
	for (const char* line : {"music --", "music --color=n", "music p", "music play -"}) {
		ui::completion_result result;
		const ui::completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 4; ++i)
			completer.complete(query, result);
		ASSERT_FALSE(result.candidates.empty()) << line;
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				completer.complete(query, result);
		});
		EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a builtin's spec reached the heap";
	}
}

// The same for a fish file (#407 phase 3): read and compiled on the command's
// first Tab, then a warm Tab walks the compiled spec - subcommands a condition
// made, a hidden one, an option's values, `--opt=` - with nothing allocated.
TEST_F(AllocationTest, AWarmTabOnAFishFileCostsNoHeap) {
	const std::filesystem::path fixtures =
		std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures" / "fish";
	ui::provider_registry providers;
	tl::vector<tl::small_string> directories;
	directories.emplace_back(fixtures.string());
	providers.set_fish(tl::make_unique<ui::fish_completions>(std::move(directories)));
	ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
	completer.set_providers(&providers);
	// And #407 phase 5's: a helper's subtree, a loop's words, an option's
	// requirement and exclusion.
	for (const char* line : {"subtool b", "subtool -", "subtool build --j", "subtool build --jobs ",
	                         "subtool build --jobs=", "subtool remote add --n", "mytool start --n",
	                         "mytool st", "helped run --e", "looped get --",
	                         "looped get --beta ", "pres --binary --", "pres -e --", "pres -h --"}) {
		ui::completion_result result;
		const ui::completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 4; ++i)
			completer.complete(query, result);
		ASSERT_FALSE(result.candidates.empty()) << line;
		const size_t counted = mallocs_during([&] {
			for (int i = 0; i < 100; ++i)
				completer.complete(query, result);
		});
		EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a fish file reached the heap";
	}
}

// And for a fish file's spec read back from the spec cache (#407 phase 4): the
// rows are read in place from the cached image, and a warm Tab on them
// allocates nothing either. The first session writes the entry, the second
// reads it.
TEST_F(AllocationTest, AWarmTabOnACachedFishSpecCostsNoHeap) {
	const std::filesystem::path fixtures =
		std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures" / "fish";
	const lesh::testing::temp_path cache;
	for (int session = 0; session < 2; ++session) {
		ui::provider_registry providers;
		tl::vector<tl::small_string> directories;
		directories.emplace_back(fixtures.string());
		auto fish = tl::make_unique<ui::fish_completions>(std::move(directories),
		                                                  tl::small_string{cache.dir()});
		const ui::fish_completions& reads = *fish;
		providers.set_fish(std::move(fish));
		ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
		completer.set_providers(&providers);
		// `pres`: an option's requirement and exclusion, read from the image.
		for (const char* line : {"subtool b", "subtool build --jobs=", "subtool remote add --n",
		                         "pres --binary --", "pres -e --"}) {
			ui::completion_result result;
			const ui::completion_query query{line, std::string_view{line}.size()};
			for (int i = 0; i < 4; ++i)
				completer.complete(query, result);
			ASSERT_FALSE(result.candidates.empty()) << line;
			const size_t counted = mallocs_during([&] {
				for (int i = 0; i < 100; ++i)
					completer.complete(query, result);
			});
			EXPECT_EQ(counted, 0u) << line << ": a warm Tab on a cached fish spec reached the heap";
		}
		EXPECT_EQ(reads.parses(), session == 0 ? 2u : 0u);
		EXPECT_EQ(reads.cache().stats().hits, session == 0 ? 0u : 2u);
	}
}

#endif
