#include "lua/api.h"

#include "runtime/abi.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstddef>
#include <cstdint>

// `lesh.api`: see api.h. Every function here raises with `luaL_error` only
// while no C++ object with a destructor is live, as bindings.cpp does.
//
// SCRATCH, NOT PER-CALL HEAP. A batch decodes into arrays held in a Lua
// userdata owned by the binding: grown when a table outgrows it, reused by
// every later call, and freed by `lua_close` (ADR-0007). Upvalue 1 of every
// function is the shell handle; upvalue 2 is the binding's own table:
//   [1] the batch userdata, [2] the copy-out buffer userdata,
//   [3] a table anchoring a number's text while a batch points at it.

namespace lesh::lua {

namespace {

enum class kind { boolean, string, value };

constexpr int kBatch = 1;
constexpr int kOut = 2;
constexpr int kAnchors = 3;

lesh_shell* shell_of(lua_State* L) {
	return static_cast<lesh_shell*>(lua_touserdata(L, lua_upvalueindex(1)));
}

const char* status_name(int32_t rc) {
	switch (rc) {
		case LESH_ERR_INVAL: return "inval";
		case LESH_ERR_TOOSMALL: return "toosmall";
		case LESH_ERR_SUPERSEDED: return "superseded";
		case LESH_ERR_RECURSION: return "recursion";
		case LESH_ERR_REFUSED: return "refused";
		case LESH_ERR_NOTFOUND: return "notfound";
		default: return "error";
	}
}

int push_failure(lua_State* L, int32_t rc) {
	lua_pushnil(L);
	lua_pushstring(L, status_name(rc));
	return 2;
}

// --- the batch scratch ---------------------------------------------------------

struct batch {
	const char** names;
	size_t* name_lens;
	const char** values;
	size_t* value_lens;
	int32_t* enables;
	int32_t* status;
};

constexpr size_t kHeader = 16;  // the capacity, padded to keep the arrays aligned
constexpr size_t kEntryBytes =
	2 * sizeof(const char*) + 2 * sizeof(size_t) + 2 * sizeof(int32_t);

batch carve(void* block) {
	auto* const base = static_cast<unsigned char*>(block);
	const size_t cap = *static_cast<size_t*>(block);
	unsigned char* at = base + kHeader;
	batch b{};
	b.names = reinterpret_cast<const char**>(at);
	at += cap * sizeof(const char*);
	b.name_lens = reinterpret_cast<size_t*>(at);
	at += cap * sizeof(size_t);
	b.values = reinterpret_cast<const char**>(at);
	at += cap * sizeof(const char*);
	b.value_lens = reinterpret_cast<size_t*>(at);
	at += cap * sizeof(size_t);
	b.enables = reinterpret_cast<int32_t*>(at);
	at += cap * sizeof(int32_t);
	b.status = reinterpret_cast<int32_t*>(at);
	return b;
}

// Room for `n` entries, growing (doubling, at least 64) only past the current
// capacity. Nothing in the old block needs keeping: a batch fills it afresh.
batch room(lua_State* L, size_t n) {
	lua_rawgeti(L, lua_upvalueindex(2), kBatch);
	void* block = lua_touserdata(L, -1);
	lua_pop(L, 1);  // the binding's table keeps it alive
	const size_t cap = block == nullptr ? 0 : *static_cast<size_t*>(block);
	if (block == nullptr || cap < n) {
		size_t want = cap * 2 < 64 ? 64 : cap * 2;
		if (want < n)
			want = n;
		block = lua_newuserdata(L, kHeader + want * kEntryBytes);
		*static_cast<size_t*>(block) = want;
		lua_rawseti(L, lua_upvalueindex(2), kBatch);
	}
	return carve(block);
}

// Pass one over the map at index 1: every name a string and every value of
// the right kind, so a wrong type raises before anything crosses. Returns the
// entry count.
size_t check_map(lua_State* L, const char* who, kind k) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.%s: expected a table, not %s", who, luaL_typename(L, 1));
	size_t n = 0;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		if (lua_type(L, -2) != LUA_TSTRING)
			luaL_error(L, "lesh.api.%s: names must be strings, not %s", who, luaL_typename(L, -2));
		const int t = lua_type(L, -1);
		const bool ok = k == kind::boolean
		                    ? t == LUA_TBOOLEAN
		                    : t == LUA_TSTRING || (t == LUA_TBOOLEAN && lua_toboolean(L, -1) == 0)
		                          || (k == kind::value && t == LUA_TNUMBER);
		if (!ok)
			luaL_error(L, "lesh.api.%s: %s: bad value type %s", who, lua_tostring(L, -2),
			           luaL_typename(L, -1));
		++n;
		lua_pop(L, 1);
	}
	return n;
}

