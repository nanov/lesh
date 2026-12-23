// The compass. See issue #7.
//
// Not a benchmark suite - a small set of numbers that answer "are we going the
// wrong way?". Introduced gradually from Phase 0 and promoted to a gate in
// Phase 4, per the scope spec.
//
// Two kinds of number, deliberately:
//
//   Allocation counts are DETERMINISTIC. They are the real signal, they can be
//   asserted rather than eyeballed, and they need no quiet machine. Run these in
//   Debug, where the counters are compiled in.
//
//   Timings are NOISY and only meaningful in Release, where the optimiser has
//   run. Treat them as an order of magnitude, never as a regression test.
//
// Build:  cmake --build --preset bench --target lesh_bench
// Run:    ./build/bench/tools/lesh_bench

#include "fiber/scheduler.h"
#include "leshnici/leshnici.h"
#include "leshper/abi.h"
#include "leshper/blit.h"
#include "leshper/surface.h"
#include "leshper/registry.h"
#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "leshper/event.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/jobs.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/expander.h"
#include "runtime/prompt_escapes.h"
#include "runtime/shell_state.h"
#include "substrate/grapheme.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"
#include "ui/history/store.h"
#include "ui/history_search.h"
#include "ui/loop.h"
#include "ui/reactor_call.h"
#include "ui/reactors.h"
#include "ui/shell_side.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <tuple>
#include <string_view>
#include <vector>

using namespace lesh;
using namespace std::chrono;

namespace {

struct Case {
	const char* name;
	const char* source;
};

// Deliberately ordinary command lines. Measuring pathological input would tell us
// about the pathology rather than about the shell.
const std::vector<Case> kCases = {
	{"bare word",          "echo"},
	{"three words",        "echo hello world"},
	{"quoted",             "echo \"hello world\" 'literal'"},
	{"one parameter",      "echo $HOME"},
	{"parameter in word",  "echo pre$HOME-post"},
	{"pipeline",           "cat file | grep pattern | wc -l"},
	{"redirection",        "cmd arg > out 2>&1"},
	{"and-or chain",       "a && b || c && d"},
	{"long argv",          "ls -la -h -R --color=auto /usr /var /etc /tmp /opt"},
};

template <typename F>
double time_ns(size_t iterations, F&& body) {
	const auto start = steady_clock::now();
	for (size_t i = 0; i < iterations; ++i)
		body();
	const auto elapsed = steady_clock::now() - start;
	return static_cast<double>(duration_cast<nanoseconds>(elapsed).count()) / iterations;
}

void report_header(const char* title) {
	std::printf("\n%s\n", title);
	std::printf("%-22s %10s %10s %10s %12s\n",
	            "case", "pool", "heap", "bytes", "ns/op");
	std::printf("%-22s %10s %10s %10s %12s\n",
	            "----------------------", "----------", "----------", "----------", "------------");
}

// Keeps the optimiser from deleting a scan whose result nothing reads.
volatile int benchmark_sink = 0;

// The fiber under the switch-cost measurement below: yield, forever. One slice
// is one `yield` plus the resume that follows it, i.e. one round trip.
void yield_forever(fiber::scheduler& on, void* /*userdata*/) {
	for (;;)
		on.yield();
}

// ---------------------------------------------------------------------------
// THE AUTOSUGGESTER'S WORST CASE (#206), and the harness it needs
// ---------------------------------------------------------------------------
//
// A history whose entries share no prefix with what is typed, so the walk runs
// to the end: no strict extension is ever found, `max_matches` is zero, and
// every one of the entries is examined. That is the shape #202 measured at 6x
// under ASan and the one this section re-measures in release.
//
// The history is deliberately ordinary lines rather than one repeated string:
// `match_entry` in prefix mode compares the first bytes, so entries that all
// begin with the same character would measure a different comparison than a
// real history does.
ui::vector_history_source novel_history(std::size_t entries) {
	std::vector<std::string> lines;
	lines.reserve(entries);
	static const char* const shapes[] = {
		"git commit -m \"work on %zu\"", "ls -la /usr/share/doc/%zu",
		"cat file%zu.txt | grep pattern | wc -l", "make -j8 target%zu",
		"echo hello world %zu", "grep -rn needle src/%zu",
	};
	char line[128];
	for (std::size_t i = 0; i < entries; ++i) {
		std::snprintf(line, sizeof(line), shapes[i % 6], i);
		lines.emplace_back(line);
	}
	return ui::vector_history_source{std::move(lines)};
}

// The host, over a pipe, with the real autosuggester on its real fiber. The
// output goes to /dev/null rather than to a pipe nobody drains: a render per
// keystroke fills a 64 KB pipe long before the measurement is over.
struct driven_loop {
	driven_loop() {
		std::ignore = ::pipe(_in);
		::fcntl(_in[0], F_SETFL, O_NONBLOCK);
		// `LESH_BENCH_BYTES=1` sends the frames to an unlinked temp file instead
		// of /dev/null (#395), so a row can report the bytes it wrote per op. A
		// separate pass: the timed rows keep /dev/null and stay comparable.
		if (counting_bytes()) {
			char name[] = "/tmp/lesh_bench_bytes.XXXXXX";
			_null = ::mkstemp(name);
			if (_null >= 0)
				::unlink(name);
		} else {
			_null = ::open("/dev/null", O_WRONLY);
		}
		options.manage_terminal = false;
		options.prompt = "> ";
		// The adaptive default derives only at a truecolor terminal.
		if (const char* theme = std::getenv("LESH_BENCH_THEME");
		    theme != nullptr && std::string_view{theme} == "adaptive")
			options.capabilities.colors = leshper::color_depth::truecolor;
	}
	~driven_loop() {
		for (int fd : {_in[0], _in[1], _null})
			if (fd >= 0)
				::close(fd);
	}
	driven_loop(const driven_loop&) = delete;
	driven_loop& operator=(const driven_loop&) = delete;

	[[nodiscard]] ui::loop_fds fds() const { return ui::loop_fds{_in[0], _null}; }
	void type(std::string_view bytes) const {
		std::ignore = ::write(_in[1], bytes.data(), bytes.size());
	}

	// `LESH_BENCH_SYNC=1` brackets every frame in synchronized output (#411),
	// as on a terminal that answered DECRQM 2026 with yes.
	static void prepare(ui::event_loop& loop) {
		static const bool on = std::getenv("LESH_BENCH_SYNC") != nullptr;
		if (on)
			loop.tty().assume_synchronized_output(true);
	}

	[[nodiscard]] static bool counting_bytes() {
		static const bool on = std::getenv("LESH_BENCH_BYTES") != nullptr;
		return on;
	}
	// Bytes the loop has written so far; zero unless `counting_bytes`.
	[[nodiscard]] long long written() const {
		struct stat st {};
		if (!counting_bytes() || ::fstat(_null, &st) != 0)
			return 0;
		return static_cast<long long>(st.st_size);
	}

	ui::loop_options options;
	int _in[2]{-1, -1};
	int _null = -1;
};

// ---------------------------------------------------------------------------
// THE `$PATH` WALK (#212), and the harness it needs
// ---------------------------------------------------------------------------
//
// ADR-0011 §Open carried "the cold-cache `$PATH` sweep's contribution to
// keystroke latency has not been measured once" from ADR-0009's third amendment.
// This is the measurement. What is being priced is the one un-yielded slice on
// the highlighting path: `classify_command` polls (and therefore yields)
// immediately BEFORE each `lesh_request_command_kind`, so the unit that cannot
// be interrupted is ONE name's walk - a `::stat` plus, on a hit, an `::access`
// per `$PATH` entry.
//
// THREE NAMES, THREE COSTS, and the difference between them is the kernel's name
// cache and not this code:
//
//   a name IN A TABLE   no walk at all - an alias, a function or a builtin is
//                       answered before the filesystem is touched
//   a name that HITS    the walk stops at the first entry that has it, so `ls`
//                       costs the prefix of `$PATH` above `/bin`
//   a name that MISSES  every entry, which is the walk in full - and the case a
//                       typed prefix is in, because `g`, `gi` and `git` are
//                       three different names and the first two are nowhere
//
// COLD CACHE, HONESTLY. `purge` needs sudo and is not used. What the negative
// name cache actually caches is a (directory, name) pair, so asking for a name
// this machine has never been asked about - which is what a typed prefix IS -
// defeats it without any privileged help, and that is the "unique" column
// below. The remaining warm thing is the directory's own vnode and catalog
// pages, and the synthetic row prices those by pointing the walk at twenty
// directories created seconds ago.
struct path_knowledge final : public ui::shell_knowledge {
	explicit path_knowledge(std::string value) : _value(std::move(value)) {}

	[[nodiscard]] ui::command_kind classify(std::string_view name) const override {
		// One alias, so the "answered by a table" row is a real answer rather
		// than a walk that happened to be short.
		return name == "ll" ? ui::command_kind::alias : ui::command_kind::unknown;
	}

	// COUNTED, because "how long is one walk" is only half the question and
	// "how many walks does one keystroke take" is the other half. `path` is
	// asked exactly once per name that reaches the filesystem - after the
	// tables have declined it and after the token's memo has missed - so this
	// counter IS the number of walks.
	[[nodiscard]] bool path(std::string_view& out) const override {
		++walks;
		out = _value;
		return true;
	}

	std::string _value;
	mutable std::size_t walks = 0;
};

// Nothing executes in this file; `attach_shell` needs a shell to name.
struct idle_shell final : public ui::shell_side {
	std::int32_t execute(std::string_view) override { return 0; }
	std::int32_t port_call(std::string_view) override { return 0; }
};

// A THEME FOR THE KEY ROWS (#381 follow-up): `LESH_BENCH_THEME=plain` or
// `=derived` gives the editor, menu and picker loops a registry and a shell
// holding that theme's variables, with the shell's write count, as a real
// session has. Plain is hex pens; derived is chains of links and derivations;
// adaptive is no variables at a truecolor terminal that answered #1e1e2e on
// #cdd6f4, so the default theme's adaptive pens are the ones painted.
// The two must time the same: the theme is resolved when it changes, and a
// key reads the stored pens. Unset, the loops paint with no theme at all.
struct theme_knowledge final : public ui::shell_knowledge {
	[[nodiscard]] ui::command_kind classify(std::string_view) const override {
		return ui::command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view&) const override { return false; }
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		for (const auto& [key, value] : values)
			if (key == name) {
				out = value;
				return true;
			}
		return false;
	}
	[[nodiscard]] bool ui_settings_generation(std::uint64_t& out) const override {
		out = 1;
		return true;
	}
	std::vector<std::pair<std::string, std::string>> values;
};

void apply_bench_theme(ui::event_loop& loop, const driven_loop& driver) {
	const char* const which = std::getenv("LESH_BENCH_THEME");
	if (which == nullptr)
		return;
	static idle_shell shell;
	static theme_knowledge plain;
	static theme_knowledge derived;
	static theme_knowledge adaptive;
	if (plain.values.empty()) {
		plain.values = {
			{"LESH_COLOR_UI_FLOAT", "+#1e1e2e"},
			{"LESH_COLOR_UI_MENU_SELECTION", "#ffffff+#45475a.bold"},
			{"LESH_COLOR_UI_MENU_MATCH", "#89b4fa.bold"},
			{"LESH_COLOR_UI_FLOAT_BORDER", "#6c7086"},
			{"LESH_COLOR_UI_HINT", "#9399b2"},
			{"LESH_COLOR_UI_MENU_EXTRA", "#7f849c"},
			{"LESH_COLOR_KEYWORD", "#cba6f7"},
		};
		derived.values = {
			{"LESH_COLOR_UI_FLOAT", "+darken(#1e1e2e,0.02)"},
			{"LESH_COLOR_UI_MENU_SELECTION", "#ffffff+lighten(ui.float.bg,0.12).bold"},
			{"LESH_COLOR_UI_MENU_MATCH", "saturate(mix(ui.menu.selection.bg,#89b4fa,80%),0.2).bold"},
			{"LESH_COLOR_UI_FLOAT_BORDER", "alpha(#ffffff,ui.float.bg,0.3)"},
			{"LESH_COLOR_UI_HINT", "desaturate(ui.menu.match.fg,0.4)"},
			{"LESH_COLOR_UI_MENU_EXTRA", "mix(ui.hint.fg,ui.float.bg,0.3)"},
			{"LESH_COLOR_KEYWORD", "lighten(ui.menu.match.fg,0.05)"},
		};
	}
	leshper::registry& reg = leshper::context_of(loop.editor()).actions();
	for (const char* name : {"keyword", "ui.float", "ui.menu.selection", "ui.menu.match"}) {
		std::uint32_t ignored = 0;
		(void)lesh_style_intern(&reg, name, &ignored);
	}
	loop.attach_registry(reg);
	const std::string_view name{which};
	loop.attach_shell(shell, nullptr, nullptr,
	                  name == "derived" ? &derived : name == "adaptive" ? &adaptive : &plain);
	if (name == "adaptive") {
		loop.expect_terminal_colors();
		driver.type("\x1b]10;rgb:cdcd/d6d6/f4f4\x07\x1b]11;rgb:1e1e/1e1e/2e2e\x07");
	}
}

