#include "lua/reactors.h"
#include "lua/protected.h"
#include "leshtl/small_string.h"

#include "leshper/abi.h"
#include "leshper/theme.h"
#include "lua/reload.h"
#include "lua/key_bindings.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <chrono>
#include <cstdio>
#include <string_view>

#include <time.h>

// See reactors.h. Every `luaL_error` here is raised with no C++ object that has
// a destructor live in the raising frame, and `add` raises nothing (#361).

namespace lesh::lua {

namespace {

constexpr const char* kRequestMeta = "lesh.reactor_request";

// THE RUNAWAY GUARD'S BUDGET (#309): how long a reactor's Lua may run between
// two yields. A C reactor's slice is bounded by nothing but its own poll, and
// the scheduler's watchdog calls a slice past 50 ms a bug (fiber/scheduler.h,
// #198) - and aborts on it in the fiber tests. Half of that leaves the guard
// room to fire, unwind and report before the watchdog ever measures the
// slice, under ASan as well.
//
// IT IS THE THREAD'S CPU TIME, NOT THE WALL'S (#363, ADR-0013). The guard asks
// whether the reactor spins, and a thread the kernel took off the core for
// 30 ms between two polls did not spin: on a loaded machine the wall clock
// stopped reactors that polled every half millisecond. A reactor that really
// spins burns its 25 ms of CPU and is stopped all the same. One thread runs
// every slice and the budget is a difference taken inside one slice, so a
// fiber parked in `req:superseded()` accrues nothing from the work done while
// it is parked. The price: under load, 25 ms of CPU can outlast the debug
// watchdog's 50 ms of wall, which then logs the slice. It aborts only in the
// tests that ask for it, and those run C reactors, not Lua.
constexpr std::chrono::milliseconds kSliceBudget{25};

// Instructions between two clock reads. Interpreted LuaJIT runs one in about
// a nanosecond, so the deadline is read every ten microseconds or so. The read
// is a syscall, not a commpage load: 87 ns against CLOCK_MONOTONIC_RAW's 14 on
// this machine (#363), under 1% of the work between reads.
constexpr int kHookCount = 10000;

// The calling thread's CPU time, user and system. `clock_gettime` is already
// an import; `clock_gettime_nsec_np` and `thread_info` would be new ones, and
// `thread_info` costs 630 ns besides.
std::chrono::nanoseconds thread_cpu_now() noexcept {
	timespec at{};
	(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
	return std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec};
}

} // namespace

struct reactors::record {
	reactors* owner = nullptr;
	tl::small_string name;
	tl::small_string file;
	std::uint32_t line = 0;
	int fn_ref = LUA_NOREF;
	int thread_ref = LUA_NOREF;
	int view_ref = LUA_NOREF;
	lua_State* thread = nullptr;
	// The live request, during a compute only.
	lesh_request* request = nullptr;
	// The buffer, copied out on first read per compute; keeps its capacity.
	tl::small_string scratch;
	bool filled = false;
	bool reported = false;
	// Moved on by every registration of the name (#316): a handle names one.
	std::uint32_t generation = 0;
	bool live = false;
	// The running slice's deadline on the thread's CPU clock, whether it has
	// been read off the clock yet, and whether it has passed.
	std::chrono::nanoseconds deadline{};
	bool timed = false;
	bool expired = false;
};

namespace {

struct request_view {
	reactors::record* r;
};

reactors::record& live(lua_State* L) {
	auto* const v = static_cast<request_view*>(luaL_checkudata(L, 1, kRequestMeta));
	if (v->r->request == nullptr)
		luaL_error(L, "reactor request used after its run returned");
	return *v->r;
}

const tl::small_string& filled(reactors::record& r) {
	if (!r.filled) {
		size_t length = 0;
		(void)lesh_request_buffer_length(r.request, &length);
		r.scratch.resize(length);
		(void)lesh_request_buffer(r.request, r.scratch.data(), r.scratch.size(), &length);
		r.filled = true;
	}
	return r.scratch;
}

lua_Integer check_index(lua_State* L, int at) {
	if (lua_type(L, at) != LUA_TNUMBER)
		luaL_error(L, "bad argument #%d: an integer index expected, got %s", at - 1,
		           luaL_typename(L, at));
	return lua_tointeger(L, at);
}

// A 1-based Lua position to a 0-based byte offset, clamped below; the ABI
// clamps above.
size_t offset_of(lua_Integer i) { return i < 1 ? 0 : static_cast<size_t>(i - 1); }

reactors& owner_of(lua_State* L) {
	return *static_cast<reactors*>(lua_touserdata(L, lua_upvalueindex(1)));
}

// --- The runaway guard (#309) ------------------------------------------------
//
// A COUNT HOOK THAT STAYS, AND A POINTER THAT SAYS WHOSE SLICE IS RUNNING.
// LuaJIT keeps one hook per state, not per thread, so it cannot sit on the
// reactor's thread alone. Setting it as each slice starts and clearing it as
// each ends was measured (release, `lesh_bench lua`): 18 -> 55 ns for an empty
// `run`, and 33 ns more for every `req:superseded()`, because each change
// rewrites LuaJIT's dispatch table. So the first reactor run installs it and it
// is never taken off. A slice boundary is two stores: `g_running` names the
// record whose Lua is running now - one thread runs every slice, so that is
// one pointer - and is null outside a slice, where the hook returns at once.
//
// WHAT THE STAYING HOOK COSTS THE REST: the interpreter's per-instruction hook
// dispatch, measured at 1-2% on 5000 interpreted fuzzy scores (5.07 against
// 5.15 ms), near the noise, and a call every `kHookCount` instructions that
// loads a null pointer. Compiled traces do not check it at all.
//
// THE CLOCK IS READ LAZILY: the first hook call of a slice starts its budget,
// so a run that finishes inside `kHookCount` instructions - most of them - never
// reads it. The budget starts at most that many instructions late.
//
// A HOOK THE USER SET (`debug.sethook`) IS LEFT ALONE: the guard is off while
// it is there, and comes back on the next run after it is cleared.
//
// Compiled code (`lesh.jit`) does not reach the hook; a compiled loop runs
// until it calls something that is not compiled.

reactors::record* g_running = nullptr;

void guard_hook(lua_State* L, lua_Debug*) {
	reactors::record* const r = g_running;
	if (r == nullptr)
		return;
	if (!r->expired) {
		const auto now = thread_cpu_now();
		if (!r->timed) {
			r->deadline = now + kSliceBudget;
			r->timed = true;
			return;
		}
		if (now < r->deadline)
			return;
		// From here every instruction raises, so a `pcall` inside `run` that
		// catches the error cannot carry on looping. `disarm` puts the count
		// back; the mask is unchanged, so neither call rewrites the dispatch.
		r->expired = true;
		lua_sethook(L, &guard_hook, LUA_MASKCOUNT, 1);
	}
	// No `luaL_error`: a hook adds no frame for `luaL_where` to name.
	lua_pushfstring(L, "ran %d ms without calling req:superseded(), and was stopped",
	                static_cast<int>(kSliceBudget.count()));
	lua_error(L);
}

void arm(reactors::record& r) {
	if (lua_gethook(r.thread) == nullptr)
		lua_sethook(r.thread, &guard_hook, LUA_MASKCOUNT, kHookCount);
	r.timed = false;
	r.expired = false;
	g_running = &r;
}

void disarm(reactors::record& r) {
	g_running = nullptr;
	if (r.expired) {
		r.expired = false;
		lua_sethook(r.thread, &guard_hook, LUA_MASKCOUNT, kHookCount);
	}
}

int req_len(lua_State* L) {
	auto& r = live(L);
	size_t n = 0;
	(void)lesh_request_buffer_length(r.request, &n);
	lua_pushinteger(L, static_cast<lua_Integer>(n));
	return 1;
}

int req_cursor(lua_State* L) {
	auto& r = live(L);
	size_t at = 0;
	(void)lesh_request_cursor(r.request, &at);
	lua_pushinteger(L, static_cast<lua_Integer>(at + 1));
	return 1;
}

int req_text(lua_State* L) {
	const tl::small_string& text = filled(live(L));
	lua_pushlstring(L, text.data(), text.size());
	return 1;
}

int req_sub(lua_State* L) {
	const tl::small_string& text = filled(live(L));
	const auto n = static_cast<lua_Integer>(text.size());
	lua_Integer i = check_index(L, 2);
	lua_Integer j = lua_isnoneornil(L, 3) ? -1 : check_index(L, 3);
	if (i < 0)
		i = n + i + 1;
	if (j < 0)
		j = n + j + 1;
	if (i < 1)
		i = 1;
	if (j > n)
		j = n;
	if (i > j) {
		lua_pushliteral(L, "");
		return 1;
	}
	lua_pushlstring(L, text.data() + (i - 1), static_cast<size_t>(j - i + 1));
	return 1;
}

int req_selection(lua_State* L) {
	auto& r = live(L);
	size_t from = 0;
	size_t to = 0;
	std::int32_t active = 0;
	(void)lesh_request_selection(r.request, &from, &to, &active);
	if (active == 0 || from == to) {
		lua_pushnil(L);
		return 1;
	}
	lua_pushinteger(L, static_cast<lua_Integer>(from + 1));
	lua_pushinteger(L, static_cast<lua_Integer>(to));
	return 2;
}

int req_generation(lua_State* L) {
	auto& r = live(L);
	std::uint64_t g = 0;
	(void)lesh_request_generation(r.request, &g);
	lua_pushnumber(L, static_cast<lua_Number>(g));
	return 1;
}

int req_event(lua_State* L) {
	auto& r = live(L);
	std::uint32_t kind = 0;
	(void)lesh_request_event_kind(r.request, &kind);
	switch (kind) {
	case LESH_EVENT_CURSOR_MOVED:
		lua_pushliteral(L, "cursor_moved");
		break;
	case LESH_EVENT_SELECTION_CHANGED:
		lua_pushliteral(L, "selection_changed");
		break;
	case LESH_EVENT_TIMER:
		lua_pushliteral(L, "timer");
		break;
	default:
		lua_pushliteral(L, "buffer_changed");
	}
	return 1;
}

// `req:tick()` (#424): the virtual clock the request was taken at, in 10 ms
// ticks - the prompt's clock. An animation's frame is a function of it.
int req_tick(lua_State* L) {
	auto& r = live(L);
	std::uint64_t tick = 0;
	(void)lesh_request_tick(r.request, &tick);
	lua_pushnumber(L, static_cast<lua_Number>(tick));
	return 1;
}

// `req:again(ms)` (#424): run again on this line in `ms` milliseconds, rounded
// UP to the 10 ms tick; 0 is the next tick. The smallest request in a run wins.
int req_again(lua_State* L) {
	auto& r = live(L);
	if (lua_type(L, 2) != LUA_TNUMBER)
		luaL_error(L, "bad argument #1: milliseconds expected, got %s", luaL_typename(L, 2));
	const lua_Number ms = lua_tonumber(L, 2);
	if (!(ms >= 0))
		luaL_error(L, "bad argument #1: milliseconds must be 0 or more");
	// A day is far past any animation, and keeps the conversion in range.
	constexpr lua_Number kMaxMs = 86400000.0;
	const lua_Number clamped = ms > kMaxMs ? kMaxMs : ms;
	const auto whole = static_cast<std::uint64_t>(clamped);
	const std::uint64_t ms_up = whole + (static_cast<lua_Number>(whole) < clamped ? 1 : 0);
	(void)lesh_request_wake_in(r.request, (ms_up + 9) / 10);
	return 0;
}

// THE POLL IS THE YIELD (#202): this call may park the reactor's fiber, with
// this thread inside its pcall, and come back turns later.
//
// AND IT IS WHERE THE GUARD'S BUDGET STARTS AGAIN: the slice ends for the park,
// so the host's Lua runs outside it, and a new one starts on the way back.
int req_superseded(lua_State* L) {
	auto& r = live(L);
	std::int32_t out = 0;
	disarm(r);
	(void)lesh_request_superseded(r.request, &out);
	arm(r);
	lua_pushboolean(L, out != 0);
	return 1;
}

int req_command_kind(lua_State* L) {
	auto& r = live(L);
	size_t n = 0;
	const char* const name = luaL_checklstring(L, 2, &n);
	std::uint32_t kind = LESH_COMMAND_UNKNOWN;
	(void)lesh_request_command_kind(r.request, name, n, &kind);
	switch (kind) {
	case LESH_COMMAND_EXTERNAL:
		lua_pushliteral(L, "external");
		break;
	case LESH_COMMAND_BUILTIN:
		lua_pushliteral(L, "builtin");
		break;
	case LESH_COMMAND_FUNCTION:
		lua_pushliteral(L, "function");
		break;
	case LESH_COMMAND_ALIAS:
		lua_pushliteral(L, "alias");
		break;
	default:
		lua_pushnil(L);
	}
	return 1;
}

// `req:span(i, j, style)`: the inclusive 1-based range, as `string.sub` reads it.
int req_span(lua_State* L) {
	auto& r = live(L);
	const lua_Integer i = check_index(L, 2);
	const lua_Integer j = check_index(L, 3);
	const std::uint32_t style = owner_of(L).style(L, 4);
	if (j >= i)
		(void)lesh_emit_span(r.request, offset_of(i), static_cast<size_t>(j), style);
	return 0;
}

std::string_view check_text(lua_State* L, int at) {
	if (lua_type(L, at) != LUA_TSTRING)
		luaL_error(L, "bad argument #%d: a string expected, got %s", at - 1, luaL_typename(L, at));
	size_t n = 0;
	const char* s = lua_tolstring(L, at, &n);
	return {s, n};
}

// `req:virtual_text(i, text, style?)`: shown before byte `i`.
int req_virtual_text(lua_State* L) {
	auto& r = live(L);
	const lua_Integer i = check_index(L, 2);
	const std::string_view text = check_text(L, 3);
	const std::uint32_t style = owner_of(L).style(L, 4);
	(void)lesh_emit_virtual_text_styled(r.request, offset_of(i), text.data(), text.size(), style);
	return 0;
}

// `req:overlay(i, text, style?)`: a box anchored at byte `i`.
int req_overlay(lua_State* L) {
	auto& r = live(L);
	const lua_Integer i = check_index(L, 2);
	const std::string_view text = check_text(L, 3);
	const std::uint32_t style = owner_of(L).style(L, 4);
	(void)lesh_emit_overlay(r.request, offset_of(i), text.data(), text.size(), style);
	return 0;
}

std::int32_t compute(lesh_request* request, void* userdata) {
	auto& r = *static_cast<reactors::record*>(userdata);
	lua_State* const T = r.thread;
	r.request = request;
	r.filled = false;
	lua_rawgeti(T, LUA_REGISTRYINDEX, r.fn_ref);
	lua_rawgeti(T, LUA_REGISTRYINDEX, r.view_ref);
	arm(r);
	const int rc = protected_call(T, 1, 0);
	disarm(r);
	r.request = nullptr;
	if (rc != 0) {
		if (!r.reported) {
			r.reported = true;
			const char* const message = lua_tostring(T, -1);
			std::fprintf(stderr, "lesh: reactor %s: %s\n", r.name.c_str(),
			             message != nullptr ? message : "(error object is not a string)");
			std::fflush(stderr);
		}
		lua_settop(T, 0);
	}
	return LESH_OK;
}

} // namespace

reactors::reactors(key_bindings& tasks) noexcept : _tasks(tasks) {}

// The threads and functions go with the state. A fiber parked in a compute
// when the loop is torn down leaves its thread mid-pcall; the thread is never
// entered again, and `lua_close` frees it without walking its C frames.
reactors::~reactors() = default;

// A NAME IS RESOLVED ONCE (#309). The first emit with a name interns it and
// keeps the id in a table keyed by the Lua string; every later emit with an
// equal string is one `rawget`, which allocates nothing and walks no name list.
// The table is per registry: attached to another, the ids it holds mean
// nothing, and it is started again.
//
// A `lesh.styles` NUMBER IS A LITERAL PEN (#310), cached in the same table: a
// number key never equals a string one. The first emit decodes it through the
// prelude's `reactor_style_parts` - the truecolour background rows live there -
// and interns the pen with `lesh_style_intern_pen`.
std::uint32_t reactors::style(lua_State* L, int at) {
	const int type = lua_type(L, at);
	if (type == LUA_TNONE || type == LUA_TNIL)
		return LESH_STYLE_NONE;
	if (type == LUA_TNUMBER && lua_tonumber(L, at) == 0)
		return LESH_STYLE_NONE;  // `S.none`
	if (type != LUA_TSTRING && type != LUA_TNUMBER)
		luaL_error(L, "bad argument #%d: a style name or lesh.styles value expected, got %s", at - 1,
		           luaL_typename(L, at));
	lesh_registry* const registry = _tasks.registry();
	if (registry == nullptr)
		return LESH_STYLE_NONE;
	if (_styles_for != registry) {
		luaL_unref(L, LUA_REGISTRYINDEX, _styles_ref);
		lua_newtable(L);
		_styles_ref = luaL_ref(L, LUA_REGISTRYINDEX);
		_styles_for = registry;
	}
	lua_rawgeti(L, LUA_REGISTRYINDEX, _styles_ref);
	lua_pushvalue(L, at);
	lua_rawget(L, -2);
	if (lua_type(L, -1) == LUA_TNUMBER) {
		const auto id = static_cast<std::uint32_t>(lua_tointeger(L, -1));
		lua_pop(L, 2);
		return id;
	}
	lua_pop(L, 1);
	std::uint32_t id = LESH_STYLE_NONE;
	if (type == LUA_TNUMBER) {
		id = literal(L, at, registry);
	} else if (lesh_style_intern(registry, lua_tostring(L, at), &id) != LESH_OK) {
		lua_pop(L, 1);
		return LESH_STYLE_NONE;
	}
	lua_pushvalue(L, at);
	lua_pushinteger(L, static_cast<lua_Integer>(id));
	lua_rawset(L, -3);
	lua_pop(L, 1);
	return id;
}

// A cache miss on a number: decoded, checked and interned. Raises for a number
// that is not a style and for a pen past the registry's cap; neither is cached,
// so the next emit raises again.
std::uint32_t reactors::literal(lua_State* L, int at, lesh_registry* registry) {
	if (_parts_ref < 0)
		luaL_error(L, "bad argument #%d: lesh.styles is not loaded", at - 1);
	lua_rawgeti(L, LUA_REGISTRYINDEX, _parts_ref);
	lua_pushvalue(L, at);
	lua_call(L, 1, 3);
	if (lua_type(L, -3) != LUA_TNUMBER)
		luaL_error(L, "bad argument #%d: not a style: %s", at - 1, lua_tostring(L, at));
	const auto fg = static_cast<std::uint32_t>(lua_tonumber(L, -3));
	const auto bg = static_cast<std::uint32_t>(lua_tonumber(L, -2));
	const auto attrs = static_cast<std::uint32_t>(lua_tonumber(L, -1));
	lua_pop(L, 3);
	std::uint32_t id = LESH_STYLE_NONE;
	const std::int32_t rc = lesh_style_intern_pen(registry, fg, bg, attrs, &id);
	if (rc == LESH_ERR_REFUSED)
		luaL_error(L, "bad argument #%d: more than %d distinct lesh.styles values emitted", at - 1,
		           static_cast<int>(leshper::kMaxLiteralPens));
	if (rc != LESH_OK)
		luaL_error(L, "bad argument #%d: not a style: %s", at - 1, lua_tostring(L, at));
	return id;
}

bool reactors::running() noexcept { return g_running != nullptr; }

std::int32_t reactors::add(lua_State* L, std::string_view name, std::uint32_t mask,
                           std::int32_t paint_priority, std::uint32_t& generation) noexcept {
	const no_raise phase_two;
	if (_tasks.registry() == nullptr)
		return LESH_ERR_NOTFOUND;
	record* found = nullptr;
	for (const tl::unique<record>& each : _records)
		if (each->name == name)
			found = each.get();
	// A RELOAD (#277): the name replaces, as always, and the undo puts back
	// what the registry had under it and the function this record called.
	journal* const j = _tasks.reload_journal();
	if (j != nullptr)
		remember_reactor(*j, _tasks.registry(), name);
	if (found == nullptr) {
		found = _records.emplace_back(tl::make_unique<record>()).get();
		found->owner = this;
		found->name.assign(name);
		found->thread = lua_newthread(L);
		found->thread_ref = luaL_ref(L, LUA_REGISTRYINDEX);
		auto* const v = static_cast<request_view*>(lua_newuserdata(L, sizeof(request_view)));
		v->r = found;
		if (luaL_newmetatable(L, kRequestMeta) != 0) {
			constexpr luaL_Reg kMethods[] = {
				{"len", req_len},
				{"cursor", req_cursor},
				{"text", req_text},
				{"sub", req_sub},
				{"selection", req_selection},
				{"generation", req_generation},
				{"event", req_event},
				{"tick", req_tick},
				{"again", req_again},
				{"superseded", req_superseded},
				{"command_kind", req_command_kind},
				{"span", req_span},
				{"virtual_text", req_virtual_text},
				{"overlay", req_overlay},
			};
			lua_createtable(L, 0, static_cast<int>(sizeof kMethods / sizeof kMethods[0]));
			for (const luaL_Reg& m : kMethods) {
				lua_pushlightuserdata(L, this);
				lua_pushcclosure(L, m.func, 1);
				lua_setfield(L, -2, m.name);
			}
			lua_setfield(L, -2, "__index");
		}
		lua_setmetatable(L, -2);
		found->view_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	} else if (j == nullptr) {
		luaL_unref(L, LUA_REGISTRYINDEX, found->fn_ref);
	}
	if (j != nullptr) {
		lua_State* const main = _tasks.main_state();
		j->undo([main, at = found, old_ref = found->fn_ref, file = found->file, line = found->line,
		         was = found->generation, was_live = found->live] {
			luaL_unref(main, LUA_REGISTRYINDEX, at->fn_ref);
			at->fn_ref = old_ref;
			at->file = file;
			at->line = line;
			at->generation = was;
			at->live = was_live;
		});
		j->done([main, old_ref = found->fn_ref] { luaL_unref(main, LUA_REGISTRYINDEX, old_ref); });
	}
	lua_pushvalue(L, 3);
	found->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	found->reported = false;
	if (lua_type(L, 4) == LUA_TSTRING)
		found->file = lua_tostring(L, 4);
	found->line = static_cast<std::uint32_t>(lua_tointeger(L, 5));
	if (_parts_ref < 0 && lua_type(L, 6) == LUA_TFUNCTION) {
		lua_pushvalue(L, 6);
		_parts_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	const std::int32_t rc = lesh_reactor_register(_tasks.registry(), found->name.c_str(), mask, &compute, found);
	if (rc != LESH_OK)
		return LESH_ERR_REFUSED;
	if (paint_priority != 0)
		(void)lesh_reactor_set_paint_priority(_tasks.registry(), found->name.c_str(), paint_priority);
	found->live = true;
	generation = ++found->generation;
	return LESH_OK;
}

std::int32_t reactors::wake(std::string_view name, std::uint32_t generation) noexcept {
	for (const tl::unique<record>& each : _records) {
		record& r = *each;
		if (r.name != name)
			continue;
		if (!r.live || r.generation != generation || _tasks.registry() == nullptr)
			return LESH_ERR_NOTFOUND;
		return lesh_reactor_wake(_tasks.registry(), r.name.c_str());
	}
	return LESH_ERR_NOTFOUND;
}

std::int32_t reactors::remove(std::string_view name, std::uint32_t generation) noexcept {
	const no_raise phase_two;
	for (const tl::unique<record>& each : _records) {
		record& r = *each;
		if (r.name != name)
			continue;
		if (!r.live || r.generation != generation || _tasks.registry() == nullptr)
			return LESH_ERR_NOTFOUND;
		journal* const j = _tasks.reload_journal();
		if (j != nullptr) {
			remember_reactor(*j, _tasks.registry(), name);
			j->undo([at = &r] { at->live = true; });
		}
		(void)lesh_reactor_unregister(_tasks.registry(), r.name.c_str());
		r.live = false;
		return LESH_OK;
	}
	return LESH_ERR_NOTFOUND;
}

bool reactors::live(std::string_view name, std::uint32_t generation) const noexcept {
	for (const tl::unique<record>& each : _records)
		if (each->name == name)
			return each->live && each->generation == generation;
	return false;
}

} // namespace lesh::lua
