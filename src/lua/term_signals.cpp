// `lesh.term.notify` and `lesh.term.progress` (#409), beside `lesh.term.osc`
// in lua/term.cpp. The host writes them (`binding_host::write_notification`,
// `write_progress`) in the form its terminal reads, and answers false where
// there is none: no terminal, or one not known to take the sequence.
//
//   lesh.term.notify(title [, body]) -> boolean
//       A desktop notification: OSC 99 to kitty, OSC 777 to Ghostty, Rex and
//       WezTerm, OSC 9 to iTerm2. Any text: control characters are dropped
//       and a newline is a space, so a message cannot end the sequence.
//
//   lesh.term.progress(value [, percent]) -> boolean
//       OSC 9;4, to Ghostty and Rex. `value` is a number 0..100 (that much
//       done), true (busy, no amount), false or nil (gone), or 'error' or
//       'paused' with an optional percent.

#include "lua/term.h"

#include "lua/key_bindings.h"
#include "lua/protected.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cmath>
#include <cstring>
#include <string_view>

namespace lesh::lua {

namespace {

binding_host* host_of(lua_State* L) {
	return static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(1)))->host();
}

std::string_view string_arg(lua_State* L, int index, const char* what) {
	if (lua_type(L, index) != LUA_TSTRING)
		luaL_error(L, "lesh.term.notify: %s must be a string, not %s", what, luaL_typename(L, index));
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, index, &length);
	return {text, length};
}

int term_notify(lua_State* L) {
	const std::string_view title = string_arg(L, 1, "title");
	const std::string_view body = lua_isnoneornil(L, 2) ? std::string_view{} : string_arg(L, 2, "body");
	binding_host* const host = host_of(L);
	lua_pushboolean(L, host != nullptr && host->write_notification(title, body) ? 1 : 0);
	return 1;
}

int percent_arg(lua_State* L, int index) {
	const lua_Number n = lua_tonumber(L, index);
	if (!(n >= 0 && n <= 100))
		luaL_error(L, "lesh.term.progress: percent must be 0..100, not %s", lua_tostring(L, index));
	return static_cast<int>(std::floor(n));
}

int term_progress(lua_State* L) {
	std::uint8_t state = 0;
	int percent = -1;
	switch (lua_type(L, 1)) {
		case LUA_TNONE:
		case LUA_TNIL:
			break;
		case LUA_TBOOLEAN:
			state = lua_toboolean(L, 1) != 0 ? 3 : 0;
			break;
		case LUA_TNUMBER:
			state = 1;
			percent = percent_arg(L, 1);
			break;
		case LUA_TSTRING: {
			const char* const word = lua_tostring(L, 1);
			if (std::strcmp(word, "error") == 0)
				state = 2;
			else if (std::strcmp(word, "paused") == 0)
				state = 4;
			else
				return luaL_error(L, "lesh.term.progress: '%s' is not 'error' or 'paused'", word);
			if (lua_type(L, 2) == LUA_TNUMBER)
				percent = percent_arg(L, 2);
			else if (!lua_isnoneornil(L, 2))
				return luaL_error(L, "lesh.term.progress: percent must be a number, not %s",
				                  luaL_typename(L, 2));
			break;
		}
		default:
			return luaL_error(L,
			                  "lesh.term.progress: expected a percent, a boolean, nil, 'error' or "
			                  "'paused', not %s",
			                  luaL_typename(L, 1));
	}
	binding_host* const host = host_of(L);
	lua_pushboolean(L, host != nullptr && host->write_progress(state, percent) ? 1 : 0);
	return 1;
}

} // namespace

void add_term_signals(lua_State* L, key_bindings& bindings) {
	lua_pushlightuserdata(L, &bindings);
	lua_pushcclosure(L, term_notify, 1);
	raw_set_field(L, -2, "notify");
	lua_pushlightuserdata(L, &bindings);
	lua_pushcclosure(L, term_progress, 1);
	raw_set_field(L, -2, "progress");
}

} // namespace lesh::lua