// The process `$PATH`, split the way `resolves_on_path` splits it.
std::vector<std::string> path_entries() {
	const char* const value = std::getenv("PATH");
	std::vector<std::string> out;
	const std::string all = value == nullptr ? std::string{} : std::string{value};
	std::size_t at = 0;
	while (at <= all.size()) {
		std::size_t colon = all.find(':', at);
		if (colon == std::string::npos)
			colon = all.size();
		std::string one = all.substr(at, colon - at);
		out.push_back(one.empty() ? std::string{"."} : std::move(one));
		at = colon + 1;
	}
	return out;
}

// Twenty directories that did not exist a moment ago, as a `$PATH` value.
// Per-pid and removed again, so a second run of the bench measures the same
// thing the first did rather than a tree the first one warmed.
struct synthetic_path {
	explicit synthetic_path(std::size_t entries)
		: root("/tmp/lesh-bench-path-" + std::to_string(::getpid())), count(entries) {
		::mkdir(root.c_str(), 0755);
		for (std::size_t i = 0; i < entries; ++i) {
			const std::string one = root + "/d" + std::to_string(i);
			::mkdir(one.c_str(), 0755);
			if (!value.empty())
				value += ':';
			value += one;
		}
	}
	~synthetic_path() {
		for (std::size_t i = 0; i < count; ++i)
			::rmdir((root + "/d" + std::to_string(i)).c_str());
		::rmdir(root.c_str());
	}
	synthetic_path(const synthetic_path&) = delete;
	synthetic_path& operator=(const synthetic_path&) = delete;

	std::string root;
	std::size_t count;
	std::string value;
};

} // namespace

void bench_prompt(bool jit) {
	// A PROMPT RENDER, WITH AND WITHOUT A LUA MODULE (#260). `render_full` on a
	// warm engine: the same typed prompt, once with the built-in `path` and once
	// with a Lua module returning a constant beside it. The difference is a Lua
	// module's per-prompt cost - the trampoline, the context refresh, the pcall
	// and the write - once per render, the memo keeping it at one call.
	std::printf("\nprompt render (render_full, warm)\n");
	{
		tl::buffer_pool pool{BUFFER_POOL_SIZE};
		runtime::shell_state state;
		runtime::tree_walking_executor exec{pool, state};
		char scratch[] = "/tmp/lesh-bench-XXXXXX";
		const std::string dir = ::mkdtemp(scratch) != nullptr ? scratch : "/tmp";
		lua::runtime lua{state, exec, lua::locations{dir + "/config", dir + "/cache"}};
		leshper::state s;
		ui::prompt::engine engine;
		leshnici::install_prompt_modules(engine);  // `git`, as the shell has it
		static constexpr lua::prompt_abi kVerbs{
			&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg,
			&lesh_prompt_last_status, &lesh_prompt_set_surfaces,
		};
		leshper::context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
		(void)lua.run_string("lesh.prompt.module('tag', function(ctx) return 'tag' end)", "bench");
		// THE JIT, FOR THE BENCH ONLY (#284): switched on the way a script
		// would, and every trace started or abandoned counted, so a row can say
		// whether its loop was compiled at all.
		if (jit) {
			std::printf("(LuaJIT's compiler ON for every row below)\n");
			(void)lua.run_string(
				"jit.on()\n"
				// lj_traceerr.h's first seventeen, in order; jit.vmdef is not
				// reachable through lesh's `require`.
				"local NAMES = { [0] = 'error or hook while recording', 'trace too short',\n"
				"  'trace too long', 'trace too deep', 'too many snapshots', 'blacklisted',\n"
				"  'retry recording', 'NYI: bytecode', 'leaving loop in root trace',\n"
				"  'inner loop in root trace', 'loop unroll limit reached', 'bad argument type',\n"
				"  'JIT disabled for function', 'call unroll limit reached',\n"
				"  'down-recursion, restarting', 'NYI: FastFunc variant', 'NYI: return to lower frame' }\n"
				"TRACES, ABORTS, WHY = 0, 0, {}\n"
				"jit.attach(function(what, tr, func, pc, otr, oex)\n"
				"  if what == 'stop' then TRACES = TRACES + 1\n"
				"  elseif what == 'abort' then\n"
				"    ABORTS = ABORTS + 1\n"
				"    local why = NAMES[otr] or ('error ' .. tostring(otr))\n"
				"    WHY[why] = (WHY[why] or 0) + 1\n"
				"  end\n"
				"end, 'trace')",
				"bench");
		}
		ui::prompt::state facts;
		facts.pwd = "/home/u/src";
		facts.home = "/home/u";
		const struct { const char* name; const char* code; } prompts[] = {
			{"path, char", "local P = lesh.prompt\n"
			               "P.set(P(P.path('cyan.bold'), ' ', P.char('>', '#', 'blue'), ' '))"},
			{"path, char and a Lua module", "local P = lesh.prompt\n"
			               "P.set(P(P.path('cyan.bold'), ' ', P.tag('magenta'), ' ',\n"
			               "        P.char('>', '#', 'blue'), ' '))"},
			// The README's prompt (#284), compiled from its template and from
			// typed values: the engine's program should be the same, and so
			// should the render.
			{"README prompt, template", "lesh.prompt.set("
			               "'{path:cyan.bold}( {literal:magenta.bold::\\u{e0a0}} {git:magenta.bold})"
			               " {char:blue.bold:\xc2\xbb #} ', '{literal:red::\\\\\\\\} ')"},
			{"README prompt, typed", "local P, S = lesh.prompt, lesh.styles\n"
			               "P.set(P(P.path(S(S.cyan, S.bold)),\n"
			               "        P.group(' ', P.literal('\\u{e0a0}', S(S.magenta, S.bold)), ' ',\n"
			               "                P.git(S(S.magenta, S.bold))),\n"
			               "        ' ', P.char('\xc2\xbb', '#', S(S.blue, S.bold)), ' '),\n"
			               "      P(P.literal('\\\\', S.red), ' '))"},
		};
		std::string previous;
		for (const auto& p : prompts) {
			if (!lua.run_string(p.code, "bench"))
				std::printf("  %s: %s\n", p.name, lua.last_error().c_str());
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(200000, [&] { engine.render_full(facts); }));
			std::printf("  %-40s %12.1f ns\n", p.name, best);
			const std::string out{engine.output(ui::prompt::surface_id::left)};
			if (std::string_view{p.name} == "README prompt, typed" && out != previous)
				std::printf("  (the typed render differs from the template's)\n");
			previous = out;
		}

		// ZSH'S PROMPT (#370): the same directory through runtime/prompt_escapes.h,
		// on facts handed over (`render_prompt`) and gathered from the shell the
		// way the session does (`expand_prompt`). Into a kept string, as the
		// session's scratch is.
		{
			(void)state.set("PWD", "/home/u/src");
			(void)state.set("HOME", "/home/u");
			runtime::prompt_facts zfacts;
			zfacts.pwd = "/home/u/src";
			zfacts.home = "/home/u";
			zfacts.euid = 501;
			lesh::tl::string zout;
			const struct { const char* name; const char* text; bool from_shell; } zsh_prompts[] = {
				{"zsh '%~ %# ', facts", "%~ %# ", false},
				{"zsh '%~ %# ', from the shell", "%~ %# ", true},
				{"zsh #370's PROMPT, from the shell", "%F{cyan}%~%f %(?.%#.%F{red}%#%f) ", true},
			};
			for (const auto& p : zsh_prompts) {
				double best = 1e18;
				for (int round = 0; round < 7; ++round)
					best = std::min(best, time_ns(200000, [&] {
						zout.clear();
						if (p.from_shell)
							runtime::expand_prompt(state, p.text, runtime::prompt_expansion::full, zout);
						else
							runtime::render_prompt(p.text, zfacts, runtime::prompt_flags{}, zout);
					}));
				std::printf("  %-40s %12.1f ns\n", p.name, best);
			}
		}

		// SETTING IT (#284): the same two forms set 1,000 times in one chunk,
		// per set - the template compiled by the engine, and the typed values
		// composed in Lua and laid out in the one crossing.
		std::printf("\nprompt set, the README's prompt (per set, in one chunk of 1,000)\n");
		const struct { const char* name; const char* code; } sets[] = {
			{"template from Lua (P.set of two strings)",
			 "local P = lesh.prompt\n"
			 "for i = 1, 1000 do P.set('{path:cyan.bold}( {literal:magenta.bold::\\u{e0a0}}"
			 " {git:magenta.bold}) {char:blue.bold:\xc2\xbb #} ', '{literal:red::\\\\\\\\} ') end"},
			{"typed (compose and P.set)",
			 "local P, S = lesh.prompt, lesh.styles\n"
			 "for i = 1, 1000 do P.set(P(P.path(S(S.cyan, S.bold)),\n"
			 "        P.group(' ', P.literal('\\u{e0a0}', S(S.magenta, S.bold)), ' ',\n"
			 "                P.git(S(S.magenta, S.bold))),\n"
			 "        ' ', P.char('\xc2\xbb', '#', S(S.blue, S.bold)), ' '),\n"
			 "      P(P.literal('\\\\', S.red), ' ')) end"},
			// The style share of the typed row: its five styles alone.
			{"its styles alone (four S(a, b), S.red)",
			 "local S = lesh.styles\n"
			 "for i = 1, 1000 do local a, b, c, d, e = S(S.cyan, S.bold), S(S.magenta, S.bold),\n"
			 "  S(S.magenta, S.bold), S(S.blue, S.bold), S.red end"},
		};
		for (const auto& p : sets) {
			if (jit)
				(void)lua.run_string("jit.flush(); TRACES, ABORTS, WHY = 0, 0, {}", "bench");
			if (!lua.run_string(p.code, "bench"))
				std::printf("  %s: %s\n", p.name, lua.last_error().c_str());
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(1, [&] { (void)lua.run_string(p.code, "bench"); }) / 1000.0);
			std::printf("  %-40s %12.1f ns\n", p.name, best);
			if (jit)
				(void)lua.run_string(
					"io.write(string.format('    %d traces compiled, %d aborted', TRACES, ABORTS))\n"
					"for why, n in pairs(WHY) do io.write(string.format('; %dx %s', n, why)) end\n"
					"io.write('\\n') io.flush()",
					"bench");
		}
		::rmdir(dir.c_str());
	}
}