// Pass two: borrowed views of the map's own strings. A number's text is made
// here and anchored at stack index `anchors` until the verb returns. Returns
// how many were anchored.
int fill(lua_State* L, const batch& b, kind k, int anchors) {
	size_t i = 0;
	int anchored = 0;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		b.names[i] = lua_tolstring(L, -2, &b.name_lens[i]);
		const int t = lua_type(L, -1);
		if (k == kind::boolean) {
			b.enables[i] = lua_toboolean(L, -1) != 0 ? 1 : 0;
		} else if (t == LUA_TSTRING) {
			b.values[i] = lua_tolstring(L, -1, &b.value_lens[i]);
		} else if (t == LUA_TBOOLEAN) {
			b.values[i] = nullptr;
		} else {
			// A copy, converted in place - never the value slot `lua_next` reads.
			lua_pushvalue(L, -1);
			b.values[i] = lua_tolstring(L, -1, &b.value_lens[i]);
			lua_rawseti(L, anchors, ++anchored);
		}
		++i;
		lua_pop(L, 1);
	}
	return anchored;
}

// After a batch: drops the anchors and pushes `failed`, and on failure a table
// of name -> status name, walking the map again in the order `fill` did.
int settle(lua_State* L, const char* who, const batch& b, int32_t failed, int anchors,
           int anchored) {
	for (int j = 1; j <= anchored; ++j) {
		lua_pushnil(L);
		lua_rawseti(L, anchors, j);
	}
	if (failed == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.%s: invalid argument", who);
	lua_pushinteger(L, failed);
	if (failed == 0)
		return 1;
	lua_newtable(L);
	const int failures = lua_gettop(L);
	size_t i = 0;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		lua_pop(L, 1);
		if (b.status[i] != LESH_OK) {
			lua_pushvalue(L, -1);
			lua_pushstring(L, status_name(b.status[i]));
			lua_rawset(L, failures);
		}
		++i;
	}
	return 2;
}

// Arguments 2 and 3: the origin's file and line, or absent.
const lesh_origin* origin_of(lua_State* L, lesh_origin& out) {
	if (lua_type(L, 2) != LUA_TSTRING)
		return nullptr;
	out.file = lua_tolstring(L, 2, &out.file_len);
	out.line = static_cast<uint32_t>(lua_tointeger(L, 3));
	return &out;
}

using text_setter = int32_t (*)(lesh_shell*, const char* const*, const size_t*, const char* const*,
                                const size_t*, size_t, const lesh_origin*, int32_t*);

int text_batch(lua_State* L, const char* who, kind k, text_setter verb) {
	lua_settop(L, 3);
	const size_t n = check_map(L, who, k);
	const batch b = room(L, n);
	lua_rawgeti(L, lua_upvalueindex(2), kAnchors);
	const int anchors = lua_gettop(L);
	const int anchored = fill(L, b, k, anchors);
	lesh_origin where{};
	const int32_t failed = verb(shell_of(L), b.names, b.name_lens, b.values, b.value_lens, n,
	                            origin_of(L, where), b.status);
	return settle(L, who, b, failed, anchors, anchored);
}

// --- copy-out getters ----------------------------------------------------------

using getter = int32_t (*)(lesh_shell*, const char*, size_t, char*, size_t, size_t*);

// The out buffer: a userdata of [capacity][bytes], grown on LESH_ERR_TOOSMALL so
// the retry is inside and never reaches Lua.
char* out_buffer(lua_State* L, size_t need, size_t& capacity) {
	lua_rawgeti(L, lua_upvalueindex(2), kOut);
	void* block = lua_touserdata(L, -1);
	lua_pop(L, 1);
	capacity = block == nullptr ? 0 : *static_cast<size_t*>(block);
	if (block == nullptr || capacity < need) {
		capacity = need < 256 ? 256 : need;
		block = lua_newuserdata(L, kHeader + capacity);
		*static_cast<size_t*>(block) = capacity;
		lua_rawseti(L, lua_upvalueindex(2), kOut);
	}
	return static_cast<char*>(block) + kHeader;
}

const char* check_name(lua_State* L, const char* who, size_t& length) {
	if (lua_type(L, 1) != LUA_TSTRING)
		luaL_error(L, "lesh.api.%s: name must be a string, not %s", who, luaL_typename(L, 1));
	return lua_tolstring(L, 1, &length);
}

