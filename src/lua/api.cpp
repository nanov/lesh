#include "lua/api.h"
#include "lua/builtin_input.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include "leshper/abi.h"
#include "leshtl/clock.h"
#include "leshper/banner.h"
#include "leshper/chrome_setting.h"
#include "leshper/color_math.h"
#include "leshper/registry.h"
#include "leshper/theme.h"
#include "leshper/theme_spec.h"
#include "leshper/style_grammar.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "lua/lazy.h"
#include "lua/protected.h"
#include "lua/providers.h"
#include "lua/push_value.h"
#include "lua/run.h"
#include "lua/timers.h"
#include "lua/jobs.h"
#include "lua/reactors.h"
#include "lua/reload.h"
#include "lua/runtime.h"
#include "lua/spec_compile.h"
#include "lua/themes.h"
#include "runtime/abi.h"
#include "runtime/alias_packs.h"
#include "runtime/shell_state.h"

#include <chrono>
#include <optional>
#include <string_view>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
}

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <cstdio>
#include <unistd.h>

// `lesh.api`: see api.h. Every function here is ADR-0019's three phases
// (lua/protected.h, #361): read and check its arguments, call a C ABI verb or a
// `noexcept` helper that raises nothing, then push or raise from the status -
// with no C++ object that has a destructor alive whenever it can raise.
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
constexpr int kKeyBatch = 4;

lesh_shell* shell_of(lua_State* L) {
	return static_cast<lesh_shell*>(lua_touserdata(L, lua_upvalueindex(1)));
}

// A dry run's counts (#277, check.h), or null outside `leshper lua check`.
// Upvalue 3 is the key bindings, which carry them.
check_counts* check_of(lua_State* L) {
	return static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(3)))->check();
}

// The journal of a reload (#277) or of a plugin's load (#540, reload.h), or null.
journal* journal_of(lua_State* L) {
	return static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(3)))->reload_journal();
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
using text_getter = int32_t (*)(lesh_shell*, const char*, size_t, char*, size_t, size_t*);

// --- a reload's undo for the shell's tables (#277, reload.h) -------------------
//
// Each records, before a batch crosses, what every name in it holds now, and
// the undo writes that back through the same verbs. Called only while a reload
// runs, and returns before the batch can raise.

bool read_text(text_getter verb, lesh_shell* shell, const char* name, size_t name_len,
               tl::small_string& out) {
	size_t length = 0;
	char small[256];
	int32_t rc = verb(shell, name, name_len, small, sizeof small, &length);
	if (rc == LESH_OK) {
		out.assign(small, length);
		return true;
	}
	if (rc != LESH_ERR_TOOSMALL)
		return false;
	out.resize(length);
	rc = verb(shell, name, name_len, out.data(), out.size(), &length);
	return rc == LESH_OK;
}

void remember_options(journal& j, lesh_shell* shell, const batch& b, size_t n) {
	struct was {
		tl::small_string name;
		int32_t on;
		bool wrote;
	};
	tl::vector<was> saved;
	saved.reserve(n);
	for (size_t i = 0; i < n; ++i) {
		int32_t on = 0;
		if (lesh_option_get(shell, b.names[i], b.name_lens[i], &on) == LESH_OK)
			saved.push_back(was{tl::small_string{b.names[i], b.name_lens[i]}, on, b.enables[i] != 0});
	}
	j.add([shell, saved = std::move(saved)](bool guarded) {
		bool all = true;
		for (std::size_t i = saved.size(); i-- != 0;) {
			const was& one = saved[i];
			const char* name = one.name.data();
			const size_t length = one.name.size();
			int32_t now = 0;
			if (guarded && (lesh_option_get(shell, name, length, &now) != LESH_OK || (now != 0) != one.wrote)) {
				all = false;
				continue;
			}
			int32_t status = LESH_OK;
			(void)lesh_option_set(shell, &name, &length, &one.on, 1, nullptr, &status);
		}
		return all;
	});
}

struct text_before {
	tl::small_string name;
	tl::small_string value;
	bool had = false;
	bool exported = false;
	// An Array (#283, #312): the verbs read it as its joined text, so it
	// is put aside whole and put back as an Array.
	std::optional<::lesh::runtime::shell_state::saved_value> array;
	// What the write made of it (#540), as its getter answers it.
	tl::small_string wrote;
	bool has = false;
};

tl::vector<text_before> texts_now(lesh_shell* shell, ::lesh::runtime::shell_state& state,
                                  const batch& b, size_t n, bool aliases) {
	tl::vector<text_before> saved;
	saved.resize(n);
	for (size_t i = 0; i < n; ++i) {
		text_before& one = saved[i];
		one.name.assign(b.names[i], b.name_lens[i]);
		if (!aliases && state.is_array(one.name)) {
			one.array = state.save_value(one.name);
			continue;
		}
		// An alias of a pack (#519) is not one to put back: the pack still has it.
		if (std::string_view now; aliases && state.find_alias(one.name, now) &&
		                          ::lesh::runtime::alias_packs::owns(now))
			continue;
		one.had = read_text(aliases ? &lesh_alias_get : &lesh_var_get, shell, b.names[i],
		                    b.name_lens[i], one.value);
		tl::small_string ignored;
		one.exported = !aliases && one.had
		               && read_text(&lesh_env_get, shell, b.names[i], b.name_lens[i], ignored);
	}
	return saved;
}

// Recorded once they are written: `INTEGER = "007"` reads back as 7.
void remember_texts(journal& j, lesh_shell* shell, ::lesh::runtime::shell_state& state,
                    tl::vector<text_before> saved, text_setter verb) {
	const bool aliases = verb == &lesh_alias_set;
	const bool env = verb == &lesh_env_set;
	const auto read = aliases ? &lesh_alias_get : &lesh_var_get;
	for (text_before& one : saved)
		one.has = read_text(read, shell, one.name.data(), one.name.size(), one.wrote);
	j.add([shell, &state, saved = std::move(saved), aliases, env, read](bool guarded) {
		bool all = true;
		for (std::size_t i = saved.size(); i-- != 0;) {
			const text_before& one = saved[i];
			const char* name = one.name.data();
			const size_t name_len = one.name.size();
			if (guarded) {
				tl::small_string now;
				const bool there = read_text(read, shell, name, name_len, now);
				if (there != one.has || (there && now != one.wrote)) {
					all = false;
					continue;
				}
			}
			const char* value = one.had ? one.value.data() : nullptr;
			const size_t value_len = one.value.size();
			const char* none = nullptr;
			int32_t status = LESH_OK;
			if (one.array) {
				// Unset first: it drops an export `env` added.
				(void)lesh_var_set(shell, &name, &name_len, &none, &value_len, 1, nullptr, &status);
				state.restore_value(::lesh::runtime::shell_state::saved_value{*one.array});
			} else if (aliases) {
				(void)lesh_alias_set(shell, &name, &name_len, &value, &value_len, 1, nullptr, &status);
			} else if (!one.had || !env) {
				(void)lesh_var_set(shell, &name, &name_len, &value, &value_len, 1, nullptr, &status);
			} else if (one.exported) {
				(void)lesh_env_set(shell, &name, &name_len, &value, &value_len, 1, nullptr, &status);
			} else {
				// It was a plain variable that `env` exported: unset drops the
				// export, and the value comes back unexported.
				(void)lesh_var_set(shell, &name, &name_len, &none, &value_len, 1, nullptr, &status);
				(void)lesh_var_set(shell, &name, &name_len, &value, &value_len, 1, nullptr, &status);
			}
		}
		return all;
	});
}

int text_batch(lua_State* L, const char* who, kind k, text_setter verb) {
	lua_settop(L, 3);
	const size_t n = check_map(L, who, k);
	const batch b = room(L, n);
	lua_rawgeti(L, lua_upvalueindex(2), kAnchors);
	const int anchors = lua_gettop(L);
	const int anchored = fill(L, b, k, anchors);
	lesh_origin where{};
	const lesh_origin* const origin = origin_of(L, where);
	::lesh::runtime::shell_state& state =
		static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(3)))->shell();
	journal* const j = journal_of(L);
	tl::vector<text_before> before;
	if (j != nullptr)
		before = texts_now(shell_of(L), state, b, n, verb == &lesh_alias_set);
	const int32_t failed = verb(shell_of(L), b.names, b.name_lens, b.values, b.value_lens, n, origin,
	                            b.status);
	if (j != nullptr)
		remember_texts(*j, shell_of(L), state, std::move(before), verb);
	if (check_counts* const counts = check_of(L); counts != nullptr) {
		for (size_t i = 0; i < n; ++i) {
			const std::string_view name{b.names[i], b.name_lens[i]};
			if (b.status[i] != LESH_OK)
				continue;
			if (verb == &lesh_alias_set)
				++counts->aliases;
			else if (verb == &lesh_env_set)
				++counts->env;
			else if (name.starts_with("LESH_COLOR_"))
				++counts->theme;
			else
				++counts->variables;
		}
	}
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
	if (journal* const j = journal_of(L); j != nullptr)
		remember_options(*j, shell_of(L), b, n);
	lesh_origin where{};
	const int32_t failed = lesh_option_set(shell_of(L), b.names, b.name_lens, b.enables, n,
	                                       origin_of(L, where), b.status);
	if (check_counts* const counts = check_of(L); counts != nullptr)
		for (size_t i = 0; i < n; ++i)
			counts->options += b.status[i] == LESH_OK ? 1 : 0;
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

// VARIABLE READS (#446) go to the shell's table and not through the copy-out
// verbs: one lookup, then the bytes to Lua. What the verbs still answer is an
// Array, joined, and a value too long for `push_short`.

using reader = pushed (*)(lua_State*, std::string_view);

pushed push_variable(lua_State* L, std::string_view name) {
	lesh::runtime::parameter_value value;
	if (!lesh::runtime::state_of(shell_of(L)).peek_value(name, value))
		return pushed::absent;
	return value.is_array ? pushed::no : push_short(L, value.scalar);
}

pushed push_exported(lua_State* L, std::string_view name) {
	std::string_view value;
	if (!lesh::runtime::state_of(shell_of(L)).lookup_exported(name, value))
		return pushed::absent;
	return push_short(L, value);
}

[[gnu::always_inline]]
inline int read_verb(lua_State* L, const char* who, reader read, getter verb) {
	std::size_t length = 0;
	const char* const name = check_name(L, who, length);
	switch (read(L, {name, length})) {
		case pushed::yes: return 1;
		case pushed::absent: return push_failure(L, LESH_ERR_NOTFOUND);
		case pushed::no: break;
	}
	return get_text(L, who, verb);
}

int api_var_get(lua_State* L) { return read_verb(L, "var_get", push_variable, lesh_var_get); }
int api_env_get(lua_State* L) { return read_verb(L, "env_get", push_exported, lesh_env_get); }

// `lesh.var.NAME` and `lesh.env.NAME`: the tables' `__index`, called with the
// table and the name. C functions and not Lua closures over the two verbs, which
// add 12 ns to a read of 15 to 25, and 23 in a `lesh.jit` loop, where LuaJIT
// goes on compiling around a C function and not around an interpreted one.
// MEASURED (#446).
[[gnu::always_inline]]
inline int read_index(lua_State* L, const char* which, const char* who, reader read, getter verb) {
	if (lua_type(L, 2) != LUA_TSTRING)
		luaL_error(L, "%s: variable name must be a string, not %s", which, luaL_typename(L, 2));
	std::size_t length = 0;
	const char* const name = lua_tolstring(L, 2, &length);
	switch (read(L, {name, length})) {
		case pushed::yes: return 1;
		case pushed::absent: lua_pushnil(L); return 1;
		case pushed::no: break;
	}
	lua_remove(L, 1); // the name where the verb's binding wants it
	(void)get_text(L, who, verb);
	lua_settop(L, 2); // the value, or nil, and no status name
	return 1;
}

int var_index(lua_State* L) {
	return read_index(L, "lesh.var", "var_get", push_variable, lesh_var_get);
}
int env_index(lua_State* L) {
	return read_index(L, "lesh.env", "env_get", push_exported, lesh_env_get);
}

int api_alias_get(lua_State* L) { return get_text(L, "alias_get", &lesh_alias_get); }
int api_var_set(lua_State* L) { return text_batch(L, "var_set", kind::value, &lesh_var_set); }
int api_env_set(lua_State* L) { return text_batch(L, "env_set", kind::value, &lesh_env_set); }
int api_alias_set(lua_State* L) { return text_batch(L, "alias_set", kind::string, &lesh_alias_set); }

int api_report(lua_State* L) {
	if (lua_type(L, 1) != LUA_TSTRING)
		luaL_error(L, "lesh.api.report: text must be a string, not %s", luaL_typename(L, 1));
	size_t length = 0;
	const char* const text = lua_tolstring(L, 1, &length);
	if (check_counts* const counts = check_of(L); counts != nullptr) {
		counts->warnings.emplace_back(text, length);
		return 0;
	}
	if (journal* const j = journal_of(L); j != nullptr)
		if (journal* const reload = j->reload(); reload != nullptr)
			++reload->warnings;
	(void)lesh_report(shell_of(L), text, length);
	return 0;
}

// --- the editor's verbs (#259) ---------------------------------------------------
//
// Upvalue 3 of every function is the `key_bindings`, which carries the editor's
// registry: null in a runtime with no editor attached, where these answer
// `nil, "notfound"` rather than pretending a binding landed somewhere.

key_bindings& bindings_of(lua_State* L) {
	return *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(3)));
}

lesh_registry* registry_of(lua_State* L) { return bindings_of(L).registry(); }

int push_id(lua_State* L, int32_t rc, uint32_t id, const char* who) {
	if (rc == LESH_OK) {
		lua_pushinteger(L, static_cast<lua_Integer>(id));
		return 1;
	}
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.%s: invalid argument", who);
	return push_failure(L, rc);
}

int api_key_lookup(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "key_lookup", n);
	uint32_t code = 0;
	return push_id(L, lesh_key_lookup(name, n, &code), code, "key_lookup");
}

using name_at = int32_t (*)(lesh_registry*, size_t, char*, size_t, size_t*);

