#include "lua/runtime.h"
#include "lua/protected.h"
#include "leshtl/small_string.h"

#include "lua/bindings.h"
#include "lua/callbacks.h"
#include "lua/key_bindings.h"
#include "lua/timers.h"
#include "lua/jobs.h"
#include "lua/reactors.h"
#include "lua/lazy.h"
#include "lua/cache.h"
#include "lua/reload.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
#include "lualib.h"
}

#include <cstdio>
#include <sys/stat.h>

// THE LUA HEAP (#350, ADR-0019): system malloc behind lesh's own lua_Alloc,
// except on aarch64 Linux, where LuaJIT keeps its lj_alloc (see below).
#if !(defined(__linux__) && defined(__aarch64__))
#define LESH_LUA_HOOK 1
#include <cstdint>
#endif

namespace lesh::lua {

namespace {

// On since #261: measured to cost nothing against the global off while every
// chunk is marked (ADR-0013), and it is what lets `lesh.jit` mean anything.
bool g_jit_engine = true;

#if defined(LESH_LUA_HOOK)
// THE LUA HEAP ON SYSTEM MALLOC (#350, ADR-0019), through `tl::realloc` and
// `tl::free` like every other block lesh asks for. LuaJIT's own lj_alloc keeps
// what it has mapped: `lesh_bench lua` peaks at 148 MB on it, 6.0 MB here, and
// a reload at 13.7 MB against 4.2 MB (docs/research/startup-profile.md §6).
// The win is a general allocator that returns freed blocks, not any one
// allocator. Every build, Debug included, so the sanitizers see this heap.
//
// NOT ON aarch64 LINUX. GC64 needs every GC object below 2^47, and there
// malloc's mmap'd blocks, and ASan's whole heap, sit above it. LuaJIT's
// lj_alloc maps below the line itself, so that one platform keeps
// `luaL_newstate`.
//
// LuaJIT checks only the state's first block (`checkptrGC` on the GG_State,
// lj_state.c), so every block is checked here. A new block above the line is
// released and reported as out of memory, which LuaJIT raises as a Lua error
// instead of truncating a pointer. A resized block above the line is fatal:
// realloc has already released the old one, so there is nothing left to hand
// back to Lua. On every platform this hook runs on, the C library's heap lies
// below 2^47, so neither branch is expected to run.
constexpr std::uint64_t kGc64Limit = std::uint64_t{1} << 47;

void* lua_system_alloc(void*, void* ptr, size_t, size_t nsize) noexcept {
	if (nsize == 0) {
		tl::free(ptr);
		return nullptr;
	}
	void* const block = tl::realloc(ptr, nsize);
	if (block == nullptr)
		return nullptr;
	if (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block)) + nsize > kGc64Limit) [[unlikely]] {
		if (ptr != nullptr)
			tl::out_of_memory();
		tl::free(block);
		return nullptr;
	}
	return block;
}

// luaL_newstate's panic handler and finalizer-error reporter, rebuilt over the
// public API because lua_newstate leaves both out (lib_aux.c).
int lua_panic(lua_State* L) {
	const char* const s = lua_tostring(L, -1);
	std::fprintf(stderr, "PANIC: unprotected error in call to Lua API (%s)\n", s != nullptr ? s : "?");
	std::fflush(stderr);
	return 0;
}

int lua_error_finalizer(lua_State* L) {
	const char* const s = lua_tostring(L, -1);
	std::fprintf(stderr, "ERROR in finalizer: %s\n", s != nullptr ? s : "?");
	std::fflush(stderr);
	return 0;
}

lua_State* new_state() {
	lua_State* const L = lua_newstate(&lua_system_alloc, nullptr);
	if (L != nullptr)
		lua_atpanic(L, &lua_panic);
	return L;
}