void bench_repaint() {
	// A WARM REPAINT, ON ITS OWN (#293). `render` with nothing changed since the
	// last one: lay out, diff against the previous frame, write the (empty)
	// difference. The keystroke row above has one of these in it; this is the
	// repaint without the reactors around it. Three shapes: one short line, a
	// buffer that soft-wraps over several rows, and a three-line buffer.
	std::printf("\nrepaint (render, warm, nothing changed)\n");
	{
		const struct { const char* name; std::string text; } shapes[] = {
			{"one line", "echo one two | grep -n three >o"},
			{"soft-wrapped, 4 rows", std::string(300, 'x')},
			{"three lines", "for f in *\ndo echo \"$f\"\ndone"},
			// The fair comparison for the soft wrap (#301): its 300 characters
			// on four hard lines, and a quarter of them on one.
			{"four hard lines, 300 chars", std::string(75, 'x') + '\n' + std::string(75, 'x')
			                                    + '\n' + std::string(75, 'x') + '\n'
			                                    + std::string(75, 'x')},
			{"one line, 75 chars", std::string(75, 'x')},
		};
		for (const auto& shape : shapes) {
			driven_loop driver;
			ui::event_loop loop{driver.fds(), driver.options};
			loop.enter_read();
			leshper::state& s = loop.editor();
			s.columns = 80;
			s.rows = 24;
			leshper::apply_edit(s, leshper::position{}, leshper::position{}, shape.text);
			for (int i = 0; i < 8; ++i)
				loop.render();
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(20000, [&] { loop.render(); }));
			std::printf("  %-40s %12.1f ns\n", shape.name, best);
		}
	}
}

// THE EDITOR'S OWN ROWS (#350 stage 6b). Nanoseconds per operation, the median
// of five rounds, on the release binary:
//
//   keystroke     one `step` on a warm 60-byte line: a typed `x`, then a
//                 Backspace, alternating; each is one operation
//   render        an edit at the end of a 60-byte line, then `render`
//   long redraw   the same on a 2000-byte line that soft-wraps over 25 rows
//   paste         one bracketed paste of a 100 KB line into an empty buffer,
//                 then the clear an accept makes
//
// No reactors run (`render` is called directly), so these are the editor's
// costs: dispatch, the buffer, undo, layout and the blit.
template <typename F>
double median_ns(std::size_t iterations, F&& body) {
	double rounds[5];
	for (double& one : rounds)
		one = time_ns(iterations, body);
	std::sort(std::begin(rounds), std::end(rounds));
	return rounds[2];
}

// Under `LESH_BENCH_BYTES`, what `one` writes per call over 1000 calls: the
// frame bytes a row costs the terminal, printed under the row's timing.
template <typename F>
void report_bytes(const driven_loop& driver, F&& one) {
	if (!driven_loop::counting_bytes())
		return;
	const long long before = driver.written();
	for (int i = 0; i < 1000; ++i)
		one();
	std::printf("  %-40s %12.1f bytes/op\n", "",
	            static_cast<double>(driver.written() - before) / 1000.0);
}

void bench_editor() {
	std::printf("\neditor (ns per op, median of 5)\n");
	const std::string line(60, 'x');
	{
		leshper::state s;
		leshper::apply_edit(s, leshper::position{}, leshper::position{}, line);
		bool insert = true;
		const auto one = [&] {
			(void)leshper::step(s, insert ? leshper::event{leshper::key_event::of(char32_t{'x'})}
			                              : leshper::event{leshper::key_event::of(
												leshper::named_key::backspace)});
			insert = !insert;
		};
		for (int i = 0; i < 1000; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", "keystroke (type x / backspace)", median_ns(200000, one));
	}
	const auto render_row = [&](const char* name, std::size_t length, std::size_t iterations) {
		driven_loop driver;
		ui::event_loop loop{driver.fds(), driver.options};
		apply_bench_theme(loop, driver);
		driven_loop::prepare(loop);
		loop.enter_read();
		leshper::state& s = loop.editor();
		s.columns = 80;
		s.rows = 40;
		leshper::apply_edit(s, leshper::position{}, leshper::position{}, std::string(length, 'x'));
		bool insert = true;
		const auto one = [&] {
			const leshper::position end = s.buffer.end_position();
			if (insert)
				leshper::apply_edit(s, end, end, "y");
			else
				leshper::apply_edit(s, s.buffer.previous_position(end), end, "");
			insert = !insert;
			loop.render();
		};
		for (int i = 0; i < 100; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", name, median_ns(iterations, one));
		report_bytes(driver, one);
	};
	render_row("render (edit + render, 60 bytes)", 60, 20000);
	render_row("long redraw (edit + render, 2000 bytes)", 2000, 5000);
	{
		leshper::state s;
		leshper::paste_event paste;
		const std::string big(100 * 1024, 'p');
		paste.text = std::string_view{big};
		const leshper::event pasted{paste};
		const auto one = [&] {
			(void)leshper::step(s, pasted);
			leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), "");
			s.undo.reset();
		};
		for (int i = 0; i < 10; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", "paste 100 KB line (+ clear)", median_ns(200, one));
	}
}

// A KEY IN AN OPEN MENU (#381): Down then Up, alternating, each one `step` and
// one `render` through the loop, over twelve candidates on an 80x40 screen.
// Once with the menu below the line, once with the completion popup, so the
// two compare like with like.
// THE BLITTER ALONE (#395): a twelve-row popup-shaped frame - a reverse,
// coloured selection, bold underlined match text, a dimmed description - with
// the selection moving down one row and back, as `update` sees a menu key; and
// the whole frame painted, as an open does. No layout and no write, so the
// rows price the diff and the SGR switches and nothing else.
void bench_blit() {
	std::printf("\nblitter (popup-shaped 40x12 frame, ns per op, median of 5)\n");
	using leshper::attribute;
	using leshper::color;
	using leshper::style;
	leshper::cluster_pool pool;
	const auto frame = [&](std::uint16_t selected) {
		leshper::surface made{40, 12};
		const style frame_pen{color::of_index(2), color::of_index(8), attribute::none};
		const style hit{color::of_default(), color::of_default(),
		                attribute::bold | attribute::underline};
		const style tail{color::of_index(244), color::of_default(), attribute::dim};
		for (std::uint16_t row = 0; row < 12; ++row) {
			const bool on = row == selected;
			const style sel{color::of_index(2), on ? color::of_index(8) : color::of_default(),
			                on ? attribute::reverse : attribute::none};
			std::uint16_t at = made.write(pool, row, 0, " c", sel);
			at = static_cast<std::uint16_t>(at + made.write(pool, row, at, " ", frame_pen));
			at = static_cast<std::uint16_t>(at + made.write(pool, row, at, "ch", hit));
			at = static_cast<std::uint16_t>(at + made.write(pool, row, at, "eckout", style{}));
			(void)made.write(pool, row, static_cast<std::uint16_t>(at + 4), "switch branches", tail);
		}
		return made;
	};
	const leshper::surface first = frame(0);
	const leshper::surface second = frame(1);
	const leshper::blitter blit{pool};
	tl::small_string out;
	bool down = true;
	const auto move = [&] {
		out.clear();
		blit.update_into(down ? first : second, down ? second : first, out);
		down = !down;
		benchmark_sink += static_cast<int>(out.size());
	};
	std::printf("  %-40s %12.1f ns  (%zu bytes)\n", "update (selection moves)",
	            median_ns(200000, move), out.size());
	const auto paint = [&] {
		out.clear();
		blit.paint_into(first, out);
		benchmark_sink += static_cast<int>(out.size());
	};
	std::printf("  %-40s %12.1f ns  (%zu bytes)\n", "paint (whole frame)", median_ns(50000, paint),
	            out.size());
}

void bench_menu(std::string_view only) {
	std::printf("\nmenu key (step + render, ns per key, median of 5)\n");
	const auto menu_row = [](const char* name, leshper::complete_menu menu) {
		driven_loop driver;
		ui::event_loop loop{driver.fds(), driver.options};
		apply_bench_theme(loop, driver);
		driven_loop::prepare(loop);
		loop.enter_read();
		leshper::state& s = loop.editor();
		s.columns = 80;
		s.rows = 40;
		leshper::apply_edit(s, leshper::position{}, leshper::position{}, "git ch");
		for (const char* one : {"checkout", "cherry", "cherry-pick", "check-attr", "check-ignore",
		                        "check-mailmap", "check-ref-format", "checkout-index", "chmod",
		                        "chown", "chroot", "chsh"}) {
			leshper::pager_candidate made;
			made.text.assign(one);
			made.kind = leshper::pager_kind::word;
			made.origin = static_cast<std::uint8_t>(leshper::pager_origin::command);
			made.first_span = static_cast<std::uint32_t>(s.pager.spans.size());
			made.span_count = 1;
			s.pager.spans.push_back(leshper::panel_span{0, 2});
			s.pager.candidates.push_back(made);
		}
		s.pager.open = true;
		s.pager.menu = menu;
		s.pager.replace_from = leshper::position::from_byte_offset(4);
		s.pager.replace_to = s.buffer.end_position();
		s.keymaps.push(leshper::keymap_registry::pager);
		bool down = true;
		const auto one = [&] {
			(void)leshper::step(s, leshper::event{leshper::key_event::of(
				down ? leshper::named_key::down : leshper::named_key::up)});
			down = !down;
			loop.render();
		};
		for (int i = 0; i < 100; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", name, median_ns(20000, one));
		report_bytes(driver, one);
	};
	// `lesh_bench menu below` or `menu popup` runs one row, for a process-wide
	// instruction count of one menu.
	if (only != "popup")
		menu_row("menu below (Down/Up + render)", leshper::complete_menu::select);
	if (only != "below")
		menu_row("popup (Down/Up + render)", leshper::complete_menu::popup);
}

// CTRL-R AND THE FIRST UP (#251, #378, #381 step 4), on a 100k-entry history
// through the session's own host, each one `step` and one `render` on an 80x40
// screen. `open` is Ctrl-R and Esc, alternating - the open takes the index's
// snapshot, so it is the human-rate cost; `move` is Down and Up inside the
// window, which asks the host nothing, so it is the picker's own dispatch and
// paint; `key` is a letter typed and erased in an open Ctrl-R, the
// per-keystroke filter, window and repaint; `first Up` is Up with `make` typed,
// the walk opened over the kept index, then the line put back.
void bench_picker(std::string_view only) {
	std::printf("\nCtrl-R and first Up (100k entries, step + render, ns per op, median of 5)\n");
	ui::history::store storage;   // memory-only: nothing to open
	for (int at = 0; at < 100000; ++at) {
		const std::string cmd = (at % 7 == 0 ? "git status --short " : "make test ")
		                        + std::to_string(at);
		(void)storage.add(cmd, "/tmp", false);
	}
	ui::editor_host host;
	host.set_history(&storage);
	const auto row = [&](const char* name, std::size_t iterations, auto&& set, auto&& one) {
		driven_loop driver;
		ui::event_loop loop{driver.fds(), driver.options};
		apply_bench_theme(loop, driver);
		driven_loop::prepare(loop);
		loop.enter_read();
		leshper::state& s = loop.editor();
		s.columns = 80;
		s.rows = 40;
		leshper::context_of(s).actions().host = &host;
		set(s);
		const auto timed = [&] {
			one(s);
			loop.render();
		};
		for (int i = 0; i < 20; ++i)
			timed();
		std::printf("  %-40s %12.1f ns\n", name, median_ns(iterations, timed));
		report_bytes(driver, timed);
	};
	const auto press = [](leshper::state& s, char32_t key) {
		(void)leshper::step(s, leshper::event{leshper::key_event::of(key)});
	};
	if (only.empty() || only == "open") {
		bool open = true;
		row("Ctrl-R open / Esc (+ render)", 2000, [](leshper::state&) {},
		    [&](leshper::state& s) {
			    press(s, open ? 0x12 : 0x1B);
			    open = !open;
		    });
	}
	if (only.empty() || only == "move") {
		bool down = true;
		row("Ctrl-R Down/Up (+ render)", 20000,
		    [&](leshper::state& s) {
			    press(s, 0x12);
			    for (const char one : std::string_view{"git"})
				    press(s, static_cast<char32_t>(one));
		    },
		    [&](leshper::state& s) {
			    (void)leshper::step(s, leshper::event{leshper::key_event::of(
				                           down ? leshper::named_key::down : leshper::named_key::up)});
			    down = !down;
		    });
	}
	if (only.empty() || only == "key") {
		bool type = true;
		row("Ctrl-R key (type/erase + render)", 2000,
		    [&](leshper::state& s) {
			    press(s, 0x12);
			    for (const char one : std::string_view{"git sh"})
				    press(s, static_cast<char32_t>(one));
		    },
		    [&](leshper::state& s) {
			    if (type)
				    press(s, U'o');
			    else
				    (void)leshper::step(s, leshper::event{leshper::key_event::of(
					                           leshper::named_key::backspace)});
			    type = !type;
		    });
	}
	// `history_up` (ADR-0023 step 5): the full panel - columns, numbers, the
	// strip, the query row - opened over `make` and closed, and Down/Up in it.
	if (only.empty() || only == "hup") {
		for (const std::string_view line : {std::string_view{}, std::string_view{"make"}}) {
			bool open = true;
			row(line.empty() ? "history_up open / Esc (+ render)"
			                 : "history_up open over `make` / Esc",
			    2000,
			    [&](leshper::state& s) {
				    leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), line);
			    },
			    [&](leshper::state& s) {
				    if (open)
					    (void)leshper::context_of(s).loop().invoke(s, "history_up",
					                                               leshper::invocation{});
				    else
					    press(s, 0x1B);
				    open = !open;
			    });
		}
		bool down = true;
		row("history_up Down/Up (+ render)", 20000,
		    [](leshper::state& s) {
			    (void)leshper::context_of(s).loop().invoke(s, "history_up", leshper::invocation{});
		    },
		    [&](leshper::state& s) {
			    (void)leshper::step(s, leshper::event{leshper::key_event::of(
				                           down ? leshper::named_key::up : leshper::named_key::down)});
			    down = !down;
		    });
	}
	if (only.empty() || only == "up")
		row("first Up with text", 2000,
		    [](leshper::state& s) {
			    leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), "make");
		    },
		    [](leshper::state& s) {
			    (void)leshper::step(
				    s, leshper::event{leshper::key_event::of(leshper::named_key::up)});
			    s.walk.end();
			    leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), "make");
			    s.cursor = s.buffer.end_position();
		    });
}