int nth_name(lua_State* L, const char* who, name_at verb, bool needs_registry) {
	if (lua_type(L, 1) != LUA_TNUMBER || lua_tonumber(L, 1) < 0)
		luaL_error(L, "lesh.api.%s: index must be a non-negative number", who);
	lesh_registry* const reg = registry_of(L);
	if (needs_registry && reg == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	const auto index = static_cast<size_t>(lua_tointeger(L, 1));
	size_t capacity = 0;
	char* out = out_buffer(L, 0, capacity);
	size_t length = 0;
	int32_t rc = verb(reg, index, out, capacity, &length);
	if (rc == LESH_ERR_TOOSMALL) {
		out = out_buffer(L, length, capacity);
		rc = verb(reg, index, out, capacity, &length);
	}
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushlstring(L, out, length);
	return 1;
}

int32_t key_name_verb(lesh_registry*, size_t index, char* out, size_t capacity, size_t* length) {
	return lesh_key_name(index, out, capacity, length);
}

int api_key_name(lua_State* L) { return nth_name(L, "key_name", &key_name_verb, false); }
int api_action_name(lua_State* L) { return nth_name(L, "action_name", &lesh_action_name, true); }
int32_t source_name_verb(lesh_registry*, size_t index, char* out, size_t capacity, size_t* length) {
	const std::string_view name = source_name(index);
	*length = name.size();
	if (name.empty())
		return LESH_ERR_NOTFOUND;
	if (name.size() > capacity)
		return LESH_ERR_TOOSMALL;
	std::memcpy(out, name.data(), name.size());
	return LESH_OK;
}
int api_complete_source_name(lua_State* L) {
	return nth_name(L, "complete_source_name", &source_name_verb, false);
}
int api_keymap_name(lua_State* L) { return nth_name(L, "keymap_name", &lesh_keymap_name, true); }

using id_of = int32_t (*)(lesh_registry*, const char*, size_t, uint32_t*);

int id_lookup(lua_State* L, const char* who, id_of verb) {
	size_t n = 0;
	const char* const name = check_name(L, who, n);
	lesh_registry* const reg = registry_of(L);
	if (reg == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	uint32_t id = 0;
	return push_id(L, verb(reg, name, n, &id), id, who);
}

int api_action_id(lua_State* L) { return id_lookup(L, "action_id", &lesh_action_id); }
int api_keymap_id(lua_State* L) { return id_lookup(L, "keymap_id", &lesh_keymap_id); }

// A key bound in a keymap that a load may have made, by somebody else (#540).
void touch_keymap(key_bindings& kb, lesh_registry* reg, uint32_t map, const journal* j) {
	char name[128];
	size_t length = 0;
	for (size_t i = 0;; ++i) {
		const int32_t rc = lesh_keymap_name(reg, i, name, sizeof name, &length);
		if (rc == LESH_ERR_NOTFOUND || rc == LESH_ERR_INVAL)
			return;
		uint32_t id = 0;
		if (rc == LESH_OK && lesh_keymap_id(reg, name, length, &id) == LESH_OK && id == map) {
			kb.keymap_used(std::string_view{name, length}, j);
			return;
		}
	}
}

int api_keymap_create(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "keymap_create", n);
	const auto copy_of = static_cast<uint32_t>(luaL_optinteger(L, 2, 0));
	lesh_registry* const reg = registry_of(L);
	if (reg == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	uint32_t id = 0;
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->keymaps;
	if (journal* const j = journal_of(L); j != nullptr)
		remember_keymap(*j, bindings_of(L), std::string_view{name, n});
	else if (bindings_of(L).attached_journal() != nullptr)
		(void)bindings_of(L).touched(key_bindings::touch::keymap, std::string_view{name, n});
	return push_id(L, lesh_keymap_create(reg, name, n, copy_of, &id), id, "keymap_create");
}

// The key batch's scratch, one userdata grown only past its size: a header of
// two capacities, then per entry a count, a keymap, an action and a status,
// then the codes.
struct key_batch {
	size_t* counts;
	uint32_t* keymaps;
	uint32_t* actions;
	int32_t* status;
	uint32_t* keys;
};

key_batch key_room(lua_State* L, size_t entries, size_t codes) {
	lua_rawgeti(L, lua_upvalueindex(2), kKeyBatch);
	void* block = lua_touserdata(L, -1);
	lua_pop(L, 1);
	size_t cap_entries = block == nullptr ? 0 : static_cast<size_t*>(block)[0];
	size_t cap_codes = block == nullptr ? 0 : static_cast<size_t*>(block)[1];
	if (block == nullptr || cap_entries < entries || cap_codes < codes) {
		cap_entries = entries < 64 ? 64 : entries;
		cap_codes = codes < 128 ? 128 : codes;
		const size_t bytes =
			kHeader + cap_entries * (sizeof(size_t) + 2 * sizeof(uint32_t) + sizeof(int32_t))
			+ cap_codes * sizeof(uint32_t);
		block = lua_newuserdata(L, bytes);
		static_cast<size_t*>(block)[0] = cap_entries;
		static_cast<size_t*>(block)[1] = cap_codes;
		lua_rawseti(L, lua_upvalueindex(2), kKeyBatch);
	}
	unsigned char* at = static_cast<unsigned char*>(block) + kHeader;
	key_batch b{};
	b.counts = reinterpret_cast<size_t*>(at);
	at += cap_entries * sizeof(size_t);
	b.keymaps = reinterpret_cast<uint32_t*>(at);
	at += cap_entries * sizeof(uint32_t);
	b.actions = reinterpret_cast<uint32_t*>(at);
	at += cap_entries * sizeof(uint32_t);
	b.status = reinterpret_cast<int32_t*>(at);
	at += cap_entries * sizeof(int32_t);
	b.keys = reinterpret_cast<uint32_t*>(at);
	return b;
}

// `keymap_bind(flat)`: one list of `keymap, action, n, key1..keyn` per entry,
// integers only, action 0 unbinding. Answers `failed`, and when it is not zero
// a table from each failing entry's number (1-based) to its status name.
int api_keymap_bind(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.keymap_bind: expected a table, not %s", luaL_typename(L, 1));
	const auto total = static_cast<size_t>(lua_objlen(L, 1));
	// Pass one: the shape, so a malformed list raises before anything crosses.
	size_t entries = 0;
	size_t codes = 0;
	for (size_t at = 1; at <= total;) {
		for (size_t k = 0; k < 3; ++k) {
			lua_rawgeti(L, 1, static_cast<int>(at + k));
			const bool number = lua_type(L, -1) == LUA_TNUMBER;
			lua_pop(L, 1);
			if (!number)
				luaL_error(L, "lesh.api.keymap_bind: entry %d: integers expected",
				           static_cast<int>(entries + 1));
		}
		// A COUNT IS A WHOLE NUMBER THE LIST HOLDS (#313): a negative one cast to
		// size_t wrapped `at + 2 + n` past this check and pass two wrote keys
		// beyond the block sized from `codes`.
		lua_rawgeti(L, 1, static_cast<int>(at + 2));
		const lua_Number count = lua_tonumber(L, -1);
		lua_pop(L, 1);
		if (!(count >= 0 && count <= static_cast<lua_Number>(total - (at + 2))))
			luaL_error(L, "lesh.api.keymap_bind: entry %d: short of keys", static_cast<int>(entries + 1));
		const auto n = static_cast<size_t>(count);
		if (static_cast<lua_Number>(n) != count)
			luaL_error(L, "lesh.api.keymap_bind: entry %d: integers expected",
			           static_cast<int>(entries + 1));
		codes += n;
		at += 3 + n;
		++entries;
	}
	lesh_registry* const reg = registry_of(L);
	if (reg == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	const key_batch b = key_room(L, entries, codes);
	size_t at = 1;
	size_t code_at = 0;
	for (size_t i = 0; i < entries; ++i) {
		lua_rawgeti(L, 1, static_cast<int>(at));
		lua_rawgeti(L, 1, static_cast<int>(at + 1));
		lua_rawgeti(L, 1, static_cast<int>(at + 2));
		b.keymaps[i] = static_cast<uint32_t>(lua_tointeger(L, -3));
		b.actions[i] = static_cast<uint32_t>(lua_tointeger(L, -2));
		b.counts[i] = static_cast<size_t>(lua_tointeger(L, -1));
		lua_pop(L, 3);
		for (size_t k = 0; k < b.counts[i]; ++k) {
			lua_rawgeti(L, 1, static_cast<int>(at + 3 + k));
			b.keys[code_at++] = static_cast<uint32_t>(lua_tonumber(L, -1));
			lua_pop(L, 1);
		}
		at += 3 + b.counts[i];
	}
	// Arguments 2 and 3, the statement's file and line, travel with every entry
	// (#277): the shell interns the file, as it does for a variable's origin.
	std::uint64_t origin = LESH_ORIGIN_BY_HAND;
	if (lua_type(L, 2) == LUA_TSTRING) {
		size_t file_len = 0;
		const char* const file = lua_tolstring(L, 2, &file_len);
		const auto where = bindings_of(L).shell().make_origin(
			std::string_view{file, file_len}, static_cast<uint32_t>(lua_tointeger(L, 3)));
		if (where.file != 0)
			origin = (std::uint64_t{where.file} << 32) | where.line;
	}
	if (key_bindings& kb = bindings_of(L); kb.attached_journal() != nullptr) {
		journal* const j = kb.reload_journal();
		for (size_t i = 0, from = 0; i < entries; from += b.counts[i], ++i) {
			kb.log_key(b.keymaps[i], b.keys + from, b.counts[i]);
			if (j != nullptr)
				remember_key(*j, reg, b.keymaps[i], b.keys + from, b.counts[i], b.actions[i]);
			if (kb.has_touches())
				touch_keymap(kb, reg, b.keymaps[i], j);
		}
	}
	const int32_t failed = lesh_keymap_bind_from(reg, b.keymaps, b.keys, b.counts, b.actions,
	                                             entries, origin, b.status);
	if (failed == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.keymap_bind: invalid argument");
	if (check_counts* const counts = check_of(L); counts != nullptr)
		counts->keys += entries - static_cast<size_t>(failed);
	lua_pushinteger(L, failed);
	if (failed == 0)
		return 1;
	lua_newtable(L);
	for (size_t i = 0; i < entries; ++i)
		if (b.status[i] != LESH_OK) {
			lua_pushstring(L, status_name(b.status[i]));
			lua_rawseti(L, -2, static_cast<int>(i + 1));
		}
	return 2;
}

// Pushes an origin tag's file and line onto `t` as `file` and `line`, or
// nothing for a tag of 0.
void set_origin_fields(lua_State* L, int t, ::lesh::runtime::shell_state& shell, std::uint64_t tag) {
	const ::lesh::runtime::binding_origin where{static_cast<uint32_t>(tag >> 32),
	                                            static_cast<uint32_t>(tag & 0xFFFFFFFFu)};
	const std::string_view file = shell.origin_file(where);
	if (file.empty())
		return;
	lua_pushlstring(L, file.data(), file.size());
	lua_setfield(L, t, "file");
	lua_pushinteger(L, where.line);
	lua_setfield(L, t, "line");
}

bool keymap_known(lua_State* L, lesh_registry* reg, uint32_t map) {
	for (size_t i = 0;; ++i) {
		size_t capacity = 0;
		char* out = out_buffer(L, 0, capacity);
		size_t length = 0;
		int32_t rc = lesh_keymap_name(reg, i, out, capacity, &length);
		if (rc == LESH_ERR_TOOSMALL) {
			out = out_buffer(L, length, capacity);
			rc = lesh_keymap_name(reg, i, out, capacity, &length);
		}
		if (rc != LESH_OK)
			return false;
		uint32_t id = 0;
		if (lesh_keymap_id(reg, out, length, &id) == LESH_OK && id == map)
			return true;
	}
}

// `keymap_list(map) -> { { key, action, file, line }, ... }` in table order
// (#277), or `nil, "notfound"` for an unknown keymap or no editor. `key` is
// the binding in `bind`'s notation; `file` and `line` only on a binding a Lua
// statement made.
int api_keymap_list(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "lesh.api.keymap_list: keymap must be an id, not %s", luaL_typename(L, 1));
	lesh_registry* const reg = registry_of(L);
	if (reg == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	const auto map = static_cast<uint32_t>(lua_tointeger(L, 1));
	lua_newtable(L);
	const int list = lua_gettop(L);
	size_t index = 0;
	for (;; ++index) {
		size_t capacity = 0;
		char* out = out_buffer(L, 0, capacity);
		size_t keys_len = 0;
		size_t action_len = 0;
		std::uint64_t origin = 0;
		// The two strings share the one out buffer: keys first, the action after.
		int32_t rc = lesh_keymap_entry(reg, map, index, out, capacity, &keys_len, nullptr, 0,
		                               &action_len, &origin);
		if (rc == LESH_ERR_NOTFOUND)
			break;
		if (keys_len + action_len > capacity)
			out = out_buffer(L, keys_len + action_len, capacity);
		rc = lesh_keymap_entry(reg, map, index, out, keys_len, &keys_len, out + keys_len,
		                       capacity - keys_len, &action_len, &origin);
		if (rc != LESH_OK)
			return push_failure(L, rc);
		lua_createtable(L, 0, 4);
		lua_pushlstring(L, out, keys_len);
		lua_setfield(L, -2, "key");
		lua_pushlstring(L, out + keys_len, action_len);
		lua_setfield(L, -2, "action");
		set_origin_fields(L, lua_gettop(L), bindings_of(L).shell(), origin);
		lua_rawseti(L, list, static_cast<int>(index + 1));
	}
	// An empty keymap and an unknown one both end at index 0: ask which, by
	// walking the names for one whose id this is.
	if (index == 0 && !keymap_known(L, reg, map))
		return push_failure(L, LESH_ERR_NOTFOUND);
	return 1;
}

// `action_origin(name) -> file, line`, for a Lua action, or nothing (#277).
int api_action_origin(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "action_origin", n);
	std::string_view file;
	uint32_t line = 0;
	if (!bindings_of(L).action_origin(std::string_view{name, n}, file, line) || file.empty())
		return 0;
	lua_pushlstring(L, file.data(), file.size());
	lua_pushinteger(L, line);
	return 2;
}

// --- The completion settings (#371) -----------------------------------------
//
// `complete_set(map)` -> nil, or the first bad key and why: "name" (no such
// setting), "type" (neither a string nor a boolean) or "value" (one the
// setting does not take). NOTHING APPLIES unless every entry checks, so a typo
// in one field leaves the others as they were. One crossing per table.
//
// THE THREE PHASES (#361). Phase 1 reads the table raw (`lua_next`) and checks
// every entry with the pure `lesh_complete_setting_check`; no C++ object is
// alive. Phase 2 writes each entry through `lesh_complete_setting_set`, which
// cannot raise, after remembering the old values for a reload's rollback.
// Phase 3 pushes nil. The prelude raises from the answer, with the caller's
// file:line. No registry (a script, or `lesh --check`) checks and applies
// nothing: there is no completer to configure.

// A value as the verb spells it: a string's bytes, or `true`/`false`. A
// number reaches here as a string: the prelude spells the popup's numbers
// before the crossing, so `lua_next`'s key is never converted under it.
bool setting_value(lua_State* L, int index, const char*& bytes, size_t& length) {
	switch (lua_type(L, index)) {
		case LUA_TSTRING:
			bytes = lua_tolstring(L, index, &length);
			return true;
		case LUA_TBOOLEAN:
			bytes = lua_toboolean(L, index) != 0 ? "true" : "false";
			length = std::strlen(bytes);
			return true;
		default:
			return false;
	}
}

// What a reload rolls back to: every setting's value, by name, in fixed
// storage (the longest value is a `popup.row` spelling). `popup.row` comes
// after `popup.columns`, which empties it, so a restore puts a template back.
struct completion_snapshot {
	static constexpr size_t kSettings = 18;
	static constexpr size_t kLongest = 512;
	char values[kSettings][kLongest] = {};
	size_t lengths[kSettings] = {};
};

constexpr const char* kCompletionSettingNames[completion_snapshot::kSettings] = {
	"case", "fuzzy", "menu", "auto", "colors", "groups", "dirs_first", "preselect", "enter",
	"popup.columns", "popup.row", "popup.max_width", "popup.max_height", "popup.placement",
	"popup.scrollbar",
	"popup.doc.enabled", "popup.doc.max_width", "popup.doc.max_height",
};

completion_snapshot completion_now(lesh_registry* reg) {
	completion_snapshot was;
	for (size_t i = 0; i < completion_snapshot::kSettings; ++i) {
		const char* const name = kCompletionSettingNames[i];
		if (lesh_complete_setting_get(reg, name, std::strlen(name), was.values[i],
		                              completion_snapshot::kLongest, &was.lengths[i])
		    != LESH_OK)
			was.lengths[i] = 0;
	}
	return was;
}

// Recorded once the settings are written, so that a guarded undo knows what they were
// set to.
void remember_completion(journal& j, lesh_registry* reg, const completion_snapshot& was) {
	j.add([reg, was, wrote = completion_now(reg)](bool guarded) {
		const completion_snapshot now = guarded ? completion_now(reg) : wrote;
		bool all = true;
		for (size_t i = 0; i < completion_snapshot::kSettings; ++i) {
			const char* const name = kCompletionSettingNames[i];
			if (guarded && std::strncmp(now.values[i], wrote.values[i], completion_snapshot::kLongest) != 0) {
				all = false;
				continue;
			}
			if (was.lengths[i] != 0 && was.lengths[i] <= completion_snapshot::kLongest)
				(void)lesh_complete_setting_set(reg, name, std::strlen(name), was.values[i],
				                                was.lengths[i]);
		}
		return all;
	});
}

int api_complete_set(lua_State* L) {
	// Phase 1: read and check.
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.complete_set: expected a table, not %s", luaL_typename(L, 1));
	lua_settop(L, 1);
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		const char* why = nullptr;
		if (lua_type(L, -2) != LUA_TSTRING) {
			why = "name";
		} else {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			const char* value = nullptr;
			size_t value_len = 0;
			if (!setting_value(L, -1, value, value_len)) {
				why = lesh_complete_setting_check(name, name_len, "", 0) == LESH_ERR_NOTFOUND
				          ? "name"
				          : "type";
			} else {
				const int32_t rc = lesh_complete_setting_check(name, name_len, value, value_len);
				if (rc == LESH_ERR_NOTFOUND)
					why = "name";
				else if (rc != LESH_OK)
					why = "value";
			}
		}
		if (why != nullptr) {
			lua_pop(L, 1);              // the value; the key stays
			lua_pushstring(L, why);
			return 2;
		}
		lua_pop(L, 1);
	}

	// Phase 2: apply. Nothing below raises.
	lesh_registry* const reg = registry_of(L);
	if (reg != nullptr) {
		journal* const j = journal_of(L);
		completion_snapshot was;
		if (j != nullptr)
			was = completion_now(reg);
		lua_pushnil(L);
		while (lua_next(L, 1) != 0) {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			const char* value = nullptr;
			size_t value_len = 0;
			if (setting_value(L, -1, value, value_len))
				(void)lesh_complete_setting_set(reg, name, name_len, value, value_len);
			lua_pop(L, 1);
		}
		if (j != nullptr)
			remember_completion(*j, reg, was);
	}

	// Phase 3: answer.
	lua_pushnil(L);
	return 1;
}

// `complete_get(name)` -> the value (a string, or a boolean for the boolean
// settings), or nil and "name" for no such setting. Without a registry the
// defaults answer.
int api_complete_get(lua_State* L) {
	size_t name_len = 0;
	const char* const name = luaL_checklstring(L, 1, &name_len);
	char value[completion_snapshot::kLongest];
	size_t length = 0;
	int32_t rc = LESH_ERR_NOTFOUND;
	if (lesh_registry* const reg = registry_of(L); reg != nullptr)
		rc = lesh_complete_setting_get(reg, name, name_len, value, sizeof value, &length);
	else
		rc = lesh_complete_setting_default(name, name_len, value, sizeof value, &length);
	if (rc != LESH_OK || length > sizeof value) {
		lua_pushnil(L);
		lua_pushliteral(L, "name");
		return 2;
	}
	const std::string_view text{value, length};
	if (text == "true" || text == "false")
		lua_pushboolean(L, text == "true" ? 1 : 0);
	else
		lua_pushlstring(L, value, length);
	return 1;
}

// --- The terminal integration (#405) ----------------------------------------
//
// `terminal_set(map)` -> nil, or the first bad key and why: "name", "type"
// (every setting is a boolean but `notify`, which also takes a number of
// seconds) or "value" (`notify` negative, not a number or past
// `kNotifyMostSeconds`). `complete_set`'s three phases: check every entry,
// remember the settings for a reload's rollback, apply, answer. With no host
// attached it checks and applies nothing.

terminal_settings* terminal_of(lua_State* L) {
	return static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(3)))->terminal();
}

