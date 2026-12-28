#pragma once

// The extension runtime (#258, ADR-0012): ONE `lua_State` per interactive
// process, created on first use.
//
// LAZY, AND THAT IS THE COST MODEL. Constructing this object allocates nothing
// and touches no file. `run_init` stats init.lua and returns if there is none,
// so a shell without one pays one `stat` and never creates a state. When a
// state is created it gets lesh's standard libraries (`lua/stdlib.h`, #362),
// the JIT switched off (ADR-0006), `require` pointed at the config directory
// through the bytecode cache, and a `lesh` global whose submodules are built on
// first touch.
//
// EVERY ENTRY IS A PROTECTED CALL. An error - a syntax error, a runtime error,
// an error raised by a binding - prints ONE line, `lesh: <file>:<line>: <msg>`,
// to stderr and returns; it never ends the shell. A chunk loaded from the
// cache keeps its line info, so a cached start reports the same line.
//
// ON THE HOST STACK. init.lua runs where the rc runs, from `session::run`
// before the loop starts, and `lesh.cmd` re-enters the session's executor
// from there - so nothing here parks a fiber, and ADR-0011's
// one-lua_thread-per-fiber rule has nothing to apply to yet.
//
// ADR-0007: the destructor is `lua_close`, which frees every Lua object.
//
// STRINGS FROM LUA (#350 stage 6c-2). `lua_tolstring` answers a view that is
// good while the value stays on the stack (a string on the stack is never
// collected). So every binding reads a Lua string as a `std::string_view` (or
// the `const char*` and length) and uses it in place - for a lookup, a write
// into the shell, a comparison - before it pops or calls back into Lua. It is
// COPIED, into a `tl::small_string` (or `tl::vector` of them), only where the
// value must outlive its stack slot: a record's name or file kept in a
// registry, a `lesh.run` spec handed to a child, a journal's undo step. A C
// string a C ABI verb needs is `tl::nul_terminated`, on the stack. Nothing in
// src/lua keeps a view of a Lua string past the call that read it.

#include "lua/cache.h"
#include "lua/locations.h"
#include "leshtl/small_string.h"

#include <cstdint>
#include "leshtl/heap.h"
#include <string_view>

struct lua_State;
typedef struct lesh_registry lesh_registry;

namespace lesh::runtime {
class shell_state;
class tree_walking_executor;
} // namespace lesh::runtime

namespace lesh::lua {

class binding_host;
class callbacks;
class key_bindings;
class timers;
class jobs;
class reactors;
class lazy;
struct prompt_abi;
struct check_counts;
struct complete_abi;
struct terminal_settings;
class completion_providers;

// THE JIT ENGINE (#261, ADR-0013). Off: ADR-0006's global off, every function
// interpreted. On: a config load is interpreted (`loaded`), and what it leaves
// behind - hooks, builtins, reactors, providers, prompt modules, keys, timers
// and all they call - is compiled where it is hot (`load_over`). Read when a
// state is made; a switch for the benchmark and the tests.
void set_jit_engine(bool on) noexcept;
[[nodiscard]] bool jit_engine() noexcept;

class runtime {
public:
	runtime(lesh::runtime::shell_state& state, lesh::runtime::tree_walking_executor& executor,
	        locations where) noexcept;
	~runtime();

	runtime(const runtime&) = delete;
	runtime& operator=(const runtime&) = delete;

	// Runs `<config>/init.lua` if it exists, through the cache. True when it ran
	// (successfully or not), false when there was none - the caller's cue that
	// nothing changed.
	bool run_init();

	// Runs a file through the cache, under `chunkname`. False on any error,
	// which has been reported and is kept in `last_error`.
	bool run_file(const tl::small_string& path, std::string_view chunkname);