// ONE TAB'S COMPLETER (#371). `shell_completer::complete` over a warm
// `directory_cache`, which is what a session's Tab calls before the pager sees
// anything: the token is classified, the listing is searched and the
// candidates are quoted and sorted. Four queries: a command name over the real
// `$PATH`, a whole directory, a prefix in it, and a prefix nothing has (the
// shape a fuzzy fallback pays for). Nanoseconds per call, the median of five.
void bench_complete() {
	std::printf("\ncompletion (shell_completer::complete, warm cache, ns per Tab)\n");
	const char* const env_path = std::getenv("PATH");
	const path_knowledge knowledge{env_path == nullptr ? std::string{} : std::string{env_path}};
	ui::directory_cache cache;
	const ui::shell_completer completer{&knowledge, cache};
	const struct { const char* name; std::string_view line; } queries[] = {
		{"command `g` over $PATH", "g"},
		{"path `/usr/bin/` (whole listing)", "ls /usr/bin/"},
		{"path `/usr/bin/py`", "ls /usr/bin/py"},
		{"path `/usr/bin/zzq` (no match)", "ls /usr/bin/zzq"},
	};
	ui::completion_result result;
	for (const auto& query : queries) {
		const ui::completion_query asked{query.line, query.line.size()};
		for (int i = 0; i < 20; ++i)
			completer.complete(asked, result);
		const double ns = median_ns(2000, [&] {
			completer.complete(asked, result);
			benchmark_sink += static_cast<int>(result.candidates.size());
		});
		std::printf("  %-40s %12.1f ns  (%zu candidates)\n", query.name, ns,
		            result.candidates.size());
	}
	// The same four under the settings lesh matched with before #371 - case
	// sensitive, no fuzzy fallback - so a binary from before #371 and one from
	// after compare like with like.
	std::printf("  -- case = sensitive, fuzzy = false\n");
	leshper::completion_settings legacy;
	legacy.match_case = leshper::complete_case::sensitive;
	legacy.fuzzy = false;
	for (const auto& query : queries) {
		const ui::completion_query asked{query.line, query.line.size(), &legacy};
		for (int i = 0; i < 20; ++i)
			completer.complete(asked, result);
		const double ns = median_ns(2000, [&] {
			completer.complete(asked, result);
			benchmark_sink += static_cast<int>(result.candidates.size());
		});
		std::printf("  %-40s %12.1f ns  (%zu candidates)\n", query.name, ns,
		            result.candidates.size());
	}
}

// THE TERMINAL'S READ PATH (#264). One `turn` that reads, decodes and walks
// what was written to the loop's input: a typed key (`x`, then Backspace,
// alternating) and a 1 KB bracketed paste into an empty line, then cleared.
// No reactors, so this is the drain and the editor's step around it. Run with
// `bytes` to price the per-byte reads a kernel without TIOCSTI gets.
void bench_typeahead(bool per_byte) {
	std::printf("\nterminal read path (ns per turn, median of 5)%s\n",
	            per_byte ? ", per-byte reads" : "");
	{
		driven_loop driver;
		driver.options.per_byte_reads = per_byte;
		ui::event_loop loop{driver.fds(), driver.options};
		loop.enter_read();
		bool insert = true;
		const auto one = [&] {
			driver.type(insert ? std::string_view{"x"} : std::string_view{"\x7f"});
			insert = !insert;
			benchmark_sink += loop.turn(0).events;
		};
		for (int i = 0; i < 1000; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", "typed key (x / backspace)", median_ns(20000, one));
	}
	{
		driven_loop driver;
		driver.options.per_byte_reads = per_byte;
		ui::event_loop loop{driver.fds(), driver.options};
		loop.enter_read();
		const std::string paste = "\x1b[200~" + std::string(1024, 'p') + "\x1b[201~";
		const auto one = [&] {
			driver.type(paste);
			benchmark_sink += loop.turn(0).events;
			leshper::state& s = loop.editor();
			leshper::apply_edit(s, leshper::position{}, s.buffer.end_position(), "");
			s.undo.reset();
		};
		for (int i = 0; i < 100; ++i)
			one();
		std::printf("  %-40s %12.1f ns\n", "1 KB bracketed paste (+ clear)", median_ns(5000, one));
	}
}

// THE LUA ASYNC AND JIT ROWS (#261). `lesh_bench lua` runs every row twice:
// once with ADR-0006's global off, once with the engine on and every chunk
// lesh loads marked interpreted. The acceptance rule is that the second costs
// nothing against the first on startup, a hook dispatch and a key callback.
void bench_lua_mode(bool engine) {
	lua::set_jit_engine(engine);
	std::printf("\n-- JIT engine %s%s --\n", engine ? "ON" : "OFF",
	            engine ? ", every loaded chunk marked interpreted" : " (global off)");
	char scratch[] = "/tmp/lesh-bench-XXXXXX";
	const std::string dir = ::mkdtemp(scratch) != nullptr ? scratch : "/tmp";
	static constexpr const char* kConfig =
		"lesh.alias{ ll = 'ls -l', la = 'ls -la', gs = 'git status' }\n"
		"lesh.var{ EDITOR = 'vi' }\n"
		"local P = lesh.prompt\n"
		"P.set(P(P.path('cyan.bold'), ' ', P.char('>', '#', 'blue'), ' '))\n"
		"lesh.keymap.set('emacs', 'ctrl+g', function(buf) local n = buf:len() end)\n"
		"lesh.on('precmd', function(ev) local s = ev.status end)\n"
		"local t = {}\n"
		"for i = 1, 200 do t[i] = ('item%d'):format(i) end\n";

	// STARTUP: a fresh runtime, its prelude and a small init.lua, as a session
	// pays it once.
	{
		double best = 1e18;
		for (int round = 0; round < 7; ++round)
			best = std::min(best, time_ns(50, [&] {
				tl::buffer_pool pool{BUFFER_POOL_SIZE};
				runtime::shell_state state;
				runtime::tree_walking_executor exec{pool, state};
				lua::runtime lua{state, exec, lua::locations{dir + "/config", dir + "/cache"}};
				leshper::state s;
				lua.set_reporting(false);
				lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
				if (!lua.run_string(kConfig, "init"))
					std::printf("  startup: %s\n", lua.last_error().c_str());
			}));
		std::printf("  %-44s %12.1f us\n", "startup (state, prelude, init)", best / 1000.0);
	}

	tl::buffer_pool pool{BUFFER_POOL_SIZE};
	runtime::shell_state state;
	runtime::tree_walking_executor exec{pool, state};
	lua::runtime lua{state, exec, lua::locations{dir + "/config", dir + "/cache"}};
	leshper::state s;
	lua.set_reporting(false);
	lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
	if (!lua.run_string(kConfig, "init"))
		std::printf("  init: %s\n", lua.last_error().c_str());

	// A HOOK DISPATCH: `precmd` to one Lua handler.
	{
		lesh_hook_event post{};
		post.event = LESH_HOOK_PRECMD;
		post.status = 1;
		double best = 1e18;
		for (int round = 0; round < 7; ++round)
			best = std::min(best, time_ns(200000, [&] { state.run_hooks(post); }));
		std::printf("  %-44s %12.1f ns\n", "hook dispatch (precmd, one handler)", best);
	}

	// A KEY CALLBACK: Ctrl-G, a Lua function reading the view.
	{
		leshper::apply_edit(s, leshper::position{}, leshper::position{}, "echo hello world");
		double best = 1e18;
		for (int round = 0; round < 7; ++round)
			best = std::min(best, time_ns(200000, [&] {
				s.cursor = s.buffer.end_position();
				(void)leshper::step(s, leshper::key_event::of(char32_t{0x07}));
			}));
		std::printf("  %-44s %12.1f ns\n", "key callback (Ctrl-G, Lua-bound)", best);
	}

	// THE WORST TIMER TICK: all 256 timers due at once, each a protected call
	// of a callback that does a little work.
	{
		if (!lua.run_string("ticks = 0\n"
		                    "for i = 1, 256 do assert(lesh.timer(1000000, function(ev) ticks = ticks + 1 end)) end",
		                    "timers"))
			std::printf("  timers: %s\n", lua.last_error().c_str());
		std::vector<std::string> names;
		for (int i = 0; i < 256; ++i)
			names.push_back("lua_timer_" + std::to_string(i));
		auto& loop = leshper::context_of(s).loop();
		double best = 1e18;
		for (int round = 0; round < 7; ++round)
			best = std::min(best, time_ns(200, [&] {
				for (const std::string& name : names)
					(void)loop.invoke(s, name, {});
			}));
		std::printf("  %-44s %12.1f us (%.0f ns a timer)\n", "worst timer tick (256 callbacks)",
		            best / 1000.0, best / 256.0);
	}

	// A WARM JOB-CALLBACK DISPATCH: `yes` keeps the pipe full; the read is not
	// timed, the dispatch of the chunk to its stdout callback is.
	{
		if (!lua.run_string("n = 0\n"
		                    "JOB = lesh.job({ 'yes' }, { max_bytes = 4096, stdout = function(c) n = n + #c end })",
		                    "job"))
			std::printf("  job: %s\n", lua.last_error().c_str());
		lua::jobs& jobs = *lua.shell_jobs();
		const auto fill = [&] {
			for (;;) {
				jobs.service();
				for (const lua::job_record& r : jobs.records())
					if (r.in_use && !r.outcome.out.empty())
						return;
			}
		};
		double best = 1e18;
		for (int round = 0; round < 7; ++round) {
			std::int64_t total = 0;
			constexpr int kChunks = 2000;
			for (int i = 0; i < kChunks; ++i) {
				fill();
				const auto start = steady_clock::now();
				jobs.dispatch();
				total += duration_cast<nanoseconds>(steady_clock::now() - start).count();
			}
			best = std::min(best, static_cast<double>(total) / kChunks);
		}
		std::printf("  %-44s %12.1f ns\n", "job callback dispatch (one chunk, warm)", best);
		(void)lua.run_string("JOB:kill('KILL')", "job");
	}

	// A WARM LUA REACTOR COMPUTE (#309): the registered function run against a
	// snapshot on this stack, as the allocation gate drives it - no fiber, so
	// `req:superseded()` answers without yielding. The empty body is the
	// dispatch; the others add one emit or ten polls to it.
	{
		if (!lua.run_string("lesh.reactor{ name = 'bench_empty', events = { 'buffer_changed' },\n"
		                    "  run = function(req) end }\n"
		                    "lesh.reactor{ name = 'bench_name', events = { 'buffer_changed' },\n"
		                    "  run = function(req) req:span(1, 4, 'comment') end }\n"
		                    "local S = lesh.styles\n"
		                    "lesh.reactor{ name = 'bench_pen', events = { 'buffer_changed' },\n"
		                    "  run = function(req) req:span(1, 4, S(S.cyan, S.bold)) end }\n"
		                    "local CB = S(S.cyan, S.bold)\n"
		                    "lesh.reactor{ name = 'bench_pen_kept', events = { 'buffer_changed' },\n"
		                    "  run = function(req) req:span(1, 4, CB) end }\n"
		                    "lesh.reactor{ name = 'bench_polls', events = { 'buffer_changed' },\n"
		                    "  run = function(req) for i = 1, 10 do req:superseded() end end }\n"
		                    "lesh.reactor{ name = 'bench_walk', events = { 'buffer_changed' },\n"
		                    "  run = function(req) local s = 0 for i = 1, 100000 do s = s + i end end }",
		                    "reactors"))
			std::printf("  reactors: %s\n", lua.last_error().c_str());
		leshper::registry& reg = leshper::context_of(s).actions();
		ui::request_snapshot snapshot;
		leshper::reactor_batch batch;
		const std::atomic<bool> superseded{false};
		const struct { const char* reactor; const char* name; size_t reps = 200000; } rows[] = {
			{"bench_empty", "reactor compute (empty run, warm)"},
			{"bench_name", "reactor compute (one span, style name)"},
			{"bench_pen", "reactor compute (one span, lesh.styles value)"},
			{"bench_pen_kept", "reactor compute (one span, a kept styles value)"},
			{"bench_polls", "reactor compute (ten req:superseded())"},
			// Long enough to reach the guard's hook about 20 times, so it reads the
			// budget's clock (#363): the one row the clock's price shows in.
			{"bench_walk", "reactor compute (100k-iteration walk)", 200},
		};
		for (const auto& row : rows) {
			const auto found = reg.reactors.find(row.reactor);
			if (found == nullptr)
				continue;
			const auto once = [&] {
				ui::take_snapshot(snapshot, s, LESH_EVENT_BUFFER_CHANGED);
				ui::run_reactor_here(row.reactor, found->fn, found->userdata, snapshot,
				                     superseded, batch);
			};
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(row.reps, once));
			std::printf("  %-44s %12.1f ns\n", row.name, best);
		}
	}

	// FUZZY SCORE: 5000 candidates scored against one pattern, interpreted and
	// opted in with `lesh.jit`. Two chunks, because marking is per prototype.
	{
		static constexpr const char* kScorer =
			"local function make()\n"
			"  local byte = string.byte\n"
			"  local function score(pat, s)\n"
			"    local pi, plen, sc, run = 1, #pat, 0, 0\n"
			"    for i = 1, #s do\n"
			"      if pi <= plen and byte(s, i) == byte(pat, pi) then\n"
			"        pi = pi + 1; run = run + 1; sc = sc + run * 2\n"
			"      else run = 0 end\n"
			"    end\n"
			"    if pi <= plen then return 0 end\n"
			"    return sc - #s\n"
			"  end\n"
			"  return function(pat, list)\n"
			"    local best, total = 0, 0\n"
			"    for i = 1, #list do\n"
			"      local v = score(pat, list[i])\n"
			"      total = total + v\n"
			"      if v > best then best = v end\n"
			"    end\n"
			"    return best, total\n"
			"  end\n"
			"end\n";
		(void)lua.run_string("CANDIDATES = {}\n"
		                     "for i = 1, 5000 do CANDIDATES[i] = ('src/module_%d/file_%d_handler.lua'):format(i % 97, i) end",
		                     "fuzzy");
		if (!lua.run_string(std::string{kScorer} + "RANK_I = make()", "fuzzy_i"))
			std::printf("  fuzzy: %s\n", lua.last_error().c_str());
		if (!lua.run_string(std::string{kScorer} + "RANK_J = lesh.jit(make)()", "fuzzy_j"))
			std::printf("  fuzzy: %s\n", lua.last_error().c_str());
		const struct { const char* call; const char* name; } rows[] = {
			{"local b, t = RANK_I('mdhndl', CANDIDATES)", "fuzzy score, 5000 candidates, interpreted"},
			{"local b, t = RANK_J('mdhndl', CANDIDATES)", "fuzzy score, 5000 candidates, lesh.jit"},
		};
		for (const auto& row : rows) {
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(20, [&] { (void)lua.run_string(row.call, "fuzzy"); }));
			std::printf("  %-44s %12.1f us\n", row.name, best / 1000.0);
		}
	}
	::rmdir(dir.c_str());
}