int api_terminal_set(lua_State* L) {
	// Phase 1: read and check.
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.terminal_set: expected a table, not %s", luaL_typename(L, 1));
	lua_settop(L, 1);
	terminal_settings probe;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		const char* why = nullptr;
		if (lua_type(L, -2) != LUA_TSTRING) {
			why = "name";
		} else {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			const std::string_view key{name, name_len};
			if (is_notify_setting(key)) {
				if (lua_type(L, -1) == LUA_TNUMBER) {
					const lua_Number n = lua_tonumber(L, -1);
					if (!(n >= 0 && n <= kNotifyMostSeconds))
						why = "value";
				} else if (lua_type(L, -1) != LUA_TBOOLEAN) {
					why = "type";
				}
			} else if (terminal_setting(probe, key) == nullptr) {
				why = "name";
			} else if (lua_type(L, -1) != LUA_TBOOLEAN) {
				why = "type";
			}
		}
		if (why != nullptr) {
			lua_pop(L, 1);  // the value; the key stays
			lua_pushstring(L, why);
			return 2;
		}
		lua_pop(L, 1);
	}

	// Phase 2: apply. Nothing below raises.
	if (terminal_settings* const settings = terminal_of(L); settings != nullptr) {
		journal* const j = journal_of(L);
		const terminal_settings was = *settings;
		lua_pushnil(L);
		while (lua_next(L, 1) != 0) {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			const std::string_view key{name, name_len};
			if (!is_notify_setting(key))
				*terminal_setting(*settings, key) = lua_toboolean(L, -1) != 0;
			else if (lua_type(L, -1) == LUA_TNUMBER)
				settings->notify_ms =
					static_cast<std::uint32_t>(lua_tonumber(L, -1) * 1000.0 + 0.5);
			else
				settings->notify_ms = lua_toboolean(L, -1) != 0 ? kNotifyDefaultMs : 0;
			lua_pop(L, 1);
		}
		if (j != nullptr)
			j->add([settings, was, wrote = *settings](bool guarded) {
				if (guarded && *settings != wrote)
					return false;
				*settings = was;
				return true;
			});
	}

	// Phase 3: answer.
	lua_pushnil(L);
	return 1;
}

// `terminal_get(name)` -> the boolean, or nil and "name" for no such setting.
// `notify` answers its seconds, or false when off. Without a host the
// defaults answer.
int api_terminal_get(lua_State* L) {
	size_t name_len = 0;
	const char* const name = luaL_checklstring(L, 1, &name_len);
	terminal_settings defaults;
	terminal_settings* const settings = terminal_of(L);
	if (is_notify_setting(std::string_view{name, name_len})) {
		const std::uint32_t ms = (settings != nullptr ? *settings : defaults).notify_ms;
		if (ms == 0)
			lua_pushboolean(L, 0);
		else
			lua_pushnumber(L, static_cast<lua_Number>(ms) / 1000.0);
		return 1;
	}
	const bool* const value =
		terminal_setting(settings != nullptr ? *settings : defaults, std::string_view{name, name_len});
	if (value == nullptr) {
		lua_pushnil(L);
		lua_pushliteral(L, "name");
		return 2;
	}
	lua_pushboolean(L, *value ? 1 : 0);
	return 1;
}

// --- The theme's kind glyphs (#381) ------------------------------------------
//
// `theme_kinds(map)` -> nil, or the first bad key and why ("name", "type" or
// "value"), `complete_set`'s three phases: check every entry, remember the
// table for a reload's rollback, apply, answer. `map` holds `preset` and kind
// names; a value is a string (empty restores the preset's glyph).

constexpr const char* kKindNames[] = {
	"preset", "command", "file", "directory", "executable", "symlink", "option", "variable", "branch",
};
constexpr size_t kKindEntries = sizeof kKindNames / sizeof kKindNames[0];

struct kinds_snapshot {
	static constexpr size_t kLongest = 16;
	char values[kKindEntries][kLongest] = {};
	size_t lengths[kKindEntries] = {};
};

kinds_snapshot kinds_now(lesh_registry* reg) {
	kinds_snapshot was;
	for (size_t i = 0; i < kKindEntries; ++i) {
		const char* const name = kKindNames[i];
		if (lesh_theme_kind_get(reg, name, std::strlen(name), LESH_THEME_KIND_OWN, was.values[i],
		                        kinds_snapshot::kLongest, &was.lengths[i])
		    != LESH_OK)
			was.lengths[i] = 0;
	}
	return was;
}

// Recorded once they are written, as `remember_completion`.
void remember_kinds(journal& j, lesh_registry* reg, const kinds_snapshot& was) {
	j.add([reg, was, wrote = kinds_now(reg)](bool guarded) {
		const kinds_snapshot now = guarded ? kinds_now(reg) : wrote;
		bool all = true;
		for (size_t i = 0; i < kKindEntries; ++i) {
			const char* const name = kKindNames[i];
			if (guarded && std::strncmp(now.values[i], wrote.values[i], kinds_snapshot::kLongest) != 0) {
				all = false;
				continue;
			}
			if (was.lengths[i] <= kinds_snapshot::kLongest)
				(void)lesh_theme_kind_set(reg, name, std::strlen(name), was.values[i], was.lengths[i]);
		}
		return all;
	});
}

int api_theme_kinds(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.theme_kinds: expected a table, not %s", luaL_typename(L, 1));
	lua_settop(L, 1);
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		const char* why = nullptr;
		if (lua_type(L, -2) != LUA_TSTRING) {
			why = "name";
		} else {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			if (lua_type(L, -1) != LUA_TSTRING) {
				why = lesh_theme_kind_check(name, name_len, "", 0) == LESH_ERR_NOTFOUND ? "name" : "type";
			} else {
				size_t value_len = 0;
				const char* const value = lua_tolstring(L, -1, &value_len);
				const int32_t rc = lesh_theme_kind_check(name, name_len, value, value_len);
				if (rc == LESH_ERR_NOTFOUND)
					why = "name";
				else if (rc != LESH_OK)
					why = "value";
			}
		}
		if (why != nullptr) {
			lua_pop(L, 1);
			lua_pushstring(L, why);
			return 2;
		}
		lua_pop(L, 1);
	}
	lesh_registry* const reg = registry_of(L);
	if (reg != nullptr) {
		journal* const j = journal_of(L);
		kinds_snapshot was;
		if (j != nullptr)
			was = kinds_now(reg);
		// The preset first, so an override in the same table lands over it.
		lua_getfield(L, 1, "preset");
		if (lua_type(L, -1) == LUA_TSTRING) {
			size_t value_len = 0;
			const char* const value = lua_tolstring(L, -1, &value_len);
			(void)lesh_theme_kind_set(reg, "preset", 6, value, value_len);
		}
		lua_pop(L, 1);
		lua_pushnil(L);
		while (lua_next(L, 1) != 0) {
			size_t name_len = 0;
			const char* const name = lua_tolstring(L, -2, &name_len);
			size_t value_len = 0;
			const char* const value = lua_tolstring(L, -1, &value_len);
			if (std::string_view{name, name_len} != "preset")
				(void)lesh_theme_kind_set(reg, name, name_len, value, value_len);
			lua_pop(L, 1);
		}
		if (j != nullptr)
			remember_kinds(*j, reg, was);
	}
	lua_pushnil(L);
	return 1;
}

// `theme_kinds_get()` -> `{ preset = ..., command = glyph, ... }`, the glyphs
// as drawn. Without a registry the defaults answer.
int api_theme_kinds_get(lua_State* L) {
	lesh_registry* const reg = registry_of(L);
	lua_createtable(L, 0, static_cast<int>(kKindEntries));
	for (size_t i = 0; i < kKindEntries; ++i) {
		const char* const name = kKindNames[i];
		char value[kinds_snapshot::kLongest];
		size_t length = 0;
		if (lesh_theme_kind_get(reg, name, std::strlen(name), LESH_THEME_KIND_DRAWN, value,
		                        sizeof value, &length)
		        != LESH_OK
		    || length > sizeof value)
			continue;
		lua_pushlstring(L, value, length);
		lua_setfield(L, -2, name);
	}
	return 1;
}


// --- The panels' option sets (ADR-0023 step 5, #381) -------------------------
//
// `panel_set(name, entries)` -> nil, or the index of the first bad entry and
// why: "panel" (no such panel), "action" (one the panel has no set for),
// "name" (no such option or role), "type" (a value the prelude could not
// spell) or "value" (one the option does not take). Each entry is
// `{action, option, value}` - action "" for the panel's defaults, "styles" as
// the action for a role's pen - with every value already a string; the
// prelude flattens `lesh.panels.history{...}` into this list.
//
// THE THREE PHASES (#361): check every entry with the pure checks; save the
// panel's token (ADR-0024 section 6) for a reload's undo and apply, neither
// of which raises; push nil. No registry (a script, `lesh --check`) checks
// names and values and applies nothing.

constexpr std::string_view kStylesAction = "styles";

