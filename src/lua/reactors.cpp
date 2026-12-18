#include "lua/reactors.h"

#include "leshper/abi.h"
#include "lua/key_bindings.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdio>
#include <string_view>

// See reactors.h. Every `luaL_error` here is raised with no C++ object that has
// a destructor live in the raising frame, as bindings.cpp does.

namespace lesh::lua {

namespace {

constexpr const char* kRequestMeta = "lesh.reactor_request";

} // namespace

struct reactors::record {
	reactors* owner = nullptr;
	std::string name;
	std::string file;
	std::uint32_t line = 0;
	int fn_ref = LUA_NOREF;
	int thread_ref = LUA_NOREF;
	int view_ref = LUA_NOREF;
	lua_State* thread = nullptr;
	// The live request, during a compute only.
	lesh_request* request = nullptr;
	// The buffer, copied out on first read per compute; keeps its capacity.
	std::string scratch;
	bool filled = false;
	bool reported = false;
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

const std::string& filled(reactors::record& r) {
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

std::uint32_t style_at(lua_State* L, int at, key_bindings& tasks) {
	if (lua_isnoneornil(L, at))
		return LESH_STYLE_NONE;
	if (lua_type(L, at) != LUA_TSTRING)
		luaL_error(L, "bad argument #%d: a style name expected, got %s", at - 1, luaL_typename(L, at));
	std::uint32_t id = LESH_STYLE_NONE;
	if (tasks.registry() == nullptr || lesh_style_intern(tasks.registry(), lua_tostring(L, at), &id) != LESH_OK)
		return LESH_STYLE_NONE;
	return id;
}

key_bindings& tasks_of(lua_State* L) {
	return *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(1)));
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
	const std::string& text = filled(live(L));
	lua_pushlstring(L, text.data(), text.size());
	return 1;
}

int req_sub(lua_State* L) {
	const std::string& text = filled(live(L));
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
	default:
		lua_pushliteral(L, "buffer_changed");
	}
	return 1;
}

// THE POLL IS THE YIELD (#202): this call may park the reactor's fiber, with
// this thread inside its pcall, and come back turns later.
int req_superseded(lua_State* L) {
	auto& r = live(L);
	std::int32_t out = 0;
	(void)lesh_request_superseded(r.request, &out);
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
	const std::uint32_t style = style_at(L, 4, tasks_of(L));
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
	const std::uint32_t style = style_at(L, 4, tasks_of(L));
	(void)lesh_emit_virtual_text_styled(r.request, offset_of(i), text.data(), text.size(), style);
	return 0;
}

// `req:overlay(i, text, style?)`: a box anchored at byte `i`.
int req_overlay(lua_State* L) {
	auto& r = live(L);
	const lua_Integer i = check_index(L, 2);
	const std::string_view text = check_text(L, 3);
	const std::uint32_t style = style_at(L, 4, tasks_of(L));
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
	const int rc = lua_pcall(T, 1, 0, 0);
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

bool reactors::owns(const lua_State* L) const noexcept {
	for (const std::unique_ptr<record>& each : _records)
		if (each->thread == L)
			return true;
	return false;
}

int reactors::add(lua_State* L) {
	size_t n = 0;
	const char* const name = luaL_checklstring(L, 1, &n);
	const auto mask = static_cast<std::uint32_t>(luaL_checkinteger(L, 2));
	luaL_checktype(L, 3, LUA_TFUNCTION);
	if (_tasks.registry() == nullptr) {
		lua_pushnil(L);
		lua_pushliteral(L, "no line editor");
		return 2;
	}
	record* found = nullptr;
	for (const std::unique_ptr<record>& each : _records)
		if (each->name == std::string_view{name, n})
			found = each.get();
	if (found == nullptr) {
		found = _records.emplace_back(std::make_unique<record>()).get();
		found->owner = this;
		found->name.assign(name, n);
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
				{"superseded", req_superseded},
				{"command_kind", req_command_kind},
				{"span", req_span},
				{"virtual_text", req_virtual_text},
				{"overlay", req_overlay},
			};
			lua_createtable(L, 0, static_cast<int>(sizeof kMethods / sizeof kMethods[0]));
			for (const luaL_Reg& m : kMethods) {
				lua_pushlightuserdata(L, &_tasks);
				lua_pushcclosure(L, m.func, 1);
				lua_setfield(L, -2, m.name);
			}
			lua_setfield(L, -2, "__index");
		}
		lua_setmetatable(L, -2);
		found->view_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	} else {
		luaL_unref(L, LUA_REGISTRYINDEX, found->fn_ref);
	}
	lua_pushvalue(L, 3);
	found->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	found->reported = false;
	if (lua_type(L, 4) == LUA_TSTRING)
		found->file = lua_tostring(L, 4);
	found->line = static_cast<std::uint32_t>(lua_tointeger(L, 5));
	const std::int32_t rc = lesh_reactor_register(_tasks.registry(), found->name.c_str(), mask, &compute, found);
	if (rc != LESH_OK) {
		lua_pushnil(L);
		lua_pushliteral(L, "cannot register the reactor");
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

} // namespace lesh::lua