int get_text(lua_State* L, const char* who, getter verb) {
	size_t name_len = 0;
	const char* const name = check_name(L, who, name_len);
	size_t capacity = 0;
	char* out = out_buffer(L, 0, capacity);
	size_t length = 0;
	int32_t rc = verb(shell_of(L), name, name_len, out, capacity, &length);
	if (rc == LESH_ERR_TOOSMALL) {
		out = out_buffer(L, length, capacity);
		rc = verb(shell_of(L), name, name_len, out, capacity, &length);
	}
	if (rc == LESH_OK) {
		lua_pushlstring(L, out, length);
		return 1;
	}
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.%s: invalid argument", who);
	return push_failure(L, rc);
}

// --- the verbs -----------------------------------------------------------------

int api_option_get(lua_State* L) {
	size_t name_len = 0;
	const char* const name = check_name(L, "option_get", name_len);
	int32_t on = 0;
	const int32_t rc = lesh_option_get(shell_of(L), name, name_len, &on);
	if (rc == LESH_OK) {
		lua_pushboolean(L, on);
		return 1;
	}
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.option_get: invalid argument");
	return push_failure(L, rc);
}

int api_option_set(lua_State* L) {
	lua_settop(L, 3);
	const size_t n = check_map(L, "option_set", kind::boolean);
	const batch b = room(L, n);
	(void)fill(L, b, kind::boolean, 0);
	lesh_origin where{};
	const int32_t failed = lesh_option_set(shell_of(L), b.names, b.name_lens, b.enables, n,
	                                       origin_of(L, where), b.status);
	return settle(L, "option_set", b, failed, 0, 0);
}

int api_option_name(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER || lua_tonumber(L, 1) < 0)
		luaL_error(L, "lesh.api.option_name: index must be a non-negative number");
	const auto index = static_cast<size_t>(lua_tointeger(L, 1));
	size_t capacity = 0;
	char* const out = out_buffer(L, 0, capacity);
	size_t length = 0;
	const int32_t rc = lesh_option_name(shell_of(L), index, out, capacity, &length);
	if (rc == LESH_OK) {
		lua_pushlstring(L, out, length);
		return 1;
	}
	return push_failure(L, rc);
}

int api_var_get(lua_State* L) { return get_text(L, "var_get", &lesh_var_get); }
int api_env_get(lua_State* L) { return get_text(L, "env_get", &lesh_env_get); }
int api_alias_get(lua_State* L) { return get_text(L, "alias_get", &lesh_alias_get); }
int api_var_set(lua_State* L) { return text_batch(L, "var_set", kind::value, &lesh_var_set); }
int api_env_set(lua_State* L) { return text_batch(L, "env_set", kind::value, &lesh_env_set); }
int api_alias_set(lua_State* L) { return text_batch(L, "alias_set", kind::string, &lesh_alias_set); }

int api_report(lua_State* L) {
	if (lua_type(L, 1) != LUA_TSTRING)
		luaL_error(L, "lesh.api.report: text must be a string, not %s", luaL_typename(L, 1));
	size_t length = 0;
	const char* const text = lua_tolstring(L, 1, &length);
	(void)lesh_report(shell_of(L), text, length);
	return 0;
}

constexpr luaL_Reg kVerbs[] = {
	{"option_get", api_option_get}, {"option_set", api_option_set},
	{"option_name", api_option_name}, {"var_get", api_var_get},
	{"var_set", api_var_set},         {"env_get", api_env_get},
	{"env_set", api_env_set},         {"alias_get", api_alias_get},
	{"alias_set", api_alias_set},     {"report", api_report},
};

} // namespace

void push_api(lua_State* L, lesh_shell* shell) {
	lua_createtable(L, 0, static_cast<int>(sizeof kVerbs / sizeof kVerbs[0]));
	const int api = lua_gettop(L);
	// The binding's own table, shared by every verb as upvalue 2.
	lua_createtable(L, 3, 0);
	lua_newtable(L);
	lua_rawseti(L, -2, kAnchors);
	const int own = lua_gettop(L);
	for (const luaL_Reg& verb : kVerbs) {
		lua_pushlightuserdata(L, shell);
		lua_pushvalue(L, own);
		lua_pushcclosure(L, verb.func, 2);
		lua_setfield(L, api, verb.name);
	}
	lua_pop(L, 1);
}

} // namespace lesh::lua