int api_panel_set(lua_State* L) {
	size_t panel_len = 0;
	const char* const panel_name = luaL_checklstring(L, 1, &panel_len);
	luaL_checktype(L, 2, LUA_TTABLE);
	lua_settop(L, 2);
	lesh_registry* const reg = registry_of(L);
	uint32_t panel = 0;
	if (reg != nullptr && lesh_panel_id(reg, panel_name, panel_len, &panel) != LESH_OK) {
		lua_pushinteger(L, 0);
		lua_pushliteral(L, "panel");
		return 2;
	}
	const auto bad = [L](lua_Integer at, const char* why) {
		lua_pushinteger(L, at);
		lua_pushstring(L, why);
		return 2;
	};
	const auto field = [L](int index, const char*& bytes, size_t& length) {
		lua_rawgeti(L, -1, index);
		const bool ok = lua_type(L, -1) == LUA_TSTRING;
		bytes = ok ? lua_tolstring(L, -1, &length) : nullptr;
		if (!ok)
			length = 0;
		lua_pop(L, 1);   // the string stays alive: the entry table holds it
		return ok;
	};
	const lua_Integer count = static_cast<lua_Integer>(lua_objlen(L, 2));

	// Phase 1: read and check.
	for (lua_Integer i = 1; i <= count; ++i) {
		lua_rawgeti(L, 2, static_cast<int>(i));
		if (lua_type(L, -1) != LUA_TTABLE)
			return bad(i, "type");
		const char* action = nullptr;
		const char* name = nullptr;
		const char* value = nullptr;
		size_t action_len = 0, name_len = 0, value_len = 0;
		if (!field(1, action, action_len))
			return bad(i, "action");
		if (!field(2, name, name_len))
			return bad(i, "name");
		const bool spelled = field(3, value, value_len);
		lua_pop(L, 1);
		if (std::string_view{action, action_len} == kStylesAction) {
			if (!spelled)
				return bad(i, "type");
			const int32_t rc = lesh_panel_style_check(name, name_len, value, value_len);
			if (rc == LESH_ERR_NOTFOUND)
				return bad(i, "name");
			if (rc != LESH_OK)
				return bad(i, "value");
			continue;
		}
		uint32_t which = 0;
		const int32_t rc = lesh_panel_option_check(reg, panel, action, action_len, name, name_len,
		                                           spelled ? value : "", spelled ? value_len : 0, &which);
		if (rc == LESH_ERR_NOTFOUND)
			return bad(i, which == 1 ? "action" : "name");
		if (!spelled)
			return bad(i, "type");
		if (rc != LESH_OK)
			return bad(i, "value");
	}

	// Phase 2: apply. Nothing below raises.
	if (reg != nullptr) {
		uint64_t token = 0;
		if (lesh_panel_save(reg, panel, &token) == LESH_OK) {
			key_bindings& kb = bindings_of(L);
			key_bindings::touch mine;
			if (kb.attached_journal() != nullptr)
				mine = kb.touched(key_bindings::touch::panel, tl::decimal{panel}.view());
			if (journal* const j = journal_of(L); j != nullptr)
				j->add(
					[reg, token, &kb, mine](bool guarded) {
						if (guarded && !kb.untouched_since(mine))
							return false;
						(void)lesh_panel_restore(reg, token);
						return true;
					},
					[reg, token] { (void)lesh_panel_discard(reg, token); });
			else
				(void)lesh_panel_discard(reg, token);
		}
		for (lua_Integer i = 1; i <= count; ++i) {
			lua_rawgeti(L, 2, static_cast<int>(i));
			const char* action = nullptr;
			const char* name = nullptr;
			const char* value = nullptr;
			size_t action_len = 0, name_len = 0, value_len = 0;
			(void)field(1, action, action_len);
			(void)field(2, name, name_len);
			(void)field(3, value, value_len);
			if (std::string_view{action, action_len} == kStylesAction)
				(void)lesh_panel_style_set(reg, panel, name, name_len, value, value_len);
			else
				(void)lesh_panel_option_set(reg, panel, action, action_len, name, name_len, value,
				                            value_len);
			lua_pop(L, 1);
		}
	}

	// Phase 3: answer.
	lua_pushnil(L);
	return 1;
}

// `panel_get(name, action, option)` -> the value as its option spells it, or
// nil and "panel", "action" or "name". Without a registry: nil and "panel".
int api_panel_get(lua_State* L) {
	size_t panel_len = 0, action_len = 0, name_len = 0;
	const char* const panel_name = luaL_checklstring(L, 1, &panel_len);
	const char* const action = luaL_checklstring(L, 2, &action_len);
	const char* const name = luaL_checklstring(L, 3, &name_len);
	lesh_registry* const reg = registry_of(L);
	uint32_t panel = 0;
	if (reg == nullptr || lesh_panel_id(reg, panel_name, panel_len, &panel) != LESH_OK) {
		lua_pushnil(L);
		lua_pushliteral(L, "panel");
		return 2;
	}
	char value[512];   // a `row` template spelled back (#414)
	size_t length = 0;
	const int32_t rc =
		lesh_panel_option_get(reg, panel, action, action_len, name, name_len, value, sizeof value, &length);
	if (rc != LESH_OK || length > sizeof value) {
		lua_pushnil(L);
		uint32_t which = 0;
		(void)lesh_panel_option_check(reg, panel, action, action_len, "height", 6, "1", 1, &which);
		lua_pushstring(L, which == 1 ? "action" : "name");
		return 2;
	}
	lua_pushlstring(L, value, length);
	return 1;
}

// --- The word characters (#375) ----------------------------------------------
//
// `wordchars_set(text)` -> nil, or why not: "type" (not a string) or "value"
// (a NUL byte, which no `$WORDCHARS` can hold). It writes the editor's table
// through `lesh_word_chars_set`, the setter the session pushes `$WORDCHARS`
// through, and settles the shell's word-chars generation at the present one:
// a `$WORDCHARS` written before this is not pushed over it at the next
// boundary, and one written after it is (shell_state::word_chars_settled).
//
// THE THREE PHASES (#361): check the argument; write through the verb and
// settle, neither of which raises, after remembering the old table for a
// reload's rollback; push nil. The prelude raises from the answer. No registry
// (a script, or `lesh --check`) checks and applies nothing.

// What a reload rolls back to: the table as its getter spells it, and the
// generation it answered for.
struct word_chars_snapshot {
	char text[128] = {};
	size_t length = 0;
	std::uint64_t settled = 0;
};

void remember_word_chars(journal& j, lesh_registry* reg, ::lesh::runtime::shell_state& state,
                         const word_chars_snapshot& was) {
	word_chars_snapshot wrote;
	(void)lesh_word_chars_get(reg, wrote.text, sizeof wrote.text, &wrote.length);
	j.add([reg, &state, was, wrote](bool guarded) {
		word_chars_snapshot now;
		if (guarded
		    && (lesh_word_chars_get(reg, now.text, sizeof now.text, &now.length) != LESH_OK
		        || std::strncmp(now.text, wrote.text, sizeof now.text) != 0))
			return false;
		(void)lesh_word_chars_set(reg, was.text, was.length);
		state.settle_word_chars(was.settled);
		return true;
	});
}

int api_wordchars_set(lua_State* L) {
	// Phase 1: read and check.
	if (lua_type(L, 1) != LUA_TSTRING) {
		lua_pushliteral(L, "type");
		return 1;
	}
	size_t length = 0;
	const char* const chars = lua_tolstring(L, 1, &length);
	if (std::memchr(chars, '\0', length) != nullptr) {
		lua_pushliteral(L, "value");
		return 1;
	}

	// Phase 2: apply. Nothing below raises.
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->options;
	if (lesh_registry* const reg = registry_of(L); reg != nullptr) {
		::lesh::runtime::shell_state& state = bindings_of(L).shell();
		word_chars_snapshot was;
		journal* const j = journal_of(L);
		const bool known =
			j != nullptr && lesh_word_chars_get(reg, was.text, sizeof was.text, &was.length) == LESH_OK;
		was.settled = state.word_chars_settled();
		(void)lesh_word_chars_set(reg, chars, length);
		state.settle_word_chars(state.editor_settings_generation());
		if (known)
			remember_word_chars(*j, reg, state, was);
	}

	// Phase 3: answer.
	lua_pushnil(L);
	return 1;
}

// `wordchars_get()` -> the word characters the editor's table holds besides
// letters, digits and non-ASCII bytes, in byte order; zsh's default without a
// registry.
int api_wordchars_get(lua_State* L) {
	char text[128];
	size_t length = 0;
	if (lesh_word_chars_get(registry_of(L), text, sizeof text, &length) != LESH_OK)
		length = 0;
	lua_pushlstring(L, text, length);
	return 1;
}

// --- The banner ----------------------------------------------------------------
//
// `banner(as_text)`: `lesh.banner()` writes the banner to fd 1 through
// `write_banner`, the function `lesh --banner` calls; `lesh.banner.text()`
// answers the same bytes. The depth is the best fd 1 supports, from the
// shell's own TERM, COLORTERM and NO_COLOR. A dry run prints nothing.
//
// THE THREE PHASES (#361): read the argument; render into a stack buffer and
// write, neither of which raises; push.
int api_banner(lua_State* L) {
	// Phase 1: read.
	const bool as_text = lua_toboolean(L, 1) != 0;

	// Phase 2: render. Nothing below raises.
	::lesh::runtime::shell_state& state = bindings_of(L).shell();
	const auto value = [&state](std::string_view name) {
		std::string_view out;
		return state.lookup(name, out) ? out : std::string_view{};
	};
	const leshper::terminal_capabilities caps = leshper::terminal_capabilities::from_values(
		value("TERM"), value("COLORTERM"), value("NO_COLOR"));
	if (!as_text) {
		if (check_of(L) == nullptr)
			(void)leshper::write_banner(STDOUT_FILENO, caps);
		return 0;
	}
	char bytes[leshper::kBannerCapacity];
	const std::size_t length = leshper::render_banner(
		leshper::banner_depth(::isatty(STDOUT_FILENO) == 1, caps), bytes, sizeof bytes);

	// Phase 3: answer.
	lua_pushlstring(L, bytes, length);
	return 1;
}

// `style_check(map)`: nil when every value is a style the theme's grammar
// accepts, else the first key (in `next` order) whose value is not.
int api_style_check(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.style_check: expected a table, not %s", luaL_typename(L, 1));
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		size_t n = 0;
		const char* const spec = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &n) : nullptr;
		lua_pop(L, 1);
		if (spec == nullptr || lesh_style_check(spec, n) != LESH_OK)
			return 1;   // the key, left on the stack by lua_next
	}
	lua_pushnil(L);
	return 1;
}

// --- UI styling (#381 follow-up) ---------------------------------------------

// `LESH_COLOR_` + the role, as the loop derives it: `ui.float.bg` is
// `LESH_COLOR_UI_FLOAT_BG`.
void color_variable_of(std::string_view role, lesh::tl::small_string& out) {
	out.assign("LESH_COLOR_");
	for (const char c : role) {
		const bool lower = c >= 'a' && c <= 'z';
		const bool digit = c >= '0' && c <= '9';
		out.push_back(lower ? static_cast<char>(c - 'a' + 'A') : digit ? c : '_');
	}
}

// The spec a role has as things stand: `pending` (the map being set) first,
// else its `LESH_COLOR_*` variable. False when neither says anything.
bool spec_of(lua_State* L, int pending, ::lesh::runtime::shell_state& state, std::string_view role,
             std::string_view& out) {
	lua_pushlstring(L, role.data(), role.size());
	lua_rawget(L, pending);
	if (lua_type(L, -1) == LUA_TSTRING) {
		size_t n = 0;
		const char* const text = lua_tolstring(L, -1, &n);
		out = {text, n};
		lua_pop(L, 1);   // the map keeps the string alive
		return true;
	}
	lua_pop(L, 1);
	lesh::tl::small_string name;
	color_variable_of(role, name);
	return state.lookup(name, out);
}

// Whether following `role`'s references (and links) comes back to `target`.
bool reaches(lua_State* L, int pending, ::lesh::runtime::shell_state& state, std::string_view role,
             std::string_view target, int depth) {
	if (depth > 32)
		return true;
	std::string_view spec;
	if (!spec_of(L, pending, state, role, spec)) {
		// No spec: the role wears its link.
		const std::string_view link = leshper::find_theme_alias(role);
		if (link.empty())
			return false;
		return link == target || reaches(L, pending, state, link, target, depth + 1);
	}
	const leshper::theme_spec_parse parsed = leshper::parse_theme_spec(spec);
	if (!parsed.ok)
		return false;
	bool found = false;
	for (const std::string_view expr : {parsed.fg_expr, parsed.bg_expr}) {
		leshper::for_each_color_reference(expr, [&](std::string_view ref) {
			if (!found)
				found = ref == target || reaches(L, pending, state, ref, target, depth + 1);
		});
	}
	return found;
}

// `theme_spec_check(map)` -> nil, or the first role whose spec is refused, the
// byte offset and why: "syntax" or "cycle". Every value a string (the prelude
// spells tables and `lesh.styles` values first).
int api_theme_spec_check(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.theme_spec_check: expected a table, not %s", luaL_typename(L, 1));
	::lesh::runtime::shell_state& state = bindings_of(L).shell();
	lua_settop(L, 1);
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING) {
			lua_pop(L, 1);
			lua_pushinteger(L, 0);
			lua_pushstring(L, "syntax");
			return 3;
		}
		size_t n = 0;
		const char* const spec = lua_tolstring(L, -1, &n);
		size_t role_n = 0;
		const char* const role = lua_tolstring(L, -2, &role_n);
		const leshper::theme_spec_parse parsed = leshper::parse_theme_spec({spec, n});
		if (!parsed.ok) {
			lua_pop(L, 1);
			lua_pushinteger(L, static_cast<lua_Integer>(parsed.error_at));
			lua_pushstring(L, "syntax");
			return 3;
		}
		bool cycle = false;
		for (const std::string_view expr : {parsed.fg_expr, parsed.bg_expr})
			leshper::for_each_color_reference(expr, [&](std::string_view ref) {
				cycle = cycle || ref == std::string_view{role, role_n}
				        || reaches(L, 1, state, ref, {role, role_n}, 0);
			});
		if (cycle) {
			lua_pop(L, 1);
			lua_pushinteger(L, 0);
			lua_pushstring(L, "cycle");
			return 3;
		}
		lua_pop(L, 1);
	}
	lua_pushnil(L);
	return 1;
}

bool parse_hex(lua_State* L, int at, leshper::rgb& out) {
	size_t n = 0;
	const char* const text = lua_tolstring(L, at, &n);
	leshper::color c;
	if (text == nullptr || n != 7 || text[0] != '#'
	    || !leshper::style_grammar_detail::parse_color({text, n}, c))
		return false;
	out = {c.r, c.g, c.b};
	return true;
}

void push_hex(lua_State* L, leshper::rgb c) {
	char text[8];
	std::snprintf(text, sizeof text, "#%02x%02x%02x", c.r, c.g, c.b);
	lua_pushlstring(L, text, 7);
}

