#include "lua/plugins.h"

#include "leshtl/edit_distance.h"
#include "lua/check.h"
#include "lua/context.h"
#include "lua/bindings.h"
#include "lua/key_bindings.h"
#include "lua/lazy.h"
#include "lua/protected.h"
#include "lua/reload.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/alias_packs.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstring>
#include <string_view>

// See plugins.h.

namespace lesh::lua {

namespace {

namespace packs = ::lesh::runtime::alias_packs;

constexpr const char* kExample = "as in lesh.plugins{ \"git\", docker = { except = { \"dr\" } } }";
constexpr std::string_view kOwnFields[] = {"keys", "commands", "events", "start", "opts"};

// `name` is none of `count` names. ONE LINE OF ABOUT 200 BYTES, whatever it is about:
// with a near name the message says that one alone, else all of them where they are
// few, else that `lists` prints them. `each(i)` is a name, or empty for one that is
// not a choice.
constexpr std::size_t kFew = 100;
template <typename Each>
[[noreturn]] void raise_unknown(lua_State* L, const char* what, std::string_view name,
                                const char* lists, std::size_t count, Each each) {
	std::string_view near;
	std::size_t best = 3;  // as the prelude's hints
	std::size_t all = 0;
	for (std::size_t i = 0; i < count; ++i)
		if (const std::string_view one = each(i); !one.empty()) {
			all += one.size() + 2;
			if (const std::size_t d = tl::edit_distance(name, one); d < best) {
				best = d;
				near = one;
			}
		}
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	luaL_addstring(&b, "lesh.plugins: ");
	luaL_addstring(&b, what);
	luaL_addstring(&b, " '");
	luaL_addlstring(&b, name.data(), name.size());
	luaL_addstring(&b, "'");
	if (!near.empty()) {
		luaL_addstring(&b, " (did you mean '");
		luaL_addlstring(&b, near.data(), near.size());
		luaL_addstring(&b, "'?)");
	} else if (all > kFew) {
		luaL_addstring(&b, "; `");
		luaL_addstring(&b, lists);
		luaL_addstring(&b, "` lists them");
	} else {
		const char* before = "; there are: ";
		for (std::size_t i = 0; i < count; ++i)
			if (const std::string_view one = each(i); !one.empty()) {
				luaL_addstring(&b, before);
				before = ", ";
				luaL_addlstring(&b, one.data(), one.size());
			}
	}
	luaL_pushresult(&b);
	raise_at_user(L, lua_tostring(L, -1));
}

std::size_t pack_of(lua_State* L, int at) {
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, at, &length);
	const std::string_view name{text, length};
	const std::size_t pack = packs::pack_named(name);
	if (pack == packs::kNone)
		raise_unknown(L, "no pack", name, "leshper plugins", packs::kPacks,
		              [](std::size_t i) { return packs::pack(i).name; });
	return pack;
}

// The names `except` at the top of the stack leaves out of `pack`; with `shell`,
// does it.
void read_except(lua_State* L, std::size_t pack, ::lesh::runtime::shell_state* shell) {
	const char* const name = packs::pack(pack).name.data();
	const int list = lua_gettop(L);
	if (lua_type(L, list) != LUA_TTABLE)
		raise_at_userf(L, "lesh.plugins: %s: except must be a list of alias names, not %s", name,
		               luaL_typename(L, list));
	for (lua_pushnil(L); lua_next(L, list) != 0; lua_pop(L, 1)) {
		if (lua_type(L, -2) != LUA_TNUMBER || lua_type(L, -1) != LUA_TSTRING)
			raise_at_userf(L, "lesh.plugins: %s: except must be a list of alias names, not one with a %s",
			               name, luaL_typename(L, lua_type(L, -2) != LUA_TNUMBER ? -2 : -1));
		std::size_t length = 0;
		const char* const text = lua_tolstring(L, -1, &length);
		const std::string_view alias{text, length};
		const std::size_t row = packs::find(alias);
		if (row == packs::kNone || packs::row(row).pack != pack) {
			lua_pushfstring(L, "%s: except: no alias", name);
			lua_pushfstring(L, "leshper plugins %s", name);
			raise_unknown(L, lua_tostring(L, -2), alias, lua_tostring(L, -1), packs::rows(),
			              [pack](std::size_t i) {
				              const packs::row_info one = packs::row(i);
				              return one.pack == pack ? one.name : std::string_view{};
			              });
		}
		if (shell != nullptr)
			shell->hide_pack_row(row);
	}
}

// Whether the table at `at` has a field that only a plugin of the user's own has.
bool has_own_field(lua_State* L, int at) {
	for (const std::string_view field : kOwnFields) {
		raw_get_field(L, at, field.data());
		const bool has = !lua_isnil(L, -1);
		lua_pop(L, 1);
		if (has)
			return true;
	}
	return false;
}

// `name = value`, `name` no pack of lesh: whether it is a plugin of the user's own. A
// pack's name with a slip in it, `gti = { except = ... }`, is not.
bool is_own(lua_State* L) {
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, -2, &length);
	const std::string_view name{text, length};
	if (packs::pack_named(name) != packs::kNone)
		return false;
	if (lua_type(L, -1) != LUA_TTABLE)
		raise_at_userf(L, "lesh.plugins: %s must be a table, not %s, as in %s = { keys = { \"ctrl+t\" } }",
		               text, luaL_typename(L, -1), text);
	if (has_own_field(L, lua_gettop(L)))
		return true;
	raw_get_field(L, -1, "except");
	const bool except = !lua_isnil(L, -1);
	lua_pop(L, 1);
	for (std::size_t p = 0; p < packs::kPacks; ++p)
		if (tl::edit_distance(name, packs::pack(p).name) < 3)
			return false;
	return !except;
}