// Needs the `jit` library open.
void attach_error_finalizer(lua_State* L) {
	lua_getglobal(L, "jit");
	lua_getfield(L, -1, "attach");
	lua_pushcfunction(L, &lua_error_finalizer);
	lua_pushliteral(L, "errfin");
	lua_call(L, 2, 0);
	lua_pop(L, 1);
}
#else
lua_State* new_state() { return luaL_newstate(); }
void attach_error_finalizer(lua_State*) {}
#endif

} // namespace

void set_jit_engine(bool on) noexcept { g_jit_engine = on; }
bool jit_engine() noexcept { return g_jit_engine; }

void interpret_only(lua_State* L) noexcept {
	if (g_jit_engine)
		(void)luaJIT_setmode(L, -1, LUAJIT_MODE_ALLFUNC | LUAJIT_MODE_OFF);
}

namespace {

// `require`'s searcher, in place of the stock `package.path` one: the same two
// patterns, through the bytecode cache. Upvalue 1 is the runtime.
int search_module(lua_State* L) {
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	size_t length = 0;
	const char* const name = luaL_checklstring(L, 1, &length);
	// Phase 2 (#361): the strings live and die in `find_module`.
	const int status = self->find_module(L, std::string_view{name, length});
	if (status == -1) {
		const tl::small_string& tried = self->module_search();
		lua_pushlstring(L, tried.data(), tried.size());
		return 1;
	}
	if (status != 0)
		return lua_error(L);
	interpret_only(L);
	return 1;
}

// Whether `message` starts `<name>:<digits>:`, the shape LuaJIT gives a
// positioned error. The name runs to the first colon and holds no space.
bool has_position(std::string_view message) {
	const size_t colon = message.find(':');
	if (colon == 0 || colon == std::string_view::npos
	    || message.substr(0, colon).find(' ') != std::string_view::npos)
		return false;
	size_t at = colon + 1;
	const size_t digits_from = at;
	while (at < message.size() && message[at] >= '0' && message[at] <= '9')
		++at;
	return at > digits_from && at < message.size() && message[at] == ':';
}

// --- no blocking primitives (ADR-0013) ---------------------------------------
//
// A function that waits for a child or for the terminal would freeze the line
// from a key binding or a hook, so lesh's Lua state does not offer one. Each
// keeps its name and raises, naming what to use instead - a library that
// probes `os.execute` finds a function, never nil. Upvalue 1 is the message.
int raise_message(lua_State* L, const char* message) {
	lua_Debug ar;
	// The caller's position, as `luaL_error` would give a C function's error.
	if (lua_getstack(L, 1, &ar) != 0 && lua_getinfo(L, "Sl", &ar) != 0 && ar.currentline > 0)
		lua_pushfstring(L, "%s:%d: %s", ar.short_src, ar.currentline, message);
	else
		lua_pushstring(L, message);
	return lua_error(L);
}

int blocked(lua_State* L) { return raise_message(L, lua_tostring(L, lua_upvalueindex(1))); }

// `io.lines(path)` is kept; `io.lines()` reads stdin and is not. Upvalue 1 is
// the original, upvalue 2 the message.
int lines_of_a_file(lua_State* L) {
	if (lua_isnoneornil(L, 1))
		return raise_message(L, lua_tostring(L, lua_upvalueindex(2)));
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
	return lua_gettop(L);
}

int answer_upvalue(lua_State* L) {
	lua_pushvalue(L, lua_upvalueindex(1));
	return 1;
}

void block(lua_State* L, const char* table, const char* name, const char* message) {
	lua_getglobal(L, table);
	lua_pushstring(L, message);
	lua_pushcclosure(L, blocked, 1);
	lua_setfield(L, -2, name);
	lua_pop(L, 1);
}

void remove_blocking_primitives(lua_State* L) {
	block(L, "os", "execute", "os.execute is not available in lesh; use lesh.run{...}");
	block(L, "io", "popen", "io.popen is not available in lesh; use lesh.run{...}");
	block(L, "os", "exit", "os.exit is not available in lesh; use lesh.cmd('exit')");
	constexpr const char* kStdin =
		"reading stdin is not available in lesh: it is the terminal the editor owns";
	block(L, "io", "read", kStdin);
	lua_getglobal(L, "io");
	lua_getfield(L, -1, "lines");
	lua_pushstring(L, kStdin);
	lua_pushcclosure(L, lines_of_a_file, 2);
	lua_setfield(L, -2, "lines");
	// `io.stdin` becomes a stand-in whose every method raises.
	lua_newtable(L);
	lua_newtable(L);
	lua_pushstring(L, kStdin);
	lua_pushcclosure(L, blocked, 1);
	lua_pushvalue(L, -1);
	lua_setfield(L, -3, "__call");
	// __index answers the raising function for any method name.
	lua_pushcclosure(L, answer_upvalue, 1);
	lua_setfield(L, -2, "__index");
	lua_setmetatable(L, -2);
	lua_setfield(L, -2, "stdin");
	lua_pop(L, 1);
}

// `load`, `loadstring`, `loadfile` and `dofile`: the stock ones, then the
// chunk they made marked interpreted, so code a script loads for itself is not
// compiled behind its back either. Upvalue 1 is the stock function.
int marked_loader(lua_State* L) {
	const int n = lua_gettop(L);
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, n, LUA_MULTRET);
	if (lua_gettop(L) >= 1 && lua_isfunction(L, 1) && !lua_iscfunction(L, 1)) {
		lua_pushvalue(L, 1);
		interpret_only(L);
		lua_pop(L, 1);
	}
	return lua_gettop(L);
}

