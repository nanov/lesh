#include "lua/protected.h"

#include "substrate/unwind_canary.h"

extern "C" {
#include "lua.h"
}

#include <cstdio>
#include <cstdlib>

namespace lesh::lua {

void check_unwind_canary([[maybe_unused]] unsigned live_before, [[maybe_unused]] const char* where) {
#ifdef LESH_ENABLE_ASSERTS
	const unsigned now = unwind_canary::live();
	if (now == live_before) [[likely]]
		return;
	std::fprintf(stderr,
	             "lesh: %s: a Lua error crossed %d scope guard(s) without destroying them "
	             "(#361, ADR-0019: nothing with a destructor may be alive across a call that "
	             "can raise)\n",
	             where, static_cast<int>(now) - static_cast<int>(live_before));
	std::fflush(stderr);
	std::abort();
#endif
}

namespace {

int absolute(lua_State* L, int t) {
	return t < 0 && t > LUA_REGISTRYINDEX ? lua_gettop(L) + t + 1 : t;
}

} // namespace

void raw_get_field(lua_State* L, int t, const char* key) {
	t = absolute(L, t);
	lua_pushstring(L, key);
	lua_rawget(L, t);
}

void raw_set_field(lua_State* L, int t, const char* key) {
	t = absolute(L, t);
	lua_pushstring(L, key);
	lua_insert(L, -2);
	lua_rawset(L, t);
}

int protected_call(lua_State* L, int nargs, int nresults) {
	const unsigned before = unwind_canary::live();
	const int rc = lua_pcall(L, nargs, nresults, 0);
	check_unwind_canary(before, "lua_pcall");
	return rc;
}

int protected_resume(lua_State* co, int nargs) {
	const unsigned before = unwind_canary::live();
	const int rc = lua_resume(co, nargs);
	check_unwind_canary(before, "lua_resume");
	return rc;
}

} // namespace lesh::lua