// `color_op(op, a, b, amount)` -> "#rrggbb", or nil and the argument at fault.
// Pure: `op` is darken, lighten, saturate, desaturate, mix or alpha; `b` is
// read for mix and alpha only.
int api_color_op(lua_State* L) {
	size_t op_n = 0;
	const char* const op_text = luaL_checklstring(L, 1, &op_n);
	const std::string_view op{op_text, op_n};
	const bool two = op == "mix" || op == "alpha";
	leshper::rgb a, b;
	if (!parse_hex(L, 2, a)) {
		lua_pushnil(L);
		lua_pushinteger(L, 1);
		return 2;
	}
	if (two && !parse_hex(L, 3, b)) {
		lua_pushnil(L);
		lua_pushinteger(L, 2);
		return 2;
	}
	const int amount_at = two ? 4 : 3;
	if (lua_type(L, amount_at) != LUA_TNUMBER) {
		lua_pushnil(L);
		lua_pushinteger(L, two ? 3 : 2);
		return 2;
	}
	const double amount = lua_tonumber(L, amount_at);
	// `elevate` sinks on a negative amount; every amount is within one.
	if (!(amount <= 1.0 && amount >= (op == "elevate" ? -1.0 : 0.0))) {
		lua_pushnil(L);
		lua_pushinteger(L, two ? 3 : 2);
		return 2;
	}
	leshper::rgb out;
	if (op == "darken") out = leshper::darken(a, amount);
	else if (op == "lighten") out = leshper::lighten(a, amount);
	else if (op == "elevate") out = leshper::elevate(a, amount);
	else if (op == "saturate") out = leshper::saturate(a, amount);
	else if (op == "desaturate") out = leshper::desaturate(a, amount);
	else if (op == "mix") out = leshper::mix(a, b, amount);
	else if (op == "alpha") out = leshper::alpha_over(a, b, amount);
	else luaL_error(L, "lesh.api.color_op: unknown operation '%s'", op_text);
	push_hex(L, out);
	return 1;
}

// One colour as `lesh.color.get` answers it: "#rrggbb" when its RGB is known,
// else the grammar's spelling ("8", or nil for the terminal's own colour).
void push_color(lua_State* L, const leshper::color& c, bool background,
                const leshper::terminal_colors& term) {
	leshper::rgb value;
	if (leshper::rgb_of(c, background, term, value)) {
		push_hex(L, value);
		return;
	}
	if (c.kind == leshper::color_kind::indexed) {
		lua_pushinteger(L, c.index);
		return;
	}
	lua_pushnil(L);
}

// `color_get(role)` -> { fg, bg, attrs } as the theme resolves it NOW: the
// catalogue's defaults and links, every `LESH_COLOR_*` the shell holds, and
// the terminal's colours as far as they are known. Config time: it builds a
// table of its own, so a value set a line earlier is seen.
int api_color_get(lua_State* L) {
	size_t n = 0;
	const char* const role = luaL_checklstring(L, 1, &n);
	lesh_registry* const reg = registry_of(L);
	::lesh::runtime::shell_state& state = bindings_of(L).shell();
	if (reg == nullptr || n == 0) {
		lua_pushnil(L);
		return 1;
	}
	const lesh::tl::small_string wanted{std::string_view{role, n}};
	std::uint32_t id = 0;
	(void)lesh_style_intern(reg, wanted.c_str(), &id);
	leshper::style_table table;
	table.sync(reg->styles, reg->literal_pens);
	table.set_terminal(reg->terminal_colors);
	table.begin_batch();
	lesh::tl::small_string name;
	for (std::size_t i = 1; i < reg->styles.size(); ++i) {
		if (reg->styles[i].empty())
			continue;
		color_variable_of(reg->styles[i], name);
		std::string_view value;
		if (state.lookup(name, value))
			(void)table.bind_spec(static_cast<std::uint32_t>(i), value);
	}
	table.end_batch();
	if (!table.knows(id)) {
		lua_pushnil(L);
		return 1;
	}
	const leshper::style pen = table.over(id, leshper::style{});
	lua_createtable(L, 0, 3);
	push_color(L, pen.fg, false, reg->terminal_colors);
	lua_setfield(L, -2, "fg");
	push_color(L, pen.bg, true, reg->terminal_colors);
	lua_setfield(L, -2, "bg");
	lua_pushinteger(L, static_cast<lua_Integer>(pen.attrs));
	lua_setfield(L, -2, "attrs");
	return 1;
}

// `chrome_check(text)` -> nil, or the byte offset and why.
int api_chrome_check(lua_State* L) {
	size_t n = 0;
	const char* const text = luaL_checklstring(L, 1, &n);
	leshper::chrome_parse_error error;
	if (leshper::check_chrome_setting({text, n}, &error)) {
		lua_pushnil(L);
		return 1;
	}
	lua_pushinteger(L, static_cast<lua_Integer>(error.at));
	lua_pushlstring(L, error.why.data(), error.why.size());
	return 2;
}

// `chrome_get(scope_text, global_text, component)` -> the chrome a component
// wears under those two values, as a table `lesh.ui()` answers.
int api_chrome_get(lua_State* L) {
	size_t global_n = 0, own_n = 0;
	const char* const global_text = luaL_optlstring(L, 1, "", &global_n);
	const char* const own_text = luaL_optlstring(L, 2, "", &own_n);
	const auto component = static_cast<leshper::ui_component>(
		std::clamp<lua_Integer>(luaL_optinteger(L, 3, 0), 0, leshper::ui_component_count - 1));
	leshper::chrome_setting global, own;
	(void)global.assign({global_text, global_n});
	(void)own.assign({own_text, own_n});
	const leshper::panel_chrome made =
		component == leshper::ui_component::panel
			? leshper::resolve_chrome(leshper::default_panel_chrome, global.over())
			: leshper::component_chrome(leshper::default_panel_chrome, component, global.over(), own.over());
	static constexpr const char* borders[] = {"none", "single", "rounded", "double", "heavy", "custom"};
	static constexpr const char* aligns[] = {"left", "center", "right"};
	lua_createtable(L, 0, 8);
	if (made.border == leshper::border_style::custom) {
		const leshper::border_glyphs& g = made.custom;
		const leshper::glyph_pair* const eight[8] = {&g.top_left, &g.top, &g.top_right, &g.left,
		                                             &g.right, &g.bottom_left, &g.bottom, &g.bottom_right};
		lua_createtable(L, 8, 0);
		for (int i = 0; i < 8; ++i) {
			lua_pushlstring(L, eight[i]->unicode.data(), eight[i]->unicode.size());
			lua_rawseti(L, -2, i + 1);
		}
	} else {
		lua_pushstring(L, borders[static_cast<int>(made.border)]);
	}
	lua_setfield(L, -2, "border");
	lua_createtable(L, 4, 0);
	for (int i = 0; i < 4; ++i) {
		lua_pushinteger(L, made.padding[static_cast<std::size_t>(i)]);
		lua_rawseti(L, -2, i + 1);
	}
	lua_setfield(L, -2, "padding");
	lua_pushboolean(L, made.shadow);
	lua_setfield(L, -2, "shadow");
	lua_pushlstring(L, made.marker.unicode.data(), made.marker.unicode.size());
	lua_setfield(L, -2, "marker");
	lua_createtable(L, 0, 2);
	lua_pushlstring(L, made.track.unicode.data(), made.track.unicode.size());
	lua_setfield(L, -2, "track");
	lua_pushlstring(L, made.thumb.unicode.data(), made.thumb.unicode.size());
	lua_setfield(L, -2, "thumb");
	lua_setfield(L, -2, "scrollbar");
	lua_pushstring(L, aligns[static_cast<int>(made.title_align)]);
	lua_setfield(L, -2, "title_align");
	lua_pushstring(L, aligns[static_cast<int>(made.footer_align)]);
	lua_setfield(L, -2, "footer_align");
	return 1;
}

// `remember(t, k, v)` (#277): `t[k]`, a field of one of the prelude's own tables that
// mirror a native one, is about to be `v`. In a reload or a plugin's load what it was
// comes back if that fails.
int api_remember(lua_State* L) {
	journal* const j = journal_of(L);
	if (j == nullptr)
		return 0;
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_settop(L, 3);
	lua_createtable(L, 4, 0);
	lua_insert(L, 1);           // the note, t, k, v
	lua_rawseti(L, 1, 3);       // v
	lua_pushvalue(L, 3);
	lua_rawget(L, 2);
	lua_rawseti(L, 1, 4);       // what it was
	lua_rawseti(L, 1, 2);       // k
	lua_rawseti(L, 1, 1);       // t
	const int note = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_State* const main = bindings_of(L).main_state();
	j->add(
		[main, note](bool guarded) {
			lua_rawgeti(main, LUA_REGISTRYINDEX, note);
			const int at = lua_gettop(main);
			lua_rawgeti(main, at, 1);
			lua_rawgeti(main, at, 2);
			lua_pushvalue(main, -1);
			lua_rawget(main, -3);
			lua_rawgeti(main, at, 3);
			const bool ours = !guarded || lua_rawequal(main, -1, -2) != 0;
			lua_pop(main, 2);
			if (ours) {
				lua_rawgeti(main, at, 4);
				lua_rawset(main, -3);
				luaL_unref(main, LUA_REGISTRYINDEX, note);
			}
			lua_settop(main, at - 1);
			return ours;
		},
		[main, note] { luaL_unref(main, LUA_REGISTRYINDEX, note); });
	return 0;
}

// `action_reuse(file, line, label) -> name` or nil (#277): during a reload,
// the `lua_key_<n>` the same statement's function had, which this reload has
// not registered again.
int api_action_reuse(lua_State* L) {
	if (journal* const j = journal_of(L); j == nullptr || j->reload() == nullptr)
		return 0;
	size_t file_len = 0;
	const char* const file = luaL_checklstring(L, 1, &file_len);
	const auto line = static_cast<uint32_t>(luaL_checkinteger(L, 2));
	size_t label_len = 0;
	const char* const label = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &label_len) : "";
	const std::string_view name = bindings_of(L).prior_function_action(
		std::string_view{file, file_len}, line, std::string_view{label, label_len});
	if (name.empty())
		return 0;
	lua_pushlstring(L, name.data(), name.size());
	return 1;
}

// `action_register(name, fn, file, line, label)` -> id. A bad name raises: it
// is the caller's mistake.
int api_action_register(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "action_register", n);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	size_t file_len = 0;
	const char* const file = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &file_len) : "";
	const auto line = static_cast<uint32_t>(lua_tointeger(L, 4));
	size_t label_len = 0;
	const char* const label = lua_type(L, 5) == LUA_TSTRING ? lua_tolstring(L, 5, &label_len) : "";
	key_bindings& kb = bindings_of(L);
	const int32_t rc = kb.register_action(L, std::string_view{name, n}, 2,
	                                      std::string_view{file, file_len}, line,
	                                      std::string_view{label, label_len});
	if (rc == LESH_ERR_INVAL || rc == LESH_ERR_REFUSED)
		luaL_error(L, "lesh.api.action_register: %s: %s", name,
		           rc == LESH_ERR_REFUSED ? "a dot name is an original and cannot be registered"
		                                  : "not a snake_case name");
	if (rc != LESH_OK)
		return push_failure(L, rc);
	// A function bound to a key is an action too; the count is of `lesh.action`.
	if (check_counts* const counts = check_of(L);
	    counts != nullptr && !std::string_view{name, n}.starts_with("lua_key_"))
		++counts->actions;
	uint32_t id = 0;
	return push_id(L, lesh_action_id(kb.registry(), name, n, &id), id, "action_register");
}

int api_keyboard_protocol(lua_State* L) {
	binding_host* const host = bindings_of(L).host();
	if (host != nullptr && host->kitty_keyboard())
		lua_pushliteral(L, "kitty");
	else if (host != nullptr && !host->keyboard_answered())
		lua_pushliteral(L, "unknown");   // #281: not answered yet
	else
		lua_pushliteral(L, "legacy");
	return 1;
}

// `lesh.api.keyboard_defer(text)` (#281): a warning that waits for the
// terminal's answer, printed then only if the answer is legacy.
int api_keyboard_defer(lua_State* L) {
	size_t length = 0;
	const char* const text = luaL_checklstring(L, 1, &length);
	bindings_of(L).defer_keyboard_warning(std::string_view{text, length});
	return 0;
}

} // namespace

// `run(argv, opts)`'s reading half. The prelude checked every type; this reads
// and skips what it does not expect. Raw (#361): `lesh.api.run` is reachable
// with any table, and `lesh.run`'s caller holds a spec on its stack - a
// metamethod raising here would leak it.
void read_run_spec(lua_State* L, run_spec& spec) noexcept {
	const auto n = static_cast<int>(lua_objlen(L, 1));
	for (int i = 1; i <= n; ++i) {
		lua_rawgeti(L, 1, i);
		size_t len = 0;
		const char* s = lua_tolstring(L, -1, &len);
		spec.argv.emplace_back(s == nullptr ? "" : s, s == nullptr ? 0 : len);
		lua_pop(L, 1);
	}
	if (lua_type(L, 2) != LUA_TTABLE)
		return;
	const auto text = [&](const char* field, std::optional<tl::small_string>& into) {
		raw_get_field(L, 2, field);
		if (lua_type(L, -1) == LUA_TSTRING) {
			size_t len = 0;
			const char* s = lua_tolstring(L, -1, &len);
			into.emplace(s, len);
		}
		lua_pop(L, 1);
	};
	const auto flag = [&](const char* field, bool& into) {
		raw_get_field(L, 2, field);
		if (lua_type(L, -1) == LUA_TBOOLEAN)
			into = lua_toboolean(L, -1) != 0;
		lua_pop(L, 1);
	};
	text("cwd", spec.cwd);
	text("stdin", spec.stdin_data);
	flag("clear_env", spec.clear_env);
	flag("stdout", spec.capture_stdout);
	flag("stderr", spec.capture_stderr);
	flag("tty", spec.tty);
	raw_get_field(L, 2, "timeout");
	if (lua_type(L, -1) == LUA_TNUMBER)
		spec.timeout = lua_tonumber(L, -1);
	lua_pop(L, 1);
	raw_get_field(L, 2, "max_bytes");
	if (lua_type(L, -1) == LUA_TNUMBER && lua_tonumber(L, -1) >= 0)
		spec.max_bytes = static_cast<size_t>(lua_tonumber(L, -1));
	lua_pop(L, 1);
	raw_get_field(L, 2, "env");
	if (lua_type(L, -1) == LUA_TTABLE) {
		lua_pushnil(L);
		while (lua_next(L, -2) != 0) {
			if (lua_type(L, -2) == LUA_TSTRING) {
				size_t kl = 0;
				const char* k = lua_tolstring(L, -2, &kl);
				std::optional<tl::small_string> value;
				if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER) {
					lua_pushvalue(L, -1);
					size_t vl = 0;
					const char* v = lua_tolstring(L, -1, &vl);
					value.emplace(v, vl);
					lua_pop(L, 1);
				}
				spec.env.emplace_back(tl::small_string{k, kl}, std::move(value));
			}
			lua_pop(L, 1);
		}
	}
	lua_pop(L, 1);
}