int marked_dofile(lua_State* L) {
	const char* const name = luaL_optstring(L, 1, nullptr);
	if (luaL_loadfile(L, name) != 0)
		return lua_error(L);
	interpret_only(L);
	lua_call(L, 0, LUA_MULTRET);
	return lua_gettop(L) - 1;
}

void mark_stock_loaders(lua_State* L) {
	for (const char* name : {"load", "loadstring", "loadfile"}) {
		lua_getglobal(L, name);
		if (!lua_isfunction(L, -1)) {
			lua_pop(L, 1);
			continue;
		}
		lua_pushcclosure(L, marked_loader, 1);
		lua_setglobal(L, name);
	}
	lua_pushcfunction(L, marked_dofile);
	lua_setglobal(L, "dofile");
}

tl::small_string message_of(lua_State* L) {
	if (const char* s = lua_tostring(L, -1); s != nullptr)
		return s;
	return tl::small_string{"(error object is a "} + luaL_typename(L, -1) + " value)";
}

} // namespace

runtime::runtime(lesh::runtime::shell_state& state,
                 lesh::runtime::tree_walking_executor& executor, locations where) noexcept
	: _state(state), _executor(executor), _where(std::move(where)) {}

runtime::~runtime() {
	// Its subscriptions, builtin rows and armed timers go first: the shell and
	// the editor outlive this. The lazy placeholders before the callbacks,
	// which they ask whether a module took a command's name over.
	_lazy.reset();
	_timers.reset();
	_callbacks.reset();
	// The children: killed and reaped, before the state their callbacks lived in.
	if (_bindings != nullptr)
		_bindings->set_jobs(nullptr);
	_jobs.reset();
	if (_bindings != nullptr)
		_bindings->set_reactors(nullptr);
	_reactors.reset();
	if (_L != nullptr)
		lua_close(_L);
	_bindings.reset();
}

void runtime::attach_editor(lesh_registry* registry, binding_host* host) noexcept {
	_registry = registry;
	_host = host;
	if (_bindings != nullptr) {
		_bindings->set_registry(registry);
		_bindings->set_host(host);
	}
	if (_callbacks != nullptr)
		_callbacks->set_prompt(_prompt, registry);
}

void runtime::set_check(check_counts* counts) noexcept {
	_check = counts;
	if (_bindings != nullptr)
		_bindings->set_check(counts);
}