// What a reading of the table finds: the packs it named, and where on the stack the
// user's own go, a table of them and a list of those with a pack's name; 0 for nowhere.
struct found {
	packs::pack_set packs = 0;
	int own = 0;
	int taken = 0;
};

// One reading of the table; with `shell` the marks are set.
void read_packs(lua_State* L, ::lesh::runtime::shell_state* shell, found& out) {
	for (lua_pushnil(L); lua_next(L, 1) != 0; lua_pop(L, 1)) {
		std::size_t pack = packs::kNone;
		if (lua_type(L, -2) == LUA_TNUMBER) {
			if (lua_type(L, -1) != LUA_TSTRING)
				raise_at_userf(L, "lesh.plugins: a pack is named by a string, not a %s, %s",
				               luaL_typename(L, -1), kExample);
			pack = pack_of(L, -1);
		} else if (lua_type(L, -2) == LUA_TSTRING && is_own(L)) {
			if (out.own != 0) {
				lua_pushvalue(L, -2);
				lua_pushvalue(L, -2);
				lua_rawset(L, out.own);
			}
			continue;
		} else if (lua_type(L, -2) == LUA_TSTRING) {
			pack = pack_of(L, -2);
			const char* const name = packs::pack(pack).name.data();
			if (lua_type(L, -1) != LUA_TTABLE)
				raise_at_userf(L, "lesh.plugins: %s must be a table, not %s, %s", name,
				               luaL_typename(L, -1), kExample);
			const int options = lua_gettop(L);
			if (has_own_field(L, options)) {
				if (out.taken != 0) {
					lua_pushvalue(L, -2);
					lua_rawseti(L, out.taken, static_cast<int>(lua_objlen(L, out.taken)) + 1);
				}
				continue;
			}
			for (lua_pushnil(L); lua_next(L, options) != 0; lua_pop(L, 1)) {
				if (lua_type(L, -2) != LUA_TSTRING)
					raise_at_userf(L, "lesh.plugins: %s takes the field 'except', not a list, %s", name,
					               kExample);
				std::size_t length = 0;
				const char* const field = lua_tolstring(L, -2, &length);
				if (std::string_view{field, length} != "except")
					raise_unknown(L, "no field", {field, length}, "", 1,
					              [](std::size_t) { return std::string_view{"except"}; });
				read_except(L, pack, shell);
			}
		} else {
			raise_at_userf(L, "lesh.plugins: a pack is named by a string, not a %s, %s",
			               luaL_typename(L, -2), kExample);
		}
		out.packs = static_cast<packs::pack_set>(out.packs | 1u << pack);
	}
}

// An entry named as a pack is, in the words of an error and without one.
void report_taken(lua_State* L, runtime& owner, const char* name) {
	const char* const text = push_at_user(
		L, lua_pushfstring(L, "lesh.plugins: %s is a pack of lesh; give your plugin another name than "
	                          "lua/plugins/%s.lua", name, name));
	key_bindings& bindings = *owner.bindings();
	if (check_counts* const counts = bindings.check(); counts != nullptr) {
		counts->errors.emplace_back(text);
		return;
	}
	if (journal* const j = bindings.attached_journal(); j != nullptr && j->reload() != nullptr)
		++j->reload()->warnings;
	(void)lesh_report(::lesh::runtime::abi_handle(owner.shell()), text, std::strlen(text));
}

int plugins(lua_State* L) {
	runtime& owner = *static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	lua_settop(L, 1);
	if (lua_type(L, 1) != LUA_TTABLE)
		raise_at_userf(L, "lesh.plugins: expected a table, not %s, %s", luaL_typename(L, 1), kExample);
	luaL_checkstack(L, 16, "lesh.plugins");
	lua_newtable(L);
	lua_newtable(L);
	found all{0, 2, 3};
	read_packs(L, nullptr, all);
	lua_pushnil(L);
	const bool own = lua_next(L, all.own) != 0;
	lua_settop(L, 3);
	if (own) {
		push_prelude(L, owner);
		raw_get_field(L, -1, "own_plugins");
		lua_pushvalue(L, all.own);
		lua_call(L, 1, 0);
		lua_settop(L, 3);
	}
	// Nothing raises any more: the whole table was read once.
	found packs_only;
	read_packs(L, &owner.shell(), packs_only);
	owner.shell().turn_packs_on(all.packs);
	if (check_counts* const counts = owner.bindings()->check(); counts != nullptr)
		for (std::size_t p = 0; p < packs::kPacks; ++p)
			counts->packs += all.packs >> p & 1;
	const auto taken = static_cast<int>(lua_objlen(L, all.taken));
	for (int i = 1; i <= taken; ++i) {
		lua_rawgeti(L, all.taken, i);
		report_taken(L, owner, lua_tostring(L, -1));
		lua_settop(L, 3);
	}
	if (own)
		owner.lazy_modules()->start_plugins();
	return 0;
}

} // namespace

void push_plugins(lua_State* L, runtime& owner) {
	lua_pushlightuserdata(L, &owner);
	lua_pushcclosure(L, plugins, 1);
}

} // namespace lesh::lua