namespace {

// Upvalue 4: the hooks, builtins and prompt modules (#260).
callbacks& callbacks_of(lua_State* L) {
	return *static_cast<callbacks*>(lua_touserdata(L, lua_upvalueindex(4)));
}

int api_run(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.run: argv must be a list, not %s", luaL_typename(L, 1));
	key_bindings& kb = bindings_of(L);
	refuse_unless_allowed(L, kb.current(), needs::fork, "lesh.run");
	// A CHECK RUNS NO PROGRAM (#277): the answer is a run that succeeded with
	// no output, so the config goes on as it would.
	if (check_counts* const counts = kb.check(); counts != nullptr) {
		++counts->programs;
		run_outcome nothing;
		nothing.started = true;
		nothing.code = 0;
		return push_run_answer(L, nothing);
	}
	run_spec* spec = nullptr;
	if (kb.suspend(L, spec)) {
		read_run_spec(L, *spec);
		// THE BINDING'S COROUTINE YIELDS HERE, straight out of this C function -
		// no C frame between it and the `lua_resume` that started it - and the
		// host's `lua_resume` hands the answer back as this call's results.
		return lua_yield(L, 0);
	}
	// No host to suspend to: phase 2 runs it into the bindings' own buffer, and
	// phase 3 pushes from there with nothing alive in this frame.
	builtin_input::release_here();  // `tty = true` shares fd 0
	return push_run_answer(L, kb.run_now(L));
}

// --- timers, lesh.sleep and lesh.async (#261) ----------------------------------

// Upvalue 5: the timers.
timers& timers_of(lua_State* L) {
	return *static_cast<timers*>(lua_touserdata(L, lua_upvalueindex(5)));
}

// `timer_start(ms, fn, file, line) -> id` or `nil, err`.
int api_timer_start(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER || lua_tonumber(L, 1) < 1)
		luaL_error(L, "lesh.api.timer_start: ms must be a number of at least 1");
	luaL_checktype(L, 2, LUA_TFUNCTION);
	uint32_t line = 0;
	size_t n = 0;
	const char* const file = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &n) : "";
	line = static_cast<uint32_t>(lua_tointeger(L, 4));
	const char* why = nullptr;
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->timers;
	const uint32_t id = timers_of(L).start(L, static_cast<uint64_t>(lua_tonumber(L, 1)), 2,
	                                       std::string_view{file, n}, line, why);
	if (id == 0) {
		lua_pushnil(L);
		lua_pushstring(L, why);
		return 2;
	}
	lua_pushinteger(L, id);
	return 1;
}

// `timer_stop(id) -> true` or `nil, "notfound"`.
int api_timer_stop(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "lesh.api.timer_stop: id must be a number, not %s", luaL_typename(L, 1));
	if (!timers_of(L).stop(static_cast<uint32_t>(lua_tointeger(L, 1))))
		return push_failure(L, LESH_ERR_NOTFOUND);
	lua_pushboolean(L, 1);
	return 1;
}

constexpr const char* kOnlyInATask =
	"only inside lesh.async, a key binding, or a timer or job callback";

// `sleep(ms)`: yields the running task until `ms` from now. Raises outside one.
int api_sleep(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER || lua_tonumber(L, 1) < 0)
		raise_at_userf(L, "lesh.sleep: ms must be a non-negative number, not %s", luaL_typename(L, 1));
	refuse_unless_allowed(L, bindings_of(L).current(), needs::wait, "lesh.sleep");
	if (!bindings_of(L).sleep(L, lua_tonumber(L, 1))) {
		lua_pushfstring(L, "lesh.sleep is %s", kOnlyInATask);
		raise_at_user(L, lua_tostring(L, -1));
	}
	return lua_yield(L, 0);
}

// `async(fn)`: `fn` as a task, run now to its end or its first wait.
int api_async(lua_State* L) {
	luaL_checktype(L, 1, LUA_TFUNCTION);
	refuse_unless_allowed(L, bindings_of(L).current(), needs::wait, "lesh.async");
	bindings_of(L).async(L, 1);
	return 0;
}

// `job(argv, opts, file, line) -> handle` or `nil, err` (#261). Upvalue 6.
int api_job(lua_State* L) {
	if (lua_type(L, 1) != LUA_TTABLE)
		luaL_error(L, "lesh.api.job: argv must be a list, not %s", luaL_typename(L, 1));
	refuse_unless_allowed(L, bindings_of(L).current(), needs::fork, "lesh.job");
	// A CHECK STARTS NO PROGRAM (#277): the environment-failure answer, which a
	// config already has to handle.
	if (check_counts* const counts = check_of(L); counts != nullptr) {
		++counts->jobs;
		lua_pushnil(L);
		lua_pushliteral(L, "not started (leshper lua check)");
		return 2;
	}
	jobs& all = *static_cast<jobs*>(lua_touserdata(L, lua_upvalueindex(6)));
	job_record* made = nullptr;
	const int32_t rc = all.start(L, made);
	if (rc == LESH_OK)
		return all.push_handle(L, *made);
	lua_pushnil(L);
	if (rc == LESH_ERR_REFUSED)
		lua_pushliteral(L, "job limit (64) reached");
	else
		lua_pushlstring(L, made->outcome.error.data(), made->outcome.error.size());
	return 2;
}

// `jit(fn) -> fn` (#261): opts `fn`, and every function nested in it, into the
// compiler. With the engine off (the default build) it is the identity: there
// is nothing to opt into.
int api_jit(lua_State* L) {
	luaL_checktype(L, 1, LUA_TFUNCTION);
	lua_settop(L, 1);
	if (lua_iscfunction(L, 1))
		luaL_error(L, "lesh.jit: expects a Lua function, not a C function");
	if (jit_engine())
		(void)luaJIT_setmode(L, 1, LUAJIT_MODE_ALLFUNC | LUAJIT_MODE_ON);
	return 1;
}

// `reactor_register(name, mask, fn, file, line) -> true` or `nil, err` (#261).
int api_reactor_register(lua_State* L) {
	if (bindings_of(L).lua_reactors() == nullptr) {
		lua_pushnil(L);
		lua_pushliteral(L, "no line editor");
		return 2;
	}
	size_t n = 0;
	const char* const name = luaL_checklstring(L, 1, &n);
	const auto mask = static_cast<std::uint32_t>(luaL_checkinteger(L, 2));
	luaL_checktype(L, 3, LUA_TFUNCTION);
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->reactors;
	// `priority` (#424), checked by the prelude: an integer in int32's range.
	const auto paint_priority =
		lua_type(L, 7) == LUA_TNUMBER ? static_cast<int32_t>(lua_tointeger(L, 7)) : 0;
	uint32_t generation = 0;
	const int32_t rc = bindings_of(L).lua_reactors()->add(L, std::string_view{name, n}, mask,
	                                                      paint_priority, generation);
	if (rc != LESH_OK) {
		lua_pushnil(L);
		if (rc == LESH_ERR_NOTFOUND)
			lua_pushliteral(L, "no line editor");
		else
			lua_pushliteral(L, "cannot register the reactor");
		return 2;
	}
	lua_pushinteger(L, generation);
	return 1;
}

// `reactor_wake(name, generation) -> true` or `nil, "notfound"` (#424): a
// reactor handle's `wake`.
int api_reactor_wake(lua_State* L) {
	size_t n = 0;
	const char* const name = luaL_checklstring(L, 1, &n);
	const auto generation = static_cast<uint32_t>(luaL_checkinteger(L, 2));
	reactors* const own = bindings_of(L).lua_reactors();
	if (own == nullptr || own->wake(std::string_view{name, n}, generation) != LESH_OK) {
		lua_pushnil(L);
		lua_pushliteral(L, "notfound");
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

// `now() -> ms` (#424): the monotonic clock in milliseconds, the clock the
// virtual tick is cut from - `req:tick()` is `lesh.now() // 10` at the moment
// the request was taken. A number, no allocation, usable anywhere.
int api_now(lua_State* L) {
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		tl::steady_clock::now().time_since_epoch()).count();
	lua_pushnumber(L, static_cast<lua_Number>(ms));
	return 1;
}

// --- hooks, builtins and prompt modules (#260) ----------------------------------

// Arguments `at` and `at + 1`: the provenance's file and line, or "" and 0.
std::string_view file_at(lua_State* L, int at, uint32_t& line) {
	line = static_cast<uint32_t>(lua_tointeger(L, at + 1));
	size_t n = 0;
	const char* const file = lua_type(L, at) == LUA_TSTRING ? lua_tolstring(L, at, &n) : "";
	return {file, n};
}

// `hook_event_id(name) -> event` or `nil, "notfound"`.
int api_hook_event_id(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "hook_event_id", n);
	uint32_t event = 0;
	return push_id(L, lesh_hook_event_id(name, n, &event), event, "hook_event_id");
}

int32_t hook_name_verb(lesh_registry*, size_t index, char* out, size_t capacity, size_t* length) {
	return lesh_hook_event_name(index, out, capacity, length);
}

int api_hook_event_name(lua_State* L) {
	return nth_name(L, "hook_event_name", &hook_name_verb, false);
}

// `hook_add(event, fn, file, line) -> id`.
int api_hook_add(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "lesh.api.hook_add: event must be a number, not %s", luaL_typename(L, 1));
	luaL_checktype(L, 2, LUA_TFUNCTION);
	const auto event = static_cast<uint32_t>(lua_tointeger(L, 1));
	uint32_t line = 0;
	const std::string_view file = file_at(L, 3, line);
	uint64_t id = 0;
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->hooks;
	const int32_t rc = callbacks_of(L).add_hook(L, event, 2, file, line, id);
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.hook_add: invalid argument");
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushnumber(L, static_cast<lua_Number>(id));
	return 1;
}

// `hook_remove(id) -> true` or `nil, "notfound"`.
int api_hook_remove(lua_State* L) {
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "lesh.api.hook_remove: id must be a number, not %s", luaL_typename(L, 1));
	const int32_t rc = callbacks_of(L).remove_hook(static_cast<uint64_t>(lua_tonumber(L, 1)));
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushboolean(L, 1);
	return 1;
}

// `hook_list() -> { { event, file, line, errors }, ... }`: the subscribed Lua
// hooks in subscription order (#277).
int api_hook_list(lua_State* L) {
	callbacks_of(L).push_hook_list(L);
	return 1;
}

// `builtin_register(name, fn, file, line) -> generation` or `nil, "refused"`
// for a core builtin's name. A name that cannot be a command word raises.
int api_builtin_register(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "builtin_register", n);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	uint32_t line = 0;
	const std::string_view file = file_at(L, 3, line);
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->builtins;
	// The spec (#422): a table, its usage line and its flags, all checked by
	// the prelude.
	const int spec = lua_type(L, 5) == LUA_TTABLE ? 5 : 0;
	size_t usage_n = 0;
	const char* const usage = lua_type(L, 6) == LUA_TSTRING ? lua_tolstring(L, 6, &usage_n) : "";
	const auto flags = static_cast<std::uint8_t>(lua_tointeger(L, 7));
	uint32_t generation = 0;
	const int32_t rc = callbacks_of(L).add_builtin(L, std::string_view{name, n}, 2, file, line, generation,
	                                               spec, std::string_view{usage, usage_n}, flags);
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.builtin_register: %s: not a command name", name);
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushinteger(L, generation);
	return 1;
}

// `builtin_spec(name, spec, usage, flags, file, line)` (#422): a spec for a
// command a `lesh.lazy` line declared, kept until its first use. Raises nothing
// past the name.
int api_builtin_spec(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "builtin_spec", n);
	luaL_checktype(L, 2, LUA_TTABLE);
	size_t usage_n = 0;
	const char* const usage = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &usage_n) : "";
	const auto flags = static_cast<std::uint8_t>(lua_tointeger(L, 4));
	uint32_t line = 0;
	const std::string_view file = file_at(L, 5, line);
	if (completion_providers* const owner = callbacks_of(L).providers(); owner != nullptr)
		owner->set_builtin_spec(L, std::string_view{name, n}, 2, std::string_view{usage, usage_n},
		                        flags, file, line);
	return 0;
}

// `complete_provider(name, fn_or_spec, file, line) -> generation`, or `nil,
// "notfound"` with no completion registry to register in (#308).
int api_complete_provider(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "complete_provider", n);
	// A function, or a table: a spec compiled on its first Tab (#407).
	if (lua_type(L, 2) != LUA_TTABLE)
		luaL_checktype(L, 2, LUA_TFUNCTION);
	uint32_t line = 0;
	const std::string_view file = file_at(L, 3, line);
	completion_providers* const owner = callbacks_of(L).providers();
	uint32_t generation = 0;
	const int32_t rc = owner == nullptr
		? LESH_ERR_NOTFOUND
		: owner->add(L, std::string_view{name, n}, 2, file, line, generation);
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushinteger(L, generation);
	return 1;
}

// `prompt_module_register(name, fn, file, line) -> true`, or `nil, "notfound"`
// with no prompt engine. A name that is not snake_case raises.
int api_prompt_module_register(lua_State* L) {
	size_t n = 0;
	const char* const name = check_name(L, "prompt_module_register", n);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	uint32_t line = 0;
	const std::string_view file = file_at(L, 3, line);
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->modules;
	const int32_t rc = callbacks_of(L).add_module(L, std::string_view{name, n}, 2, file, line);
	if (rc == LESH_ERR_INVAL)
		luaL_error(L, "lesh.api.prompt_module_register: %s: not a snake_case name", name);
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushboolean(L, 1);
	return 1;
}

// `prompt_module_name(index) -> string`: the modules there are, in no order.
int api_prompt_module_name(lua_State* L) {
	const prompt_abi* const verbs = callbacks_of(L).prompt();
	if (verbs == nullptr || verbs->module_name == nullptr)
		return push_failure(L, LESH_ERR_NOTFOUND);
	return nth_name(L, "prompt_module_name", verbs->module_name, true);
}

// `style_parse(spec) -> fg, bg, attrs` or `nil, "inval"`.
int api_style_parse(lua_State* L) {
	size_t n = 0;
	const char* const spec = check_name(L, "style_parse", n);
	uint32_t fg = 0;
	uint32_t bg = 0;
	uint32_t attrs = 0;
	if (lesh_style_parse(spec, n, &fg, &bg, &attrs) != LESH_OK)
		return push_failure(L, LESH_ERR_INVAL);
	lua_pushnumber(L, fg);
	lua_pushnumber(L, bg);
	lua_pushnumber(L, attrs);
	return 3;
}

// --- prompt_set: the scratch stack's records, laid out for one crossing (#284) --
//
// `prompt_set(stack, names, fg, bg, attrs, main, continuation, top, char_bytes)`,
// called only by
// `lesh.prompt.set`. `main` and `continuation` are each nil, a template string,
// or a handle to a PROMPT record on `stack` (prelude.lua's `lesh.prompt` section
// has the encoding, and has checked every handle is live). A leaf resolves
// through `names` (code -> module); a style is decoded from its packed bits,
// or read from `fg`, `bg` and `attrs`, the rows of the truecolour-background
// styles that do not pack.
// Every string is a borrowed view of a Lua string the stack or `names` holds;
// a char slot (`normal root`) is the one text made, into the binding's reused
// buffer, as the layout is the binding's reused block.
//
// ONE PASS. `top` bounds the segment count (every segment is at least one
// slot) and `char_bytes` the char slots' text, both kept by the prelude as it
// writes, so both buffers are sized before the walk and nothing is counted
// first. A group's children take the next `n` entries of the block.
//
// Answers nothing when both surfaces applied, `false` with no prompt engine,
// or the refused surface's number and the sentence.