void runtime::attach_prompt(const prompt_abi* verbs) noexcept {
	_prompt = verbs;
	if (_callbacks != nullptr)
		_callbacks->set_prompt(verbs, _registry);
}

lua_State* runtime::state() {
	if (_L != nullptr)
		return _L;
	lua_State* const L = new_state();
	if (L == nullptr) {
		// Out of memory, or a heap above GC64's 47-bit reach. Said, because a
		// config that silently did nothing is worse than one line.
		_last_error = "cannot create a Lua state";
		if (_report)
			std::fprintf(stderr, "lesh: %s\n", _last_error.c_str());
		return nullptr;
	}
	// Counted, so the allocation tests can tell the Lua heap from lesh's side.
	key_bindings::count_lua_allocations(L);
	luaL_openlibs(L);
	attach_error_finalizer(L);
	remove_blocking_primitives(L);
	// ADR-0006 AS #261 REFINED IT: the engine runs, and every chunk lesh loads
	// is marked interpreted as it is loaded (`interpret_only`), so nothing is
	// compiled unless `lesh.jit(fn)` opts it in. `set_jit_engine(false)` is
	// ADR-0006's global off.
	if (g_jit_engine)
		mark_stock_loaders(L);
	(void)luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | (g_jit_engine ? LUAJIT_MODE_ON : LUAJIT_MODE_OFF));

	// The cache's door to stripping, taken before user code can replace it.
	lua_getglobal(L, "string");
	lua_getfield(L, -1, "dump");
	lua_setfield(L, LUA_REGISTRYINDEX, "lesh.string_dump");
	lua_pop(L, 1);

	// `require`: the config directory's lua/ and nothing else - not `./?.lua`,
	// which would let the directory a shell starts in supply a module, and no C
	// modules, which a static binary that exports no Lua API could not load.
	lua_getglobal(L, "package");
	const tl::small_string root = _where.module_root();
	const tl::small_string path = root.empty() ? tl::small_string{} : root + "/?.lua;" + root + "/?/init.lua";
	lua_pushlstring(L, path.data(), path.size());
	lua_setfield(L, -2, "path");
	lua_pushliteral(L, "");
	lua_setfield(L, -2, "cpath");
	lua_getfield(L, -1, "loaders");
	lua_pushlightuserdata(L, this);
	lua_pushcclosure(L, search_module, 1);
	lua_rawseti(L, -2, 2);
	lua_pop(L, 2);

	_bindings = tl::make_unique<key_bindings>(L, _state, _registry);
	_bindings->set_host(_host);
	_callbacks = tl::make_unique<callbacks>(L, lesh::runtime::abi_handle(_state));
	_callbacks->set_prompt(_prompt, _registry);
	_timers = tl::make_unique<timers>(L, *_bindings);
	_jobs = tl::make_unique<jobs>(L, _state, *_bindings);
	_bindings->set_jobs(_jobs.get());
	_reactors = tl::make_unique<reactors>(*_bindings);
	_bindings->set_reactors(_reactors.get());
	_callbacks->set_jobs(_jobs.get());
	_callbacks->set_tasks(_bindings.get());
	_bindings->set_check(_check);
	_lazy = tl::make_unique<lazy>(L, *this, *_bindings, *_callbacks);
	install_lesh_global(L, *this);
	_L = L;
	return _L;
}

bool runtime::call_loaded(int load_status, std::string_view chunkname) {
	lua_State* const L = _L;
	if (load_status == 0) {
		interpret_only(L);
		// CONFIG TIME (#277) for as long as the chunk runs: what `lesh.lazy`
		// asks before it agrees to anything.
		_bindings->enter_config();
		load_status = protected_call(L, 0, 0);
		_bindings->leave_config();
		if (load_status == 0) {
			_last_error.clear();
			return true;
		}
	}
	_last_error = message_of(L);
	lua_pop(L, 1);
	// An error raised with no position at all (`error(msg, 0)`, a non-string
	// error object) gets the file name, rather than a bare message.
	// A message that already starts with a `file:line:` position - this chunk's
	// or a module's it called - is left alone.
	if (!has_position(_last_error))
		_last_error = tl::small_string{chunkname} + ": " + _last_error;
	if (_report) {
		std::fprintf(stderr, "lesh: %s\n", _last_error.c_str());
		std::fflush(stderr);
	}
	return false;
}

