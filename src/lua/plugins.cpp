#include "lua/plugins.h"

#include "leshtl/edit_distance.h"
#include "lua/check.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "runtime/alias_packs.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <string_view>

// See plugins.h.

namespace lesh::lua {

namespace {

namespace packs = ::lesh::runtime::alias_packs;

constexpr const char* kExample = "as in lesh.plugins{ \"git\", docker = { except = { \"dr\" } } }";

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

// One reading of the table; with `shell` the marks are set. The packs it named.
packs::pack_set read_packs(lua_State* L, ::lesh::runtime::shell_state* shell) {
	packs::pack_set named = 0;
	for (lua_pushnil(L); lua_next(L, 1) != 0; lua_pop(L, 1)) {
		std::size_t pack = packs::kNone;
		if (lua_type(L, -2) == LUA_TNUMBER) {
			if (lua_type(L, -1) != LUA_TSTRING)
				raise_at_userf(L, "lesh.plugins: a pack is named by a string, not a %s, %s",
				               luaL_typename(L, -1), kExample);
			pack = pack_of(L, -1);
		} else if (lua_type(L, -2) == LUA_TSTRING) {
			pack = pack_of(L, -2);
			const char* const name = packs::pack(pack).name.data();
			if (lua_type(L, -1) != LUA_TTABLE)
				raise_at_userf(L, "lesh.plugins: %s must be a table, not %s, %s", name,
				               luaL_typename(L, -1), kExample);
			const int options = lua_gettop(L);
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
		named = static_cast<packs::pack_set>(named | 1u << pack);
	}
	return named;
}

int plugins(lua_State* L) {
	auto& shell = *static_cast<::lesh::runtime::shell_state*>(lua_touserdata(L, lua_upvalueindex(1)));
	auto& bindings = *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(2)));
	lua_settop(L, 1);
	if (lua_type(L, 1) != LUA_TTABLE)
		raise_at_userf(L, "lesh.plugins: expected a table, not %s, %s", luaL_typename(L, 1), kExample);
	luaL_checkstack(L, 12, "lesh.plugins");
	const packs::pack_set named = read_packs(L, nullptr);
	(void)read_packs(L, &shell);
	shell.turn_packs_on(named);
	if (check_counts* const counts = bindings.check(); counts != nullptr)
		for (std::size_t p = 0; p < packs::kPacks; ++p)
			counts->packs += named >> p & 1;
	return 0;
}

} // namespace

void push_plugins(lua_State* L, ::lesh::runtime::shell_state& shell, key_bindings& bindings) {
	lua_pushlightuserdata(L, &shell);
	lua_pushlightuserdata(L, &bindings);
	lua_pushcclosure(L, plugins, 2);
}

} // namespace lesh::lua