	// RELOAD (#277, reload.h): runs `<config>/init.lua` again in this state,
	// journalling every write, and commits only when the file runs to its end.
	// 0 reloaded, 1 reloaded and the file warned, 2 not reloaded - the file
	// raised (every table is as it was), there is none, or a config is loading
	// now - with `error` saying why (`init.lua:12: ...` for a raise). `report`
	// prints that error as the startup load would; `lesh.reload` returns it
	// instead.
	int reload(tl::small_string& error, bool report);
	// `require`'s searcher, phase 2 (#361): `cache::load_module` from the config
	// directory. -1 when no file matched, with the paths tried kept in
	// `module_search`; else its status, with the chunk or the message pushed.
	int find_module(lua_State* L, std::string_view name) noexcept;
	[[nodiscard]] const tl::small_string& module_search() const noexcept { return _module_search; }

	// `lesh.prompt.preset`'s file (#514), phase 2: the user's theme `name`, through
	// the bytecode cache. -1 with nothing pushed when there is none; else the load's
	// status, with the chunk or the message pushed. For a `shipped` name one `stat`
	// says whether the user has a file of his own; any other name is just loaded.
	int load_theme(lua_State* L, std::string_view name, bool shipped) noexcept;
	// The themes there are, `a, b, c`, the shipped ones first. In the buffer of
	// `module_search`, so good until the next `require`.
	const tl::small_string& theme_names() noexcept;

	// A CONFIG LOAD IS INTERPRETED (#261, #423): it runs once, and a trace of it
	// would be thrown away. `loaded` marks the chunk on top of `L`, and every
	// function in it, when a load is on; a chunk loaded by a callback is left to
	// the compiler, as the callback is. `load_over`, called when a load returns,
	// lifts the marks at the end of the outermost: from there on all of the
	// config's Lua runs in callbacks, and marking only the functions handed to
	// lesh would miss the helpers they call, where every trace would end.
	void loaded(lua_State* L);
	void load_over() noexcept;

	// WHAT A CONFIG LOAD LEAVES AS GARBAGE (#282): its tables, strings and the
	// chunk itself. LuaJIT collects only while Lua allocates, so in a shell
	// without Lua keys or hooks it would stay all session. `load_over` owes a
	// collection when the heap is large enough to be worth one, and the session
	// pays it as idle work, one slice a call. False when nothing was owed.
	bool collect_slice() noexcept;

	// `lesh.reload`'s phase 2 (#361): `reload` with the error kept here, so the
	// binding pushes it with nothing alive in its own frame.
	bool source_for_lua(std::string_view path) noexcept { return source_file(path, _source_error); }
	[[nodiscard]] const tl::small_string& source_error() const noexcept { return _source_error; }
	int reload_for_lua() { return reload(_reload_error, false); }
	[[nodiscard]] const tl::small_string& reload_error() const noexcept { return _reload_error; }

	// The config load that last ran to completion: 1 after init.lua at
	// startup, one more per successful reload, 0 before any.
	[[nodiscard]] std::uint32_t config_generation() const noexcept { return _generation; }

	// Runs source text, never cached. For tests and, later, for `lua -e`-shaped
	// entries.
	bool run_string(std::string_view code, std::string_view chunkname);

	// Whether a `lua_State` exists - the laziness, observable.
	[[nodiscard]] bool started() const noexcept { return _L != nullptr; }

	// The last error's text, without the `lesh: ` prefix; empty after a success.
	[[nodiscard]] const tl::small_string& last_error() const noexcept { return _last_error; }

	// Whether errors are written to stderr as well. On by default; the unit
	// tests turn it off and read `last_error`.
	void set_reporting(bool on) noexcept { _report = on; }

	// The line editor's registry, for `lesh.keymap`, `lesh.action` and the keys
	// bound to Lua (#259), and the host that runs a suspended binding's request.
	// Either may be null - no editor, or nothing to suspend to - and either may
	// be attached before or after the state exists. Both must outlive this
	// object or be detached first.
	void attach_editor(lesh_registry* registry, binding_host* host) noexcept;

	// The prompt verbs `lesh.prompt` calls (#260), from the host that links
	// them; null - every unit test that does not ask - means no prompt engine.
	// Attached before or after the state exists; must outlive this object.
	void attach_prompt(const prompt_abi* verbs) noexcept;