bool runtime::run_init() {
	const tl::small_string file = _where.init_file();
	struct stat st{};
	if (file.empty() || ::stat(file.c_str(), &st) != 0)
		return false;
	if (state() == nullptr)
		return true;
	// THE FIRST LOAD (#277): what its timers belong to. ADR-0012's rule for
	// an error stands here - what ran before it stays applied.
	_generation = 1;
	_bindings->set_config_load(_generation);
	(void)run_file(file, "init.lua");
	_bindings->set_config_load(0);
	return true;
}

int runtime::reload(tl::small_string& error, bool report) {
	const no_raise phase_two;
	error.clear();
	const auto refuse = [&](tl::small_string why) {
		error = std::move(why);
		if (report) {
			std::fprintf(stderr, "lesh: reload: %s\n", error.c_str());
			std::fflush(stderr);
		}
		return 2;
	};
	if (_bindings != nullptr && _bindings->in_config())
		return refuse("not while a config is loading");
	const tl::small_string file = _where.init_file();
	struct stat st{};
	if (file.empty() || ::stat(file.c_str(), &st) != 0)
		return refuse((file.empty() ? tl::small_string{"init.lua"} : file) + ": no such file");
	if (state() == nullptr)
		return refuse(_last_error);
	journal j{_generation + 1};
	_callbacks->begin_reload();
	_bindings->begin_reload();
	_bindings->set_journal(&j);
	_bindings->set_config_load(j.generation());
	prelude_undo_begin(_L);
	const bool reporting = _report;
	_report = report;
	const bool ok = run_file(file, "init.lua");
	_report = reporting;
	_bindings->set_config_load(0);
	// Detached BEFORE either half runs, so what a commit removes and what a
	// rollback restores is not journalled again.
	_bindings->set_journal(nullptr);
	prelude_undo_end(_L, !ok);
	if (!ok) {
		j.rollback();
		_callbacks->replace_by_origin_cancel();
		error = _last_error;
		return 2;
	}
	j.commit();
	// THE OVERLAY'S MATCHING (reload.h): hooks by file:line, the old load's
	// timers by file. Reactors and actions replaced themselves by name as they
	// went.
	_callbacks->replace_by_origin();
	(void)_timers->stop_config_timers(j.generation(), "init.lua");
	_generation = j.generation();
	return j.warnings != 0 ? 1 : 0;
}

int runtime::find_module(lua_State* L, std::string_view name) noexcept {
	const no_raise phase_two;
	tl::small_string resolved;
	const tl::small_string root = _where.module_root();
	const int status = cache::load_module(L, root, name, _where.cache, resolved);
	if (status == -1) {
		tl::small_string relative{name};
		for (char& c : relative)
			if (c == '.')
				c = '/';
		_module_search = "\n\tno file '" + root + "/" + relative + ".lua'"
			+ "\n\tno file '" + root + "/" + relative + "/init.lua'";
	}
	return status;
}

bool runtime::run_file(const tl::small_string& path, std::string_view chunkname) {
	if (state() == nullptr)
		return false;
	return call_loaded(cache::load_file(_L, path, _where.cache, chunkname), chunkname);
}

bool runtime::run_string(std::string_view code, std::string_view chunkname) {
	if (state() == nullptr)
		return false;
	const tl::small_string name = "=" + tl::small_string{chunkname};
	return call_loaded(luaL_loadbuffer(_L, code.data(), code.size(), name.c_str()), chunkname);
}

} // namespace lesh::lua