constexpr int kStack = 1;
constexpr int kNames = 2;
constexpr int kFg = 3;
constexpr int kBg = 4;
constexpr int kAttrs = 5;
constexpr int kMain = 6;
constexpr int kTop = 8;
constexpr int kCharBytes = 9;

constexpr int kLiteral = -1;
constexpr int kChar = -2;
constexpr int kModule = -3;
constexpr int kGroup = -4;
constexpr int kPrompt = -5;

// As the prelude packs them: a leaf (tag 1) is 2^52 + module code * 2^42 +
// packed style; a handle (tag 2) is 2^51 + generation * 2^24 + position.
constexpr uint64_t kLeaf = uint64_t{1} << 52;
constexpr uint64_t kHandle = uint64_t{1} << 51;
constexpr uint64_t kStyleBits = (uint64_t{1} << 42) - 1;

struct packed {
	uint64_t tag;
	uint32_t code;    // a leaf's module
	uint64_t style;   // a leaf's style
	int low;          // a handle's position
};

packed unpack(lua_Number v) {
	const auto u = v < 0 || v >= 9007199254740992.0 ? uint64_t{0} : static_cast<uint64_t>(v);
	if (u >= kLeaf)
		return {1, static_cast<uint32_t>((u >> 42) & 0x3FF), u & kStyleBits, 0};
	if (u >= kHandle)
		return {2, 0, 0, static_cast<int>(u & 0xFFFFFF)};
	return {0, 0, 0, 0};
}

lua_Number number_at(lua_State* L, int table, int i) {
	lua_rawgeti(L, table, i);
	const lua_Number n = lua_tonumber(L, -1);
	lua_pop(L, 1);
	return n;
}

const char* string_at(lua_State* L, int table, int i, size_t& length) {
	lua_rawgeti(L, table, i);
	const char* text = nullptr;
	length = 0;
	if (lua_type(L, -1) == LUA_TSTRING)
		text = lua_tolstring(L, -1, &length);
	lua_pop(L, 1);  // the table keeps the string alive
	return text;
}

// A colour code (prelude.lua, `lesh.styles`) as `LESH_COLOR_*`: 0 the default,
// 1-256 a palette entry, 257 + rgb a truecolour.
uint32_t code_color(uint64_t code) {
	if (code > 256)
		return static_cast<uint32_t>(0x1000000 + code - 257);
	return code > 0 ? static_cast<uint32_t>(0x100 + code - 1) : 0;
}

// A packed style's pen: attrs + fg code * 2^7 + bg code * 2^32, or 2^41 + a
// row of the wide (truecolour background) arrays, which hold colours as they are.
// A table's number as a 32-bit field; 0 for what does not fit, which a cast
// would make undefined.
uint32_t u32_at(lua_State* L, int table, int i) {
	const lua_Number v = number_at(L, table, i);
	return v >= 0 && v <= 4294967295.0 ? static_cast<uint32_t>(v) : 0;
}

lesh_prompt_pen pen_of(lua_State* L, uint64_t style) {
	constexpr uint64_t kWide = uint64_t{1} << 41;
	if (style >= kWide) {
		const uint64_t row = style - kWide;
		const int at = row <= 0x7FFFFFFF ? static_cast<int>(row) : 0;
		return {u32_at(L, kFg, at), u32_at(L, kBg, at), u32_at(L, kAttrs, at)};
	}
	return {code_color((style >> 7) & 0x1FFFFFF), code_color(style >> 32), static_cast<uint32_t>(style & 0x7F)};
}

lesh_prompt_pen pen_at(lua_State* L, int i) {
	const lua_Number v = number_at(L, kStack, i);
	return pen_of(L, v >= 0 && v < 9007199254740992.0 ? static_cast<uint64_t>(v) : 0);
}

// `top` and `char_bytes` are the caller's word for how much the walk needs, and
// `lesh.api` is reachable from any config (#313): every claim the records make
// is checked against the two buffers as they were sized, not trusted.
struct layout_cursor {
	lesh_prompt_segment* block;
	size_t next;
	size_t slots;   // the block's length
	char* text;
	size_t used;
	size_t bytes;   // the text's length
	int depth;
};

// Deeper than any prompt a person writes, and shallow enough that a record
// naming itself as its own group ends here rather than on the C stack.
constexpr int kMaxDepth = 64;

[[noreturn]] void malformed(lua_State* L) {
	luaL_error(L, "lesh.api.prompt_set: a malformed prompt record");
	__builtin_unreachable();
}

// A record's count: a whole number no larger than what is left of the block.
size_t count_at(lua_State* L, int i, const layout_cursor& c) {
	const lua_Number v = number_at(L, kStack, i);
	if (!(v >= 0 && v <= static_cast<lua_Number>(c.slots - c.next)))
		malformed(L);
	const auto n = static_cast<size_t>(v);
	if (static_cast<lua_Number>(n) != v)
		malformed(L);
	return n;
}

// A record's type tag, 0 (none of them) for any other value.
int record_type(lua_State* L, int at) {
	const lua_Number v = number_at(L, kStack, at);
	return v >= kPrompt && v <= kLiteral ? static_cast<int>(v) : 0;
}

// A Lua number as a table index, 0 (never a key) when it is not one.
int index_of(lua_Number v) {
	return v >= 1 && v <= 0x7FFFFFFF ? static_cast<int>(v) : 0;
}

void module_of(lua_State* L, lua_Number code, lesh_prompt_segment& seg) {
	size_t unused = 0;
	seg.module = string_at(L, kNames, index_of(code), unused);
	if (seg.module == nullptr)
		malformed(L);
}

// The slot of a record that has its style after a failed command: `seg` moves one
// down, into the FAILED segment around it (prompt/abi.h).
void failed_at(lua_State* L, int i, lesh_prompt_segment& seg, layout_cursor& c) {
	lua_rawgeti(L, kStack, i);
	const bool given = lua_type(L, -1) == LUA_TNUMBER;
	lua_pop(L, 1);
	if (!given)
		return;
	if (c.next == c.slots)
		malformed(L);
	lesh_prompt_segment& inner = c.block[c.next++];
	inner = seg;
	seg = lesh_prompt_segment{};
	seg.module = LESH_PROMPT_FAILED;
	seg.pen = pen_at(L, i);
	seg.children = &inner;
	seg.child_count = 1;
}

// Pass two: list record `base`'s `n` children at `out` - `n` already claimed
// from the block - each group's children a contiguous block from
// `c.block + c.next`.
void lay_out(lua_State* L, int base, lesh_prompt_segment* out, size_t n, layout_cursor& c) {
	if (++c.depth > kMaxDepth)
		malformed(L);
	for (size_t i = 0; i < n; ++i) {
		lesh_prompt_segment& seg = out[i];
		seg = lesh_prompt_segment{};
		lua_rawgeti(L, kStack, base + 3 + static_cast<int>(i));
		const int type = lua_type(L, -1);
		if (type == LUA_TSTRING) {
			seg.module = "literal";
			seg.prefix = lua_tolstring(L, -1, &seg.prefix_len);
			lua_pop(L, 1);
			continue;
		}
		const packed p = unpack(lua_tonumber(L, -1));
		lua_pop(L, 1);
		if (type != LUA_TNUMBER || (p.tag != 1 && p.tag != 2))
			malformed(L);
		if (p.tag == 1) {
			module_of(L, p.code, seg);
			seg.pen = pen_of(L, p.style);
			continue;
		}
		const int at = p.low;
		switch (record_type(L, at)) {
			case kGroup: {
				const size_t m = count_at(L, at + 2, c);
				lesh_prompt_segment* const children = c.block + c.next;
				seg.children = children;
				seg.child_count = m;
				c.next += m;
				lay_out(L, at, children, m, c);
				break;
			}
			case kLiteral:
				seg.module = "literal";
				seg.pen = pen_at(L, at + 2);
				seg.prefix = string_at(L, kStack, at + 3, seg.prefix_len);
				failed_at(L, at + 4, seg, c);
				break;
			case kChar: {
				seg.module = "char";
				seg.pen = pen_at(L, at + 2);
				size_t normal_len = 0;
				size_t root_len = 0;
				const char* const normal = string_at(L, kStack, at + 3, normal_len);
				const char* const root = string_at(L, kStack, at + 4, root_len);
				if (root == nullptr) {
					seg.type = normal;
					seg.type_len = normal_len;
					failed_at(L, at + 5, seg, c);
					break;
				}
				// `normal root`: both texts in the type slot (module_char.h).
				if (normal_len + 1 + root_len > c.bytes - c.used)
					malformed(L);
				char* const slot_text = c.text + c.used;
				if (normal_len != 0)
					std::memcpy(slot_text, normal, normal_len);
				slot_text[normal_len] = ' ';
				std::memcpy(slot_text + normal_len + 1, root, root_len);
				seg.type = slot_text;
				seg.type_len = normal_len + 1 + root_len;
				c.used += seg.type_len;
				failed_at(L, at + 5, seg, c);
				break;
			}
			case kModule:
				module_of(L, number_at(L, kStack, at + 2), seg);
				seg.pen = pen_at(L, at + 3);
				seg.type = string_at(L, kStack, at + 4, seg.type_len);
				seg.prefix = string_at(L, kStack, at + 5, seg.prefix_len);
				seg.postfix = string_at(L, kStack, at + 6, seg.postfix_len);
				failed_at(L, at + 7, seg, c);
				break;
			default:
				malformed(L);
		}
	}
	--c.depth;
}

// A reload's undo for the surfaces a set is about to replace (#277).
void remember_surfaces(journal* j, key_bindings& kb, callbacks& cb, const lesh_prompt_surface_spec* specs,
                       size_t count) {
	const prompt_abi& verbs = *cb.prompt();
	if (verbs.save_surface == nullptr)
		return;
	for (size_t i = 0; i < count; ++i) {
		const key_bindings::touch mine =
			kb.touched(key_bindings::touch::surface, tl::decimal{specs[i].surface}.view());
		if (j == nullptr)
			continue;
		lesh_prompt_saved* saved = nullptr;
		if (verbs.save_surface(cb.registry(), specs[i].surface, &saved) != LESH_OK)
			continue;
		j->add(
			[&verbs, registry = cb.registry(), saved, &kb, mine](bool guarded) {
				if (guarded && !kb.untouched_since(mine))
					return false;
				(void)verbs.restore(registry, saved);
				return true;
			},
			[&verbs, saved] { verbs.discard(saved); });
	}
}

// Applies `specs`, or none of them. Pushes nothing when they applied, else the
// refused surface's number and the sentence; answers how many it pushed.
int set_surfaces(lua_State* L, callbacks& cb, const lesh_prompt_surface_spec* specs, size_t count) {
	if (key_bindings& kb = bindings_of(L); kb.attached_journal() != nullptr)
		remember_surfaces(kb.reload_journal(), kb, cb, specs, count);
	size_t capacity = 0;
	char* out = out_buffer(L, 0, capacity);
	size_t failed = 0;
	size_t length = 0;
	int32_t rc = cb.prompt()->set_surfaces(cb.registry(), specs, count, &failed, out, capacity, &length);
	if (rc == LESH_ERR_TOOSMALL) {
		// Nothing applied: ask again with room for the sentence.
		out = out_buffer(L, length, capacity);
		rc = cb.prompt()->set_surfaces(cb.registry(), specs, count, &failed, out, capacity, &length);
	}
	if (rc == LESH_OK)
		return 0;
	if (rc != 1)
		malformed(L);
	lua_pushinteger(L, specs[failed].surface);
	lua_pushlstring(L, out, length);
	return 2;
}

int api_prompt_set(lua_State* L) {
	// A MODULE RUNS INSIDE A RENDER (#313), which holds a view of the program
	// this would replace and free.
	refuse_unless_allowed(L, bindings_of(L).current(), needs::replace, "lesh.prompt.set");
	lua_settop(L, kCharBytes);
	const bool have_stack = lua_type(L, kStack) == LUA_TTABLE;
	int roots[2] = {0, 0};
	for (int arg = kMain; arg <= kMain + 1; ++arg) {
		const int type = lua_type(L, arg);
		if (type == LUA_TNIL || type == LUA_TSTRING)
			continue;
		const packed p = type == LUA_TNUMBER ? unpack(lua_tonumber(L, arg)) : packed{};
		if (!have_stack || p.tag != 2 || record_type(L, p.low) != kPrompt)
			luaL_error(L, "lesh.api.prompt_set: argument %d is not a prompt", arg);
		roots[arg - kMain] = p.low;
	}
	callbacks& cb = callbacks_of(L);
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->prompts;
	if (cb.prompt() == nullptr || cb.registry() == nullptr) {
		lua_pushboolean(L, 0);
		return 1;
	}
	// The prelude's running totals; anything else is not a size.
	const lua_Number top = lua_tonumber(L, kTop);
	const lua_Number made = lua_tonumber(L, kCharBytes);
	constexpr lua_Number kMost = 1 << 24;
	const auto slots = top >= 0 && top <= kMost ? static_cast<size_t>(top) : size_t{0};
	const auto char_bytes = made >= 0 && made <= kMost ? static_cast<size_t>(made) : size_t{0};
	tl::vector<lesh_prompt_segment>& block = cb.prompt_layout();
	if (block.size() < slots + 1)
		block.resize(slots + 1);
	tl::small_string& text = cb.prompt_text();
	if (text.size() < char_bytes)
		text.resize(char_bytes);
	layout_cursor c{block.data(), 0, block.size(), text.data(), 0, text.size(), 0};
	lesh_prompt_surface_spec specs[2] = {};
	size_t count = 0;
	for (int arg = kMain; arg <= kMain + 1; ++arg) {
		const int type = lua_type(L, arg);
		if (type == LUA_TNIL)
			continue;
		lesh_prompt_surface_spec& spec = specs[count++];
		spec.surface = static_cast<uint32_t>(arg - kMain);
		if (type == LUA_TSTRING) {
			spec.text = lua_tolstring(L, arg, &spec.text_len);
			continue;
		}
		const int root = roots[arg - kMain];
		const size_t n = count_at(L, root + 2, c);
		lesh_prompt_segment* const at = c.block + c.next;
		spec.segments = at;
		spec.segment_count = n;
		c.next += n;
		lay_out(L, root, at, n, c);
	}
	return set_surfaces(L, cb, specs, count);
}