	// The completion registry's verbs `lesh.complete.provider` registers
	// through (#308), from the host that owns the registry; null means none.
	// Attached before or after the state exists; must outlive this object.
	void attach_completion(const complete_abi* verbs) noexcept;

	// The terminal integration's settings `lesh.terminal` writes (#405), the
	// host's; null - a script, `lesh --check`, a unit test - checks and
	// applies nothing. Attached before or after the state exists; must
	// outlive this object.
	void attach_terminal(terminal_settings* settings) noexcept;

	// The bindings: null until the state exists.
	[[nodiscard]] key_bindings* bindings() noexcept { return _bindings.get(); }
	// Hooks, builtins and prompt modules (#260): null until the state exists.
	[[nodiscard]] callbacks* shell_callbacks() noexcept { return _callbacks.get(); }
	// `lesh.timer` (#261): null until the state exists.
	[[nodiscard]] timers* shell_timers() noexcept { return _timers.get(); }
	// `lesh.job` (#261): null until the state exists.
	[[nodiscard]] jobs* shell_jobs() noexcept { return _jobs.get(); }
	// `lesh.lazy` (#277): null until the state exists.
	[[nodiscard]] lazy* lazy_modules() noexcept { return _lazy.get(); }

	// A DRY RUN (#277, check.h): with counts attached, the verbs count what a
	// config does and the ones that reach outside the process are stubbed.
	// Attached before or after the state exists; must outlive the runs.
	void set_check(check_counts* counts) noexcept;
	// The last of a check: a warning for each prompt module the config names and
	// nothing registered (#449).
	void check_prompt_modules() noexcept;

	// The state, created on first use (null if it cannot be).
	[[nodiscard]] lua_State* lua() { return state(); }

	[[nodiscard]] const locations& where() const noexcept { return _where; }
	[[nodiscard]] lesh::runtime::shell_state& shell() noexcept { return _state; }
	[[nodiscard]] lesh::runtime::tree_walking_executor& executor() noexcept { return _executor; }
	// `lesh.cmd`'s body (#316): `source` run by the shell, `$?` set to its
	// status, which is answered. Phase 2: every entry the shell makes back into
	// Lua is protected, so nothing raises out of it (#361).
	int run_command(std::string_view source) noexcept;
	// `lesh.source`'s body (#486): `path` run as `.` runs a file, with a `~` at
	// its start expanded and nothing else read into it. False with the reason in
	// `error`; a file that cannot be read is also reported.
	bool source_file(std::string_view path, tl::small_string& error) noexcept;

private:
	lua_State* state();
	bool call_loaded(int load_status, std::string_view chunkname);

	lesh::runtime::shell_state& _state;
	lesh::runtime::tree_walking_executor& _executor;
	locations _where;
	lua_State* _L = nullptr;
	int _mark_ref = 0;  // `loaded` and `load_over` as Lua functions
	int _lift_ref = 0;
	int _collect_ref = 0;       // `collect_slice`'s step as one
	int _collections = 0;       // cycles still owed
	lesh_registry* _registry = nullptr;
	binding_host* _host = nullptr;
	const prompt_abi* _prompt = nullptr;
	const complete_abi* _complete = nullptr;
	terminal_settings* _terminal = nullptr;
	tl::unique<key_bindings> _bindings;
	tl::unique<callbacks> _callbacks;
	tl::unique<timers> _timers;
	tl::unique<jobs> _jobs;
	tl::unique<reactors> _reactors;
	tl::unique<lazy> _lazy;
	tl::unique<completion_providers> _providers;
	check_counts* _check = nullptr;
	std::uint32_t _generation = 0;
	tl::small_string _last_error;
	tl::small_string _reload_error;
	tl::small_string _source_error;
	tl::small_string _module_search;
	cache::module_buffers _module;  // `find_module`'s, after startup
	bool _report = true;
};

} // namespace lesh::lua
