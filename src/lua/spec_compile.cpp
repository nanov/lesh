#include "lua/spec_compile.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

namespace lesh::lua {
namespace {

[[nodiscard]] std::string_view string_at(lua_State* L, int index) {
	if (lua_type(L, index) != LUA_TSTRING)
		return {};
	size_t n = 0;
	const char* const s = lua_tolstring(L, index, &n);
	return std::string_view{s, n};
}

// `t[name]`, raw: compiling runs no metamethod, so it cannot raise.
void raw_field(lua_State* L, int t, const char* name) {
	lua_pushstring(L, name);
	lua_rawget(L, t);
}

// Every entry of the list at `list`, as a label and a description, to `each`.
// False, with `error` set, at the first entry that is neither form.
template <typename Each>
bool each_item(lua_State* L, int list, std::string_view what, tl::small_string& error, Each&& each) {
	lua_pushnil(L);
	while (lua_next(L, list) != 0) {
		std::string_view label;
		std::string_view description;
		if (lua_type(L, -2) == LUA_TNUMBER) {
			if (lua_type(L, -1) == LUA_TSTRING) {
				label = string_at(L, -1);
			} else if (lua_type(L, -1) == LUA_TTABLE) {
				const int item = lua_gettop(L);
				lua_rawgeti(L, item, 1);
				lua_rawgeti(L, item, 2);
				raw_field(L, item, "description");
				label = string_at(L, -3);
				description = string_at(L, -2);
				if (description.empty())
					description = string_at(L, -1);
				if (label.empty()) {
					lua_pop(L, 5);
					error.assign(what);
					error.append(" entries are strings or { label, description }");
					return false;
				}
				// The views stay good: the strings are the item's, and it is on
				// the stack until `each` returns.
				each(label, description);
				lua_pop(L, 4);
				continue;
			}
		} else if (lua_type(L, -2) == LUA_TSTRING) {
			label = string_at(L, -2);
			description = string_at(L, -1);
		}
		if (label.empty()) {
			lua_pop(L, 2);
			error.assign(what);
			error.append(" entries are strings or { label, description }");
			return false;
		}
		each(label, description);
		lua_pop(L, 1);
	}
	return true;
}

} // namespace

tl::unique<spec::command_spec> compile_spec(lua_State* L, int index, std::string_view command,
                                            tl::vector<int>& functions, tl::small_string& error) {
	const int top = lua_gettop(L);
	index = index < 0 ? top + index + 1 : index;
	constexpr spec::builder::node_id root = spec::builder::root;
	spec::builder b{command};

	raw_field(L, index, "options");
	if (lua_type(L, -1) == LUA_TTABLE) {
		const bool ok = each_item(L, lua_gettop(L), "options", error,
		                          [&](std::string_view label, std::string_view description) {
			if (!label.empty())
				b.option(root, {label}, description);
		});
		if (!ok) {
			lua_settop(L, top);
			return nullptr;
		}
	} else if (!lua_isnil(L, -1)) {
		error.assign("options must be a table");
		lua_settop(L, top);
		return nullptr;
	}
	lua_pop(L, 1);

	raw_field(L, index, "args");
	switch (lua_type(L, -1)) {
		case LUA_TNIL:
			break;
		case LUA_TSTRING: {
			const std::string_view kind = string_at(L, -1);
			spec::sources from = 0;
			if (kind == "files")
				from = spec::file;
			else if (kind == "dirs" || kind == "directories")
				from = spec::directory;
			else if (kind == "commands")
				from = spec::command;
			if (from == 0) {
				error.assign("args must be a list, a function, 'files', 'dirs' or 'commands'");
				lua_settop(L, top);
				return nullptr;
			}
			b.rest(root, b.value(from));
			break;
		}
		case LUA_TTABLE: {
			const spec::index words = b.value();
			const bool ok = each_item(L, lua_gettop(L), "args", error,
			                          [&](std::string_view label, std::string_view description) {
				b.choice(words, label, description);
			});
			if (!ok) {
				lua_settop(L, top);
				return nullptr;
			}
			b.rest(root, words);
			break;
		}
		case LUA_TFUNCTION: {
			const spec::index called = b.value();
			lua_pushvalue(L, -1);
			b.dynamic(called, static_cast<std::uint32_t>(functions.size()));
			functions.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
			b.rest(root, called);
			break;
		}
		default:
			error.assign("args must be a list, a function, 'files', 'dirs' or 'commands'");
			lua_settop(L, top);
			return nullptr;
	}
	lua_settop(L, top);
	return b.finish();
}

} // namespace lesh::lua