void bench_lua() {
	bench_lua_mode(false);
	bench_lua_mode(true);
	lua::set_jit_engine(false);
}

// THE CONFIG RELOAD (#277): `lesh_bench reload [config dir]` loads init.lua
// from the directory (`~/.config/lesh` by default) as a session does, then
// times `runtime::reload` against the same state, the bytecode cache warm. The
// cache is a temporary directory: the user's is never written. Release
// numbers only.
void bench_reload(const std::string& config) {
	char scratch[] = "/tmp/lesh-bench-XXXXXX";
	const std::string cache = ::mkdtemp(scratch) != nullptr ? std::string{scratch} + "/luac" : "";
	static constexpr lua::prompt_abi kVerbs{
		&lesh_prompt_module_register, &lesh_prompt_write,  &lesh_prompt_arg,
		&lesh_prompt_last_status,     &lesh_prompt_set_surfaces, &lesh_prompt_save_surface,
		&lesh_prompt_save_module,     &lesh_prompt_restore, &lesh_prompt_discard,
	};
	const auto fresh = [&](auto&& body) {
		tl::buffer_pool pool{BUFFER_POOL_SIZE};
		runtime::shell_state state;
		state.set_interactive(true);
		runtime::tree_walking_executor exec{pool, state};
		leshper::state s;
		ui::prompt::engine engine;
		leshnici::install_prompt_modules(engine);
		leshper::context_of(s).actions().host_prompt = &engine;
		lua::runtime lua{state, exec, lua::locations{config, cache}};
		lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
		body(lua);
	};
	std::printf("config reload: %s/init.lua\n", config.c_str());
	double first = 0;
	fresh([&](lua::runtime& lua) {
		first = time_ns(1, [&] { (void)lua.run_init(); }) / 1000.0;
		if (!lua.last_error().empty())
			std::printf("  init: %s\n", lua.last_error().c_str());
	});
	std::printf("  %-44s %12.1f us\n", "startup load, cold cache (parse)", first);
	double startup = 1e18;
	for (int round = 0; round < 50; ++round)
		fresh([&](lua::runtime& lua) {
			startup = std::min(startup, time_ns(1, [&] { (void)lua.run_init(); }) / 1000.0);
		});
	std::printf("  %-44s %12.1f us\n", "startup load, warm cache (min of 50)", startup);
	fresh([&](lua::runtime& lua) {
		(void)lua.run_init();
		std::vector<double> runs;
		lesh::tl::small_string error;
		for (int round = 0; round < 500; ++round) {
			runs.push_back(time_ns(1, [&] {
				if (lua.reload(error, false) == 2)
					std::printf("  reload: %s\n", error.c_str());
			}) / 1000.0);
		}
		std::sort(runs.begin(), runs.end());
		std::printf("  %-44s %12.1f us\n", "reload, min of 500", runs.front());
		std::printf("  %-44s %12.1f us\n", "reload, median of 500", runs[runs.size() / 2]);
		std::printf("  %-44s %12.1f us\n", "reload, p99 of 500", runs[runs.size() * 99 / 100]);
	});
}

// A KEY IN THE OPEN AUTOMATIC POPUP (#457): a letter and a Backspace, over a
// directory that holds that many names, and over as many commands on `$PATH`.
// "step" is the editor alone - the filtering - and "to idle" the key through the
// loop, the frame written. "past" is a Backspace past the word the list was
// gathered for, answered from the directory cache.
void bench_popup() {
	std::printf("\nA key in the open popup (#457)\n");
	struct one_path final : public ui::shell_knowledge {
		std::string value;
		[[nodiscard]] ui::command_kind classify(std::string_view) const override {
			return ui::command_kind::unknown;
		}
		[[nodiscard]] bool path(std::string_view& out) const override {
			out = value;
			return true;
		}
		// About what a shell has.
		void enumerate(ui::name_domain which, tl::vector<tl::small_string>& into) const override {
			if (which == ui::name_domain::builtin)
				for (int i = 0; i < 90; ++i)
					into.emplace_back("builtin" + std::to_string(i));
			if (which == ui::name_domain::function)
				for (int i = 0; i < 100; ++i)
					into.emplace_back("function" + std::to_string(i));
		}
	};
	for (const std::size_t count : {std::size_t{10}, std::size_t{500}, std::size_t{5000}}) {
		char scratch[] = "/tmp/lesh_bench_popup.XXXXXX";
		if (::mkdtemp(scratch) == nullptr)
			return;
		const std::string where{scratch};
		for (std::size_t i = 0; i < count; ++i) {
			// `na...`, half of them `nam...`.
			const std::string name =
				where + (i % 2 == 0 ? "/name-" : "/nasty-") + std::to_string(i) + ".txt";
			const int fd = ::open(name.c_str(), O_CREAT | O_WRONLY, 0755);
			if (fd >= 0)
				::close(fd);
		}
		for (const bool commands : {false, true}) {
			one_path knowledge;
			knowledge.value = where;
			ui::directory_cache cache;
			ui::shell_completer completer{&knowledge, cache};
			ui::provider_registry providers;
			completer.set_providers(&providers);
			ui::editor_host host{&knowledge, &completer, &cache};
			driven_loop driver;
			ui::event_loop loop{driver.fds(), driver.options};
			leshper::registry& actions = leshper::context_of(loop.editor()).actions();
			actions.host = &host;
			actions.completion.auto_open = true;
			loop.attach_registry(actions);
			loop.enter_read();
			loop.editor().columns = 100;
			loop.editor().rows = 40;
			const auto to_idle = [&](std::string_view keys) {
				driver.type(keys);
				do {
					benchmark_sink += loop.turn(0).events;
				} while (loop.scheduler().runnable());
			};
			to_idle(commands ? std::string{"n"} : "cat " + where + "/n");
			while (!loop.editor().pager.showing())
				benchmark_sink += loop.turn(5).events;
			loop.turn(0);
			const auto key = [&](char32_t which) {
				benchmark_sink += leshper::step(loop.editor(), leshper::key_event::of(which)).size();
			};
			const std::string what = std::to_string(count) + (commands ? " commands" : " files");
			// One op is a letter and its Backspace; the row is one key.
			const std::size_t rounds = count > 1000 ? 200 : 2000;
			const auto row = [&](const char* name, double pair) {
				if (!loop.editor().pager.showing() || loop.editor().pager.stale)
					std::printf("  THE LIST DID NOT FOLLOW\n");
				std::printf("  %-14s %-34s %9.2f us a key\n", what.c_str(), name, pair / 2000.0);
			};
			// The best of ten: other work on the machine only ever adds.
			const auto best = [](std::size_t times, auto&& body) {
				double least = time_ns(times / 10, body);
				for (int i = 0; i < 9; ++i)
					least = std::min(least, time_ns(times / 10, body));
				return least;
			};
			row("step, a letter and back", best(rounds, [&] { key(U'a'); key(0x7F); }));
			key(U'a');
			row("step, to half of it and back", best(rounds, [&] { key(U'm'); key(0x7F); }));
			key(0x7F);
			row("to idle, a letter and back", best(rounds, [&] { to_idle("a"); to_idle("\x7f"); }));
			// Gathered for `na`, so `n` is past it.
			to_idle("\x15");
			to_idle(commands ? std::string{"na"} : "cat " + where + "/na");
			while (!loop.editor().pager.showing())
				benchmark_sink += loop.turn(5).events;
			std::vector<double> costs;
			for (int i = 0; i < 5; ++i) {
				const auto started = steady_clock::now();
				key(0x7F);
				costs.push_back(static_cast<double>(
					duration_cast<nanoseconds>(steady_clock::now() - started).count()));
				if (loop.editor().pager.stale)
					std::printf("  IT WAITED FOR THE PAUSE\n");
				// Gathered for `na` again.
				to_idle("\x15");
				to_idle(commands ? std::string{"na"} : "cat " + where + "/na");
				while (!loop.editor().pager.showing())
					benchmark_sink += loop.turn(5).events;
			}
			std::sort(costs.begin(), costs.end());
			std::printf("  %-14s %-34s %9.2f us\n", what.c_str(), "step, Backspace past the gathering",
			            costs.front() / 1000.0);
			// And what the pause asks: the whole query.
			ui::completion_result answer;
			const std::string text = commands ? std::string{"n"} : "cat " + where + "/n";
			ui::completion_query query{text, text.size()};
			query.popup = query.automatic = query.follows = true;
			std::printf("  %-14s %-34s %9.2f us\n", what.c_str(), "a fresh query",
			            best(rounds, [&] {
				            completer.complete(query, answer);
				            benchmark_sink += answer.candidates.size();
			            }) / 1000.0);
		}
		if (DIR* dir = ::opendir(where.c_str()); dir != nullptr) {
			while (const dirent* one = ::readdir(dir))
				(void)::unlinkat(::dirfd(dir), one->d_name, 0);
			::closedir(dir);
		}
		::rmdir(where.c_str());
	}
}

