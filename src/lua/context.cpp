#include "lua/context.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdarg>
#include <cstring>

// See context.h.

namespace lesh::lua {

const char* refusal(const context& at, needs what) noexcept {
	switch (at.kind) {
	case entry::prompt_module:
		switch (what) {
		case needs::fork:
			return "not available in a prompt module: it must not fork or wait";
		case needs::replace:
			return "not available in a prompt module: it would replace the prompt being rendered";
		case needs::wait:
		case needs::reload:
			return "not available in a prompt module";
		}
		break;
	case entry::panel:
		switch (what) {
		case needs::fork:
			return "not available in a panel callback: it must not fork or wait";
		case needs::wait:
			return "not available in a panel callback: return an effect instead";
		case needs::replace:
		case needs::reload:
			return "not available in a panel callback";
		}
		break;
	case entry::reactor:
	case entry::provider:
		switch (what) {
		case needs::fork:
			return at.kind == entry::reactor ? "not available in a reactor: it must not fork or wait"
			                                 : "not available in a provider: it must not fork or wait";
		case needs::wait:
		case needs::reload:
			return at.kind == entry::reactor ? "not available in a reactor"
			                                 : "not available in a provider";
		case needs::replace:
			return nullptr;
		}
		break;
	default:
		break;
	}
	if (what == needs::reload && at.loading)
		return "not available while a config is loading";
	return nullptr;
}

const char* push_at_user(lua_State* L, const char* message) {
	// Level 0 is the C function raising; the prelude's frames (`=lesh`) are
	// skipped, so the position is the config's line, as an `error(msg, 2)`
	// from the prelude would give.
	lua_Debug ar;
	for (int level = 1; lua_getstack(L, level, &ar) != 0; ++level) {
		if (lua_getinfo(L, "Sl", &ar) == 0)
			break;
		if (ar.currentline <= 0 || std::strcmp(ar.source, "=lesh") == 0)
			continue;
		return lua_pushfstring(L, "%s:%d: %s", ar.short_src, ar.currentline, message);
	}
	lua_pushstring(L, message);
	return lua_tostring(L, -1);
}

void raise_at_user(lua_State* L, const char* message) {
	(void)push_at_user(L, message);
	lua_error(L);
	__builtin_unreachable();
}

void raise_at_userf(lua_State* L, const char* format, ...) {
	va_list args;
	va_start(args, format);
	const char* const message = lua_pushvfstring(L, format, args);
	va_end(args);
	raise_at_user(L, message);
}

void refuse_unless_allowed(lua_State* L, const context& at, needs what, const char* verb) {
	const char* const why = refusal(at, what);
	if (why == nullptr)
		return;
	lua_pushfstring(L, "%s is %s", verb, why);
	raise_at_user(L, lua_tostring(L, -1));
}

} // namespace lesh::lua