// `prompt_preset(name, set) -> true`, or `nil, err` with no line editor (#514):
// `lesh.prompt.preset`, called by nothing else; `set` is `lesh.prompt.set`.
//
// A SHIPPED THEME IS ITS TEXT, handed to the engine as `set` hands over a string:
// no Lua runs and no file is read. A USER'S FILE runs here, and what it returns
// goes through `set`; whatever goes wrong in either is raised at the config's line
// with the file named, and the prompt is still the one that was there.
int api_prompt_preset(lua_State* L) {
	constexpr int kName = 1;
	constexpr int kSet = 2;
	refuse_unless_allowed(L, bindings_of(L).current(), needs::replace, "lesh.prompt.preset");
	lua_settop(L, kSet);
	if (lua_type(L, kName) != LUA_TSTRING)
		raise_at_userf(L, "lesh.prompt.preset: the name must be a string, not %s", luaL_typename(L, kName));
	size_t length = 0;
	const char* const text = lua_tolstring(L, kName, &length);
	const std::string_view name{text, length};
	if (!theme_name_ok(name))
		raise_at_userf(L, "lesh.prompt.preset: '%s' cannot name a theme: it is a file's name without .lua",
		               text);
	callbacks& cb = callbacks_of(L);
	if (cb.prompt() == nullptr || cb.registry() == nullptr) {
		lua_pushnil(L);
		lua_pushliteral(L, "no prompt engine (no line editor)");
		return 2;
	}
	const prompt_abi& verbs = *cb.prompt();
	lesh_prompt_theme_info theme{};
	bool shipped = false;
	for (size_t i = 0; !shipped && verbs.theme != nullptr && verbs.theme(i, &theme) == LESH_OK; ++i)
		shipped = name == theme.name;

	runtime& self = static_cast<lazy*>(lua_touserdata(L, lua_upvalueindex(7)))->owner();
	int status = self.load_theme(L, name, shipped);
	const bool own = status != -1;
	if (!own && !shipped)
		raise_at_userf(L, "lesh.prompt.preset: no theme '%s' (there are: %s)", text,
		               self.theme_names().c_str());
	if (!own) {
		if (check_counts* const counts = check_of(L); counts != nullptr)
			++counts->prompts;
		const lesh_prompt_surface_spec specs[2] = {
			{.surface = LESH_PROMPT_LEFT, .text = theme.main, .text_len = std::strlen(theme.main)},
			{.surface = LESH_PROMPT_CONTINUATION, .text = theme.continuation,
			 .text_len = std::strlen(theme.continuation)},
		};
		// Refused when a module it places was taken away; the sentence says which.
		if (set_surfaces(L, cb, specs, 2) != 0)
			raise_at_userf(L, "lesh.prompt.preset: %s: %s", text, lua_tostring(L, -1));
	} else {
		if (status == 0) {
			self.loaded(L);
			status = protected_call(L, 0, 2);
		}
		const char* nothing = nullptr;
		if (status == 0 && lua_isnil(L, -2)) {
			nothing = "it returns nothing; it must return a template string or lesh.prompt(...)";
		} else if (status == 0) {
			lua_pushvalue(L, kSet);
			lua_insert(L, -3);
			status = protected_call(L, 2, 0);
		}
		if (status != 0 || nothing != nullptr) {
			const char* why = nothing != nullptr ? nothing
				: lua_isstring(L, -1) != 0 ? lua_tostring(L, -1) : "it raised an error that is no string";
			constexpr std::string_view kSetSays = "lesh.prompt.set: ";
			if (std::string_view{why}.starts_with(kSetSays))
				why += kSetSays.size();
			// A message with a position in the file names it already.
			const char* const file = lua_pushfstring(L, "prompts/%s.lua", text);
			const bool named = std::string_view{why}.starts_with(file);
			raise_at_userf(L, "lesh.prompt.preset: %s%s%s", named ? "" : file, named ? "" : ": ", why);
		}
	}
	if (verbs.note_theme != nullptr)
		(void)verbs.note_theme(cb.registry(), text, length, own ? 1 : 0);
	lua_pushboolean(L, 1);
	return 1;
}

// --- lesh.lazy (#277) ------------------------------------------------------------

// `config_time() -> boolean`: whether a config is loading - what `lesh.lazy`,
// config-only, asks.
int api_config_time(lua_State* L) {
	lua_pushboolean(L, bindings_of(L).in_config() ? 1 : 0);
	return 1;
}

// `lazy_register(module, keys, commands, events, file, line, opts)`: nothing, or
// the command name that is a core builtin's, with nothing registered. Upvalue 7.
int api_lazy_register(lua_State* L) {
	lua_settop(L, 7);
	luaL_checktype(L, 2, LUA_TTABLE);
	luaL_checktype(L, 3, LUA_TTABLE);
	luaL_checktype(L, 4, LUA_TTABLE);
	size_t n = 0;
	const char* const module = luaL_checklstring(L, 1, &n);
	if (!lazy::keys_well_formed(L, 2))
		luaL_error(L, "lesh.api.lazy_register: keys: a malformed key list");
	if (check_counts* const counts = check_of(L); counts != nullptr)
		++counts->lazy;
	size_t file_len = 0;
	const char* const file = lua_type(L, 5) == LUA_TSTRING ? lua_tolstring(L, 5, &file_len) : "";
	const lazy::parts in{.keys = 2, .commands = 3, .events = 4, .opts = 7, .file = {file, file_len},
	                     .line = static_cast<uint32_t>(lua_tointeger(L, 6))};
	const int refused = static_cast<lazy*>(lua_touserdata(L, lua_upvalueindex(7)))
	                        ->add(L, std::string_view{module, n}, in);
	if (refused == 0)
		return 0;
	lua_rawgeti(L, 3, refused);   // the name that is a core builtin's
	return 1;
}

// `plugins_register(list, file, line)` (#540): the user's own plugins of one
// `lesh.plugins`, laid out by the prelude; nothing, or what is wrong with one, and then
// none is there.
int api_plugins_register(lua_State* L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_settop(L, 3);
	luaL_checkstack(L, 16, "lesh.plugins");
	const auto count = static_cast<int>(lua_objlen(L, 1));
	for (int at = 1; at <= count; ++at) {
		lua_rawgeti(L, 1, at);
		luaL_checktype(L, 4, LUA_TTABLE);
		for (const int field : {2, 3, 4, 8}) {
			lua_rawgeti(L, 4, field);
			luaL_checktype(L, 5, LUA_TTABLE);
			if (field == 2 && !lazy::keys_well_formed(L, 5))
				luaL_error(L, "lesh.api.plugins_register: keys: a malformed key list");
			lua_settop(L, 4);
		}
		lua_settop(L, 3);
	}
	if (check_counts* const counts = check_of(L); counts != nullptr)
		counts->packs += static_cast<size_t>(count);
	bool ok = false;
	{
		tl::small_string why;
		size_t file_len = 0;
		const char* const file = lua_type(L, 2) == LUA_TSTRING ? lua_tolstring(L, 2, &file_len) : "";
		ok = static_cast<lazy*>(lua_touserdata(L, lua_upvalueindex(7)))
		         ->add_plugins(L, 1, {file, file_len}, static_cast<uint32_t>(lua_tointeger(L, 3)), why);
		if (!ok)
			lua_pushlstring(L, why.data(), why.size());
	}
	return ok ? 0 : 1;
}

// THE HANDLES' TWO VERBS (#316, ADR-0024): `handle_close(kind, key,
// generation)` and `handle_alive(kind, key, generation)`, kind 1 a hook (key
// its id), 2 a timer (its id), 3 a builtin (its name) and 4 a reactor (its
// name). One pair for every kind, so the api table grows by two closures and
// the prelude needs one metatable. `close` answers true or `nil, "notfound"`.
int api_handle_close(lua_State* L) {
	const lua_Integer kind = luaL_checkinteger(L, 1);
	int32_t rc = LESH_ERR_NOTFOUND;
	if (kind == 1 || kind == 2) {
		if (lua_type(L, 2) != LUA_TNUMBER)
			luaL_error(L, "lesh.api.handle_close: id must be a number, not %s", luaL_typename(L, 2));
		if (kind == 1)
			rc = callbacks_of(L).remove_hook(static_cast<uint64_t>(lua_tonumber(L, 2)));
		else
			rc = timers_of(L).stop(static_cast<uint32_t>(lua_tointeger(L, 2))) ? LESH_OK : LESH_ERR_NOTFOUND;
	} else if (kind == 3 || kind == 4 || kind == 5) {
		size_t n = 0;
		const char* const name = luaL_checklstring(L, 2, &n);
		const auto generation = static_cast<uint32_t>(luaL_checkinteger(L, 3));
		if (kind == 3)
			rc = callbacks_of(L).remove_builtin(std::string_view{name, n}, generation);
		else if (kind == 5) {
			if (completion_providers* const owner = callbacks_of(L).providers(); owner != nullptr)
				rc = owner->remove(std::string_view{name, n}, generation);
		}
		else if (reactors* const owner = bindings_of(L).lua_reactors(); owner != nullptr)
			rc = owner->remove(std::string_view{name, n}, generation);
	} else {
		luaL_error(L, "lesh.api.handle_close: no handle kind %d", static_cast<int>(kind));
	}
	if (rc != LESH_OK)
		return push_failure(L, rc);
	lua_pushboolean(L, 1);
	return 1;
}

int api_handle_alive(lua_State* L) {
	const lua_Integer kind = luaL_checkinteger(L, 1);
	bool live = false;
	if (kind == 1 || kind == 2) {
		if (lua_type(L, 2) == LUA_TNUMBER)
			live = kind == 1 ? callbacks_of(L).hook_live(static_cast<uint64_t>(lua_tonumber(L, 2)))
			                 : timers_of(L).live(static_cast<uint32_t>(lua_tointeger(L, 2)));
	} else if ((kind == 3 || kind == 4 || kind == 5) && lua_type(L, 2) == LUA_TSTRING && lua_type(L, 3) == LUA_TNUMBER) {
		size_t n = 0;
		const char* const name = lua_tolstring(L, 2, &n);
		const auto generation = static_cast<uint32_t>(lua_tointeger(L, 3));
		if (kind == 3)
			live = callbacks_of(L).builtin_live(std::string_view{name, n}, generation);
		else if (kind == 5) {
			const completion_providers* const owner = callbacks_of(L).providers();
			live = owner != nullptr && owner->live(std::string_view{name, n}, generation);
		}
		else if (const reactors* const owner = bindings_of(L).lua_reactors(); owner != nullptr)
			live = owner->live(std::string_view{name, n}, generation);
	}
	lua_pushboolean(L, live ? 1 : 0);
	return 1;
}

constexpr luaL_Reg kVerbs[] = {
	{"config_time", api_config_time},
	{"lazy_register", api_lazy_register},
	{"plugins_register", api_plugins_register},
	{"remember", api_remember},
	{"hook_event_id", api_hook_event_id},
	{"hook_event_name", api_hook_event_name},
	{"hook_add", api_hook_add},
	{"hook_remove", api_hook_remove},
	{"builtin_register", api_builtin_register},
	{"builtin_spec", api_builtin_spec},
	{"complete_provider", api_complete_provider},
	{"complete_source_name", api_complete_source_name},
	{"handle_close", api_handle_close},
	{"handle_alive", api_handle_alive},
	{"prompt_module_register", api_prompt_module_register},
	{"prompt_module_name", api_prompt_module_name},
	{"prompt_set", api_prompt_set},
	{"prompt_preset", api_prompt_preset},
	{"style_parse", api_style_parse},
	{"key_lookup", api_key_lookup},
	{"key_name", api_key_name},
	{"action_id", api_action_id},
	{"action_name", api_action_name},
	{"action_register", api_action_register},
	{"action_reuse", api_action_reuse},
	{"keymap_id", api_keymap_id},
	{"keymap_name", api_keymap_name},
	{"keymap_create", api_keymap_create},
	{"keymap_bind", api_keymap_bind},
	{"keymap_list", api_keymap_list},
	{"action_origin", api_action_origin},
	{"hook_list", api_hook_list},
	{"style_check", api_style_check},
	{"theme_spec_check", api_theme_spec_check},
	{"color_op", api_color_op},
	{"color_get", api_color_get},
	{"chrome_check", api_chrome_check},
	{"chrome_get", api_chrome_get},
	{"complete_set", api_complete_set},
	{"complete_get", api_complete_get},
	{"terminal_set", api_terminal_set},
	{"terminal_get", api_terminal_get},
	{"theme_kinds", api_theme_kinds},
	{"theme_kinds_get", api_theme_kinds_get},
	{"panel_set", api_panel_set},
	{"panel_get", api_panel_get},
	{"wordchars_set", api_wordchars_set},
	{"wordchars_get", api_wordchars_get},
	{"banner", api_banner},
	{"keyboard_protocol", api_keyboard_protocol},
	{"keyboard_defer", api_keyboard_defer},
	{"run", api_run},
	{"timer_start", api_timer_start},
	{"timer_stop", api_timer_stop},
	{"sleep", api_sleep},
	{"async", api_async},
	{"job", api_job},
	{"reactor_register", api_reactor_register},
	{"reactor_wake", api_reactor_wake},
	{"now", api_now},
	{"jit", api_jit},
	{"option_get", api_option_get}, {"option_set", api_option_set},
	{"option_name", api_option_name}, {"var_get", api_var_get},
	{"var_set", api_var_set},         {"env_get", api_env_get},
	{"env_set", api_env_set},         {"alias_get", api_alias_get},
	{"alias_set", api_alias_set},     {"report", api_report},
};

} // namespace

void push_api(lua_State* L, lesh_shell* shell, key_bindings& bindings, callbacks& shell_callbacks,
              timers& shell_timers, jobs& shell_jobs, lazy& lazy_modules) {
	lua_createtable(L, 0, static_cast<int>(sizeof kVerbs / sizeof kVerbs[0]));
	const int api = lua_gettop(L);
	// The binding's own table, shared by every verb as upvalue 2.
	lua_createtable(L, 4, 0);
	lua_newtable(L);
	lua_rawseti(L, -2, kAnchors);
	const int own = lua_gettop(L);
	for (const luaL_Reg& verb : kVerbs) {
		lua_pushlightuserdata(L, shell);
		lua_pushvalue(L, own);
		lua_pushlightuserdata(L, &bindings);
		lua_pushlightuserdata(L, &shell_callbacks);
		lua_pushlightuserdata(L, &shell_timers);
		lua_pushlightuserdata(L, &shell_jobs);
		lua_pushlightuserdata(L, &lazy_modules);
		lua_pushcclosure(L, verb.func, 7);
		lua_setfield(L, api, verb.name);
	}
	for (const lua_CFunction index : {var_index, env_index}) {
		lua_pushlightuserdata(L, shell);
		lua_pushvalue(L, own);
		lua_pushcclosure(L, index, 2);
	}
	lua_remove(L, own);
}

} // namespace lesh::lua