int main(int argc, char** argv) {
	// `lesh_bench reload [dir]` times a config reload (#277).
	if (argc > 1 && std::string_view{argv[1]} == "reload") {
		bench_reload(argc > 2 ? std::string{argv[2]} : std::string{lua::locations::from_environment().config.view()});
		return 0;
	}
	// `lesh_bench prompt` runs the prompt section alone; `prompt jit` with the
	// JIT switched on for the Lua it runs (ADR-0006 ships it off).
	if (argc > 1 && std::string_view{argv[1]} == "prompt") {
		bench_prompt(argc > 2 && std::string_view{argv[2]} == "jit");
		return 0;
	}
	// `lesh_bench lua` runs the Lua async and JIT rows alone (#261).
	if (argc > 1 && std::string_view{argv[1]} == "lua") {
		bench_lua();
		return 0;
	}
	// `lesh_bench repaint` runs the repaint section alone (#293).
	if (argc > 1 && std::string_view{argv[1]} == "repaint") {
		bench_repaint();
		return 0;
	}
	// `lesh_bench typeahead [bytes]` runs the terminal read path alone (#264).
	if (argc > 1 && std::string_view{argv[1]} == "typeahead") {
		bench_typeahead(argc > 2 && std::string_view{argv[2]} == "bytes");
		return 0;
	}
	// `lesh_bench blit` runs the blitter rows alone (#395).
	if (argc > 1 && std::string_view{argv[1]} == "blit") {
		bench_blit();
		return 0;
	}
	// `lesh_bench menu` runs the menu-key rows alone (#381).
	if (argc > 1 && std::string_view{argv[1]} == "menu") {
		bench_menu(argc > 2 ? std::string_view{argv[2]} : std::string_view{});
		return 0;
	}
	// `lesh_bench picker [open|move|key|up|hup]` runs the Ctrl-R and first-Up rows
	// alone (#381 step 4), one row for a process-wide instruction count.
	if (argc > 1 && std::string_view{argv[1]} == "picker") {
		bench_picker(argc > 2 ? std::string_view{argv[2]} : std::string_view{});
		return 0;
	}
	// `lesh_bench completion` runs the completion rows alone (#371).
	if (argc > 1 && std::string_view{argv[1]} == "completion") {
		bench_complete();
		return 0;
	}
	// `lesh_bench popup` runs a key in the open automatic popup alone (#457).
	if (argc > 1 && std::string_view{argv[1]} == "popup") {
		bench_popup();
		return 0;
	}
	// `lesh_bench editor` runs the editor's own rows alone (#350 stage 6b).
	if (argc > 1 && std::string_view{argv[1]} == "editor") {
		bench_editor();
		return 0;
	}
	constexpr size_t kIterations = 20000;

	std::printf("lesh compass - allocation counts are the signal, timings are indicative\n");
#ifdef LESH_ENABLE_ASSERTS
	std::printf("counters: ON (Debug or RelWithDebInfo)\n");
#else
	std::printf("counters: OFF (Release) - allocation columns will read zero\n");
#endif

	report_header("front end: lex + parse");
	for (const auto& c : kCases) {
		tl::buffer_pool pool{BUFFER_POOL_SIZE};
		tl::metrics::allocations().reset();
		{
			const syntax::tree t = syntax::parse(pool, c.source);
			(void)t.node_count();
		}
		const auto counts = tl::metrics::allocations();

		const double ns = time_ns(kIterations, [&] {
			tl::buffer_pool inner{BUFFER_POOL_SIZE};
			const syntax::tree t = syntax::parse(inner, c.source);
			(void)t.node_count();
		});

		std::printf("%-22s %10zu %10zu %10zu %12.0f\n", c.name,
		            counts.pool_allocations, counts.heap_allocations,
		            counts.bytes_from_pool + counts.bytes_from_heap, ns);
	}

	report_header("expansion (per word, no execution)");
	{
		runtime::shell_state state;
		std::ignore = state.set("HOME", "/home/tester");
		for (const auto& c : kCases) {
			tl::buffer_pool pool{BUFFER_POOL_SIZE};
			const syntax::tree t = syntax::parse(pool, c.source);
			if (t[t.root()].children_count == 0)
				continue;

			tl::metrics::allocations().reset();
			{
				runtime::expander ex{pool, state};
				tl::arena_array<std::string_view> fields{pool, 8};
				const syntax::node_index cmd = t.child_of(t[t.root()], 0);
				if (t[cmd].kind == syntax::node_kind::simple_command)
					for (uint32_t i = 0; i < t[cmd].children_count; ++i)
						ex.expand_word(t, t.child_of(t[cmd], i), fields);
			}
			const auto counts = tl::metrics::allocations();

			const double ns = time_ns(kIterations, [&] {
				tl::buffer_pool inner{BUFFER_POOL_SIZE};
				const syntax::tree u = syntax::parse(inner, c.source);
				runtime::expander ex{inner, state};
				tl::arena_array<std::string_view> fields{inner, 8};
				const syntax::node_index cmd = u.child_of(u[u.root()], 0);
				if (u[cmd].kind == syntax::node_kind::simple_command)
					for (uint32_t i = 0; i < u[cmd].children_count; ++i)
						ex.expand_word(u, u.child_of(u[cmd], i), fields);
			});

			std::printf("%-22s %10zu %10zu %10zu %12.0f\n", c.name,
			            counts.pool_allocations, counts.heap_allocations,
			            counts.bytes_from_pool + counts.bytes_from_heap, ns);
		}
	}

	// Arrays and brace expansion (#283), apart from the rows above so those stay
	// the scalar gate. The expander gets the state as its arithmetic variables,
	// because a subscript is arithmetic.
	report_header("expansion: arrays and braces (per word, no execution)");
	{
		runtime::shell_state state;
		const std::string_view elements[] = {"one", "two", "three", "four", "five"};
		std::ignore = state.set_array("f", elements);
		std::ignore = state.set("i", "2");
		const Case array_cases[] = {
			{"element $f[i]",      "echo $f[i]"},
			{"all \"$f[@]\"",      "echo \"$f[@]\""},
			{"range {1..100}",     "echo {1..100}"},
		};
		for (const auto& c : array_cases) {
			tl::buffer_pool pool{BUFFER_POOL_SIZE};
			const syntax::tree t = syntax::parse(pool, c.source);
			tl::metrics::allocations().reset();
			{
				runtime::expander ex{pool, state, nullptr, true, &state, &state};
				tl::arena_array<std::string_view> fields{pool, 8};
				const syntax::node_index cmd = t.child_of(t[t.root()], 0);
				for (uint32_t k = 0; k < t[cmd].children_count; ++k)
					ex.expand_word(t, t.child_of(t[cmd], k), fields);
			}
			const auto counts = tl::metrics::allocations();
			const double ns = time_ns(kIterations, [&] {
				tl::buffer_pool inner{BUFFER_POOL_SIZE};
				const syntax::tree u = syntax::parse(inner, c.source);
				runtime::expander ex{inner, state, nullptr, true, &state, &state};
				tl::arena_array<std::string_view> fields{inner, 8};
				const syntax::node_index cmd = u.child_of(u[u.root()], 0);
				for (uint32_t k = 0; k < u[cmd].children_count; ++k)
					ex.expand_word(u, u.child_of(u[cmd], k), fields);
			});
			std::printf("%-22s %10zu %10zu %10zu %12.0f\n", c.name,
			            counts.pool_allocations, counts.heap_allocations,
			            counts.bytes_from_pool + counts.bytes_from_heap, ns);
		}
	}

	// Keystroke latency. The line editor re-lexes on every keystroke for
	// highlighting, so this is the number that decides whether that is viable. It
	// becomes a gate in Phase 4; until then it is a reading.
	std::printf("\nkeystroke latency (lex every prefix of a line)\n");
	{
		const std::string line = "git commit -m \"a message with $VAR and $(cmd)\" --amend";
		const double ns = time_ns(2000, [&] {
			for (size_t n = 1; n <= line.size(); ++n) {
				syntax::lexer lx{std::string_view(line).substr(0, n)};
				while (lx.next().kind != syntax::token_kind::end) {}
			}
		});
		std::printf("  %zu-char line, all %zu prefixes: %.0f ns (%.1f ns per prefix)\n",
		            line.size(), line.size(), ns, ns / static_cast<double>(line.size()));
	}

	// Grapheme scanning. #108's latency clause: boundary walking and cluster
	// width are O(cluster) with two dependent trie loads per codepoint, and the
	// unit of work that matters is one line of a prompt, not one codepoint. A
	// redraw walks the whole line, so that is what is measured.
	std::printf("\ngrapheme scan (one line: boundaries + cluster width)\n");
	std::printf("  %-26s %6s %9s %10s %9s\n",
	            "line", "bytes", "clusters", "ns/scan", "ns/byte");
	{
		struct Line { const char* name; std::string text; };
		std::string cjk, emoji, marks;
		// U+6F22, then U+1F469 U+200D U+1F466, then e with three combining marks.
		for (int i = 0; i < 40; ++i) cjk += "\xe6\xbc\xa2";
		for (int i = 0; i < 10; ++i) emoji += "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa6";
		for (int i = 0; i < 20; ++i) marks += "e\xcc\x81\xcc\x88\xcc\xb1";

		const std::vector<Line> lines = {
			{"ascii, 80 columns",       std::string(80, 'x')},
			{"a real command line",     "git commit -m \"a message with $VAR\" --amend"},
			{"CJK, 40 clusters",        cjk},
			{"ZWJ emoji, 10 clusters",  emoji},
			{"combining marks, 20",     marks},
		};

		for (const Line& l : lines) {
			size_t clusters = 0;
			for (size_t i = 0; i < l.text.size(); ++clusters)
				i = grapheme::next_boundary(l.text, i);

			const double ns = time_ns(20000, [&] {
				int columns = 0;
				for (size_t i = 0; i < l.text.size();) {
					const size_t next = grapheme::next_boundary(l.text, i);
					columns += grapheme::cluster_width(
						std::string_view(l.text).substr(i, next - i));
					i = next;
				}
				benchmark_sink += columns;
			});

			std::printf("  %-26s %6zu %9zu %10.0f %9.2f\n", l.name, l.text.size(),
			            clusters, ns, ns / static_cast<double>(l.text.size()));
		}
	}

	// Fiber switch cost. THE NUMBER THAT DECIDES WHETHER THE WHOLE COOPERATIVE
	// DESIGN IS AFFORDABLE (#198, part of #82): the host loop slices reactors
	// twice per turn, so a switch has to be cheap next to the work between
	// switches - a keystroke's re-lex is hundreds of nanoseconds, so a switch in
	// the single-digit nanoseconds is free and a switch in the microseconds is a
	// redesign.
	//
	// One "round trip" is `scheduler::run_one_slice` on a fiber whose body does
	// nothing but `yield`: host -> fiber -> host, two context switches plus our
	// own bookkeeping. So this is an upper bound on minicoro's bare
	// `mco_resume`/`mco_yield` pair, not a measurement of it in isolation.
	//
	// Measured on the dev machine when this landed (#198), release, arm64:
	//
	//   13.1-13.4 ns   this figure - one `run_one_slice` round trip
	//    6.0- 6.5 ns   minicoro's bare `mco_resume`/`mco_yield` pair, same
	//                  machine, same day, `-O3 -DNDEBUG`, thread_local current-co
	//    5.9- 6.3 ns   the same pair with `-DMCO_NO_MULTITHREAD`
	//
	// So: the research note's 5.4 ns reproduces (6.0-6.5 for the same thing
	// today), the `thread_local` current-coroutine pointer we deliberately keep
	// costs a few tenths of a nanosecond rather than the ~12 ns the note's
	// 5.4-vs-17.3 bracket might suggest - that bracket was MCO_DEBUG's asserts,
	// not the TLS load - and the remaining ~7 ns is OUR bookkeeping per slice:
	// the state transitions, the slice counter, the status read and the
	// error check. Against a keystroke's re-lex, which is hundreds of
	// nanoseconds, both halves are free.
	//
	// In Debug this figure is meaningless: ASan instruments every frame and the
	// watchdog reads the clock twice per slice.
	std::printf("\nfiber switch cost (host -> fiber -> host, one slice each)\n");
	{
		fiber::scheduler sched;
		fiber::fiber& f = sched.spawn(&yield_forever, nullptr, "bench");
		const double ns = time_ns(2000000, [&] { sched.run_one_slice(f); });
		std::printf("  %-40s %12.1f ns\n", "yield/resume round trip", ns);
		std::printf("  %-40s %12zu bytes (guard %zu)\n", "stack per fiber",
		            f.stack().stack_size, f.stack().guard_size);
#ifdef LESH_ENABLE_ASSERTS
		std::printf("  (Debug/RelWithDebInfo: instrumented and watchdogged - "
		            "read the release number)\n");
#endif
	}

	// THE COOPERATIVE WALK'S PRICE (#206). The switch above is the cheapest part
	// of a yield; the yield the shell actually takes goes back to the HOST, which
	// polls the terminal before it comes back. So the three rows below are the
	// three layers of one yield, each measured on its own:
	//
	//   run_one_slice   host -> fiber -> host                     (the row above)
	//   tick            + the ready-list walk and `runnable`
	//   turn(0)         + the readiness check, the drains, the render check
	//
	// and the fourth group is what they add up to on the reactor that takes the
	// longest walk in the shell: the autosuggester, on a history whose entries the
	// typed prefix never extends.
	//
	// WHERE #206 FOUND THE COST, and it was none of the three: `turn(0)` was
	// 6706 ns of which ~6500 was one `poll(2)` that found nothing, which XNU
	// charges 8 us for and `select` charges 0.2 (see `ready_now` in loop.cpp).
	// The walk was then still 25x its own no-yield time on arithmetic alone - an
	// entry is 4 ns and a yield is 155 - so the walk strides its cancellation
	// poll (see `history_search::poll_every`). This machine, release:
	//
	//                                        before      after
	//   turn(0), nothing to do              6706.6 ns   223.2 ns
	//   walk, poll per entry, no yield        31.2 us    22.2 us
	//   walk, through the loop             19885.1 us    26.9 us
	//   ...as a multiple of no-yield            984x      1.21x
	//   yields per walk                          5000        20
	//   gap between polls, p95                15.58 us   2.92 us
	std::printf("\ncooperative yield, layer by layer (#206)\n");
	{
		fiber::scheduler sched;
		std::ignore = sched.spawn(&yield_forever, nullptr, "bench");
		const double tick_ns = time_ns(1000000, [&] { benchmark_sink += sched.tick() ? 1 : 0; });
		std::printf("  %-40s %12.1f ns\n", "tick() with one yielding fiber", tick_ns);

		driven_loop host;
		leshper::registry reg;
		ui::event_loop loop{host.fds(), host.options};
		loop.attach_registry(reg);
		loop.enter_read();
		const double idle_ns = time_ns(200000, [&] { benchmark_sink += loop.turn(0).events; });
		std::printf("  %-40s %12.1f ns\n", "turn(0), nothing to do", idle_ns);
	}

	std::printf("\nautosuggester walk (%d entries, prefix nothing extends)\n", 5000);
	{
		constexpr std::size_t kEntries = 5000;
		const ui::vector_history_source source = novel_history(kEntries);
		double baseline_ns = 0.0;

		// THE FLOOR: the same walk with nothing under it. `history_search::run`
		// with no cancel poll at all is the work itself, and nothing the shell
		// does can be cheaper than this.
		ui::history_search::options search;
		search.search = ui::history_search::mode::prefix;
		search.max_matches = 0;
		search.max_ranges = 0;
		const double bare_ns = time_ns(200, [&] {
			ui::history_search searcher{search};
			const auto walked = searcher.run("zqx", source, {}, {});
			benchmark_sink += static_cast<int>(walked.entries_examined);
		});
		std::printf("  %-40s %12.1f us (%.1f ns/entry)\n", "no poll, searcher alone",
		            bare_ns / 1000.0, bare_ns / static_cast<double>(kEntries));

		// AND THE BASELINE THE 1.5x IS 1.5x OF: the same reactor, the same token
		// and the same poll per entry, on the HOST'S OWN STACK - which is what
		// `loop_harness` is, and it is the shipped path a reactor takes when
		// nothing gave it a fiber (`lesh_request::cooperate` is null, so the poll
		// reads the flag and returns). The difference between this row and the
		// next is exactly what YIELDING costs.
		{
			leshper::registry reg;
			ui::owned_autosuggester sugg{&source};
			std::ignore = ui::register_autosuggester(reg, sugg.get());
			leshper::loop_harness harness{reg};
			leshper::state typed;
			typed.buffer.replace(typed.buffer.begin_position(), typed.buffer.begin_position(),
			                     "zqx");
			typed.cursor = typed.buffer.end_position();
			typed.gen.bump();
			const double polled_ns = time_ns(200, [&] {
				benchmark_sink +=
					static_cast<int>(harness.react(typed, LESH_EVENT_BUFFER_CHANGED).size());
			});
			std::printf("  %-40s %12.1f us (%.1f ns/entry)\n", "poll per entry, no yield",
			            polled_ns / 1000.0, polled_ns / static_cast<double>(kEntries));
			baseline_ns = polled_ns;
		}

		// AND THROUGH THE HOST, which is the shell's real number: every keystroke
		// is one full walk, and every cancellation poll on the way is a yield.
		driven_loop host;
		leshper::registry reg;
		ui::owned_autosuggester sugg{&source};
		ui::event_loop loop{host.fds(), host.options};
		loop.attach_registry(reg);
		std::ignore = ui::register_autosuggester(reg, sugg.get());
		loop.enter_read();

		// AND THE GAP BETWEEN TERMINAL POLLS, which is the keystroke latency this
		// ticket is about. A key that arrives just after one poll waits for the next
		// one, so the interval between consecutive turns IS the latency a walk in
		// flight adds - measured here rather than over a pty, where 60 us of kernel
		// and interpreter sit on top of a number whose budget is 100.
		constexpr std::size_t kKeystrokes = 40;
		std::vector<double> gaps;
		gaps.reserve(1u << 19);
		const auto started = steady_clock::now();
		for (std::size_t k = 0; k < kKeystrokes; ++k) {
			const std::size_t before = loop.reactor_computes("autosuggester");
			host.type("z");
			auto last = steady_clock::now();
			while (loop.reactor_computes("autosuggester") == before
			       || loop.scheduler().runnable(ui::group_mask(ui::fiber_group::emitters))) {
				benchmark_sink += loop.turn(0).events;
				const auto now = steady_clock::now();
				gaps.push_back(static_cast<double>(
					duration_cast<nanoseconds>(now - last).count()));
				last = now;
			}
		}
		const double per_walk_ns =
			static_cast<double>(duration_cast<nanoseconds>(steady_clock::now() - started).count())
			/ static_cast<double>(kKeystrokes);
		std::printf("  %-40s %12.1f us (%.1f ns/entry, %.2fx)\n", "through the loop, one walk",
		            per_walk_ns / 1000.0, per_walk_ns / static_cast<double>(kEntries),
		            per_walk_ns / baseline_ns);
		std::printf("  %-40s %12zu slices, %zu yields\n", "for that last walk",
		            loop.reactor_slices("autosuggester"), loop.reactor_yields("autosuggester"));
		std::sort(gaps.begin(), gaps.end());
		const auto at = [&gaps](double p) {
			return gaps.empty() ? 0.0 : gaps[static_cast<std::size_t>(
				static_cast<double>(gaps.size() - 1) * p)];
		};
		std::printf("  %-40s p50 %.2f us  p95 %.2f us  max %.2f us\n",
		            "keystroke wait (gap between polls)", at(0.5) / 1000.0,
		            at(0.95) / 1000.0, gaps.empty() ? 0.0 : gaps.back() / 1000.0);
	}

	// THE `$PATH` WALK'S CONTRIBUTION TO KEYSTROKE LATENCY (#212, ADR-0011
	// §Open). Four groups: one walk on its own, one walk over twenty
	// directories made seconds ago, how many walks a line takes, and the whole
	// thing through the real loop - where the number that matters is the GAP
	// BETWEEN TERMINAL POLLS, because that is what a keystroke waits.
	//
	// Measured on the dev machine when this landed (#212), release, arm64,
	// macOS, APFS, `$PATH` with 35 entries:
	//
	//   one stat+access, name asked before          0.34 us
	//   one stat+access, name never asked           1.5  us
	//   full walk, 35 entries, name asked before    18.0 us
	//   full walk, 35 entries, name never asked     35.4 us
	//   full walk, 20 fresh empty directories       31.5 us
	//   walks per keystroke, ordinary lines            1-4
	//   keystroke wait through the loop, max        86-109 us
	//
	// So the un-yielded slice is tens of microseconds against a 50 ms watchdog:
	// nearly three orders of magnitude of headroom, and a yield inside the walk
	// would buy ~35 us of latency at ~35 yields per walk - the stride rule
	// (`history_search::poll_every`) read backwards. #212 changed nothing on the
	// strength of these numbers.
	//
	// WHAT THESE NUMBERS DO NOT SAY, and it is the issue's own scenario: a
	// yield BETWEEN stats cannot help a single stat that blocks. The un-yielded
	// unit is one `::stat`, so a hung mount in `$PATH` freezes the loop for as
	// long as that one call takes no matter how often the walk polls. The fix
	// for that is not a yield; it is not stat'ing an unresponsive mount.
	std::printf("\n$PATH walk on the highlighting path (#212)\n");
	{
		const std::vector<std::string> entries = path_entries();
		std::printf("  process $PATH: %zu entries\n", entries.size());

		// One stat+access pair, which is what a `$PATH` entry costs, measured
		// against the one directory every machine this runs on has.
		{
			struct stat info;
			const int N = 20000;
			const auto once = [&](const char* p) {
				if (::stat(p, &info) == 0 && S_ISREG(info.st_mode))
					benchmark_sink += ::access(p, X_OK) == 0 ? 1 : 0;
			};
			once("/usr/bin/zzz-lesh-bench-absent");
			const double warm = time_ns(N, [&] { once("/usr/bin/zzz-lesh-bench-absent"); });
			char name[128];
			int k = 0;
			const double fresh = time_ns(N, [&] {
				std::snprintf(name, sizeof(name), "/usr/bin/zzz-lesh-bench-%d", k++);
				once(name);
			});
			std::printf("  %-44s %10.2f us\n", "one stat+access, name asked before",
			            warm / 1000.0);
			std::printf("  %-44s %10.2f us\n", "one stat+access, name never asked",
			            fresh / 1000.0);
		}

		// And the walk itself, through the real resolution - tables, then
		// filesystem - so the "answered by a table" row is the same call.
		const auto walk = [](const ui::shell_knowledge& knowledge, const char* label,
		                     bool unique, const char* fixed) {
			char name[64];
			int k = 0;
			const double ns = time_ns(unique ? 2000 : 20000, [&] {
				if (unique)
					std::snprintf(name, sizeof(name), "zqx%dnope", k++);
				benchmark_sink += static_cast<int>(
					ui::classify_command_name(knowledge, unique ? name : fixed));
			});
			std::printf("  %-44s %10.2f us\n", label, ns / 1000.0);
		};

		{
			const char* const value = std::getenv("PATH");
			const path_knowledge real{value == nullptr ? "" : value};
			walk(real, "answered by a table (an alias), no walk", false, "ll");
			walk(real, "walk that hits mid-$PATH (`ls`)", false, "ls");
			walk(real, "full walk, misses, name asked before", false, "zzz-lesh-bench-absent");
			walk(real, "full walk, misses, name never asked", true, nullptr);
		}
		{
			const synthetic_path made{20};
			const path_knowledge fresh{made.value};
			walk(fresh, "full walk, 20 directories made just now", true, nullptr);
		}

		// HOW MANY WALKS ONE KEYSTROKE TAKES. The token's memo makes a repeated
		// name free within one highlight, so this counts DISTINCT unknown
		// command names on the line - which for ordinary shell lines is the
		// number of stages in the pipeline.
		std::printf("  walks per keystroke, by line:\n");
		{
			const char* const value = std::getenv("PATH");
			const path_knowledge knowledge{value == nullptr ? "" : value};
			ui::editor_host host{&knowledge};
			leshper::registry reg;
			ui::owned_highlighter hl;
			std::ignore = ui::register_reactors(reg, hl.get());
			reg.host = &host;
			leshper::loop_harness harness{reg};
			for (const Case& c : kCases) {
				leshper::state typed;
				typed.buffer.replace(typed.buffer.begin_position(),
				                     typed.buffer.begin_position(), c.source);
				typed.cursor = typed.buffer.end_position();
				typed.gen.bump();
				const std::size_t before = knowledge.walks;
				std::ignore = harness.react(typed, LESH_EVENT_BUFFER_CHANGED).size();
				std::printf("    %-40s %6zu\n", c.name, knowledge.walks - before);
			}
		}

		// AND THROUGH THE HOST, which is the shell's real number. Each keystroke
		// extends a name nothing on `$PATH` has, so every one of them is a full
		// walk on a name the machine has never been asked about - the worst case
		// a person can type without trying to.
		{
			const char* const value = std::getenv("PATH");
			const path_knowledge knowledge{value == nullptr ? "" : value};
			ui::editor_host host{&knowledge};
			driven_loop driver;
			leshper::registry reg;
			ui::owned_highlighter hl;
			idle_shell shell;
			ui::event_loop loop{driver.fds(), driver.options};
			loop.attach_registry(reg);
			std::ignore = ui::register_reactors(reg, hl.get());
			loop.attach_shell(shell, &host);
			loop.enter_read();

			constexpr std::size_t kKeystrokes = 30;
			std::vector<double> gaps;
			gaps.reserve(1u << 12);
			for (std::size_t k = 0; k < kKeystrokes; ++k) {
				const std::size_t before = loop.reactor_computes("highlighter");
				driver.type("q");
				auto last = steady_clock::now();
				while (loop.reactor_computes("highlighter") == before
				       || loop.scheduler().runnable(ui::group_mask(ui::fiber_group::emitters))) {
					benchmark_sink += loop.turn(0).events;
					const auto now = steady_clock::now();
					gaps.push_back(static_cast<double>(
						duration_cast<nanoseconds>(now - last).count()));
					last = now;
				}
			}
			std::sort(gaps.begin(), gaps.end());
			const auto at = [&gaps](double p) {
				return gaps.empty() ? 0.0 : gaps[static_cast<std::size_t>(
					static_cast<double>(gaps.size() - 1) * p)];
			};
			std::printf("  %-44s p50 %.2f us  p95 %.2f us  max %.2f us\n",
			            "keystroke wait (gap between polls)", at(0.5) / 1000.0,
			            at(0.95) / 1000.0, gaps.empty() ? 0.0 : gaps.back() / 1000.0);
			std::printf("  %-44s %6zu slices, %zu yields, %zu walks\n",
			            "for those keystrokes", loop.reactor_slices("highlighter"),
			            loop.reactor_yields("highlighter"), knowledge.walks);
		}
	}

	// ONE KEYSTROKE THROUGH THE HOST WITH THE SHIPPED REACTOR SET (#270). The
	// highlighter, which parses the line (#455), and the autosuggester, each on its own fiber, the
	// way a session registers them - so what a built-in reactor adds to every
	// keystroke is in this number and not beside it. The knowledge answers every
	// name from a table, so no `$PATH` walk is in it either: what is left is the
	// editor, the computes, their applies and one repaint.
	//
	// A keystroke is timed from the byte being written to the loop being idle
	// again - every lane parked, the batch applied, the frame painted. Lines of
	// thirty-two characters, cleared with Ctrl-U between, so the line never grows
	// past what a person types.
	// And again with `lesh.complete.auto` on (#453): what an armed popup adds to a
	// key. The pause itself is not in it, a run of keys never reaches one.
	for (const bool automatic : {false, true}) {
		struct table_knowledge final : public ui::shell_knowledge {
			[[nodiscard]] ui::command_kind classify(std::string_view) const override {
				return ui::command_kind::builtin;
			}
			[[nodiscard]] bool path(std::string_view&) const override { return false; }
		};
		const table_knowledge knowledge;
		ui::editor_host host{&knowledge};
		driven_loop driver;
		leshper::registry reg;
		reg.completion.auto_open = automatic;
		ui::line_context lines;
		ui::owned_highlighter hl{&lines};
		const ui::vector_history_source history = novel_history(500);
		ui::owned_autosuggester sugg{&history};
		idle_shell shell;
		ui::event_loop loop{driver.fds(), driver.options};
		loop.attach_registry(reg);
		std::ignore = ui::register_reactors(reg, hl.get());
		std::ignore = ui::register_autosuggester(reg, sugg.get());
		loop.attach_shell(shell, &host);
		loop.enter_read();

		const auto settle = [&] {
			do {
				benchmark_sink += loop.turn(0).events;
			} while (loop.scheduler().runnable());
		};
		constexpr std::string_view kLine = "echo one two | grep -n three >o";
		constexpr std::size_t kRounds = 60;
		std::vector<double> costs;
		costs.reserve(kRounds * (kLine.size() + 1));
		for (std::size_t round = 0; round < kRounds; ++round) {
			for (std::size_t i = 0; i <= kLine.size(); ++i) {
				const std::string_view key = i < kLine.size() ? kLine.substr(i, 1) : "\x15";
				const auto started = steady_clock::now();
				driver.type(key);
				settle();
				costs.push_back(static_cast<double>(
					duration_cast<nanoseconds>(steady_clock::now() - started).count()));
			}
		}
		std::sort(costs.begin(), costs.end());
		const auto at = [&costs](double p) {
			return costs[static_cast<std::size_t>(static_cast<double>(costs.size() - 1) * p)];
		};
		if (!automatic)
			std::printf("\nkeystroke through the host, shipped reactor set (#270)\n");
		std::printf("  %-44s p50 %.2f us  p95 %.2f us  (%zu keys)\n",
		            automatic ? "type to idle, automatic popup" : "type to idle",
		            at(0.5) / 1000.0, at(0.95) / 1000.0, costs.size());
	}

	bench_repaint();

	// Command-boundary cost. THE OTHER HALF OF THE COOPERATIVE DESIGN'S PRICE
	// (#199, step 1a of #145): the runtime calls
	// `cooperation::on_command_boundary()` once per command at the same place it
	// polls for pending traps, so the cheapest command there is - a loop body of
	// one arithmetic assignment - carries one indirect call to an empty function
	// per iteration. A tight `while` loop is the worst case the shell has: the
	// boundary work is a fixed cost per command, so the shorter the command the
	// larger its share.
	//
	// Measured through `run_input`, not through `run`, because `run_input` is what
	// the script path and the interactive path both call, and it is where the
	// per-command read/execute alternation lives.
	//
	// Three passes over 100000 iterations rather than many passes over few: the
	// number wanted is nanoseconds per ITERATION, and a loop this long buries the
	// parse and the pool setup around it.
	// TWO SPELLINGS OF THE SAME LOOP, and they should now agree to within a few
	// percent. `[ $i -lt 100000 ]` is the shape #199 named, and it used to be ~19x
	// the cost of `test $i -lt 100000` on this machine - 17400ns an iteration
	// against 912 - almost all of it SYSTEM time: `[` holds a pattern character,
	// so every iteration attempted pathname expansion on a word that could only
	// ever match itself and paid an opendir/readdir/closedir for it. #204 taught
	// the glob gate POSIX 2.13.1's rule (an unterminated `[` is an ordinary
	// character) and the row fell to 939-952ns.
	//
	// Both are kept, because a DIVERGENCE between them is now the signal: the two
	// loops differ only in how the condition is spelled, so a gap reappearing here
	// means a word that names itself has started costing syscalls again.
	std::printf("\ncommand-boundary cost (while loop through run_input)\n");
	{
		constexpr size_t kLoopIterations = 100000;
		const struct { const char* name; const char* source; } loops[] = {
			{"[ ... ] condition", "i=0; while [ $i -lt 100000 ]; do i=$((i+1)); done"},
			{"test ... condition", "i=0; while test $i -lt 100000; do i=$((i+1)); done"},
		};
		for (const auto& loop : loops) {
			tl::buffer_pool pool{BUFFER_POOL_SIZE};
			runtime::shell_state state;
			runtime::tree_walking_executor exec{pool, state};
			const double ns =
				time_ns(3, [&] { benchmark_sink += exec.run_input(loop.source, false); });
			std::printf("  %-40s %12.0f ns (%.0f ns per iteration)\n", loop.name, ns,
			            ns / static_cast<double>(kLoopIterations));
		}
	}

	// A KEYSTROKE'S DISPATCH, NAMED AND LUA-BOUND (#259). `step` for one key on
	// a warm state, the cursor put back by assignment: Ctrl-B is the default
	// table's `backward_char`, Ctrl-G a Lua function given the buffer view that
	// reads its length. The difference is what a Lua binding costs per press -
	// the trampoline, a pooled coroutine's resume and the timing wrapper.
	// Measured 2026-12-17, Apple Silicon, release: named 131 ns on main before
	// #259 and 131-135 ns after; Lua-bound 180-185 ns.
	std::printf("\nkeystroke dispatch (step, warm)\n");
	{
		tl::buffer_pool pool{BUFFER_POOL_SIZE};
		runtime::shell_state state;
		runtime::tree_walking_executor exec{pool, state};
		char scratch[] = "/tmp/lesh-bench-XXXXXX";
		const std::string dir = ::mkdtemp(scratch) != nullptr ? scratch : "/tmp";
		lua::runtime lua{state, exec, lua::locations{dir + "/config", dir + "/cache"}};
		leshper::state s;
		lua.attach_editor(&leshper::context_of(s).actions(), nullptr);
		(void)lua.run_string("lesh.keymap.set('emacs', 'ctrl+g', function(buf) local n = buf:len() end)",
		                     "bench");
		leshper::apply_edit(s, leshper::position{}, leshper::position{}, "echo hello world");
		constexpr size_t kPresses = 200000;
		const struct { const char* name; char32_t key; } keys[] = {
			{"named action (Ctrl-B)", 0x02},
			{"Lua-bound function (Ctrl-G)", 0x07},
		};
		for (const auto& k : keys) {
			double best = 1e18;
			for (int round = 0; round < 7; ++round)
				best = std::min(best, time_ns(kPresses, [&] {
					s.cursor = s.buffer.end_position();
					(void)leshper::step(s, leshper::key_event::of(k.key));
				}));
			std::printf("  %-40s %12.1f ns\n", k.name, best);
		}
		::rmdir(dir.c_str());
	}

	bench_prompt(false);
	std::printf("\n");
	return 0;
}
