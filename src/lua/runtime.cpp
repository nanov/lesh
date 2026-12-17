#include "lua/runtime.h"

#include "lua/bindings.h"
#include "lua/cache.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
#include "lualib.h"
}

#include <cstdio>
#include <string>
#include <sys/stat.h>

namespace lesh::lua {

namespace {

// `require`'s searcher, in place of the stock `package.path` one: the same two
// patterns, through the bytecode cache. Upvalue 1 is the runtime.
int search_module(lua_State* L) {
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	size_t length = 0;
	const char* const name = luaL_checklstring(L, 1, &length);
	int status = 0;
	{
		// Scoped, so every std::string is gone before `lua_error` unwinds.
		std::string resolved;
		const std::string root = self->where().module_root();
		status = cache::load_module(L, root, std::string_view{name, length}, self->where().cache,
		                            resolved);
		if (status == -1) {
			std::string relative{name, length};
			for (char& c : relative)
				if (c == '.')
					c = '/';
			const std::string tried = "\n\tno file '" + root + "/" + relative + ".lua'"
				+ "\n\tno file '" + root + "/" + relative + "/init.lua'";
			lua_pushlstring(L, tried.data(), tried.size());
			return 1;
		}
	}
	if (status != 0)
		return lua_error(L);
	return 1;
}

// Whether `message` starts `<name>:<digits>:`, the shape LuaJIT gives a
// positioned error. The name runs to the first colon and holds no space.
bool has_position(std::string_view message) {
	const size_t colon = message.find(':');
	if (colon == 0 || colon == std::string_view::npos
	    || message.substr(0, colon).find(' ') != std::string_view::npos)
		return false;
	size_t at = colon + 1;
	const size_t digits_from = at;
	while (at < message.size() && message[at] >= '0' && message[at] <= '9')
		++at;
	return at > digits_from && at < message.size() && message[at] == ':';
}

std::string message_of(lua_State* L) {
	if (const char* s = lua_tostring(L, -1); s != nullptr)
		return s;
	return std::string{"(error object is a "} + luaL_typename(L, -1) + " value)";
}

} // namespace

runtime::runtime(lesh::runtime::shell_state& state,
                 lesh::runtime::tree_walking_executor& executor, locations where) noexcept
	: _state(state), _executor(executor), _where(std::move(where)) {}

runtime::~runtime() {
	if (_L != nullptr)
		lua_close(_L);
}

lua_State* runtime::state() {
	if (_L != nullptr)
		return _L;
	lua_State* const L = luaL_newstate();
	if (L == nullptr) {
		// Out of memory, or a heap above GC64's 47-bit reach. Said, because a
		// config that silently did nothing is worse than one line.
		_last_error = "cannot create a Lua state";
		if (_report)
			std::fprintf(stderr, "lesh: %s\n", _last_error.c_str());
		return nullptr;
	}
	luaL_openlibs(L);
	// ADR-0006: the interpreter, not the compiler. A script opts back in with
	// `jit.on()`.
	(void)luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);

	// The cache's door to stripping, taken before user code can replace it.
	lua_getglobal(L, "string");
	lua_getfield(L, -1, "dump");
	lua_setfield(L, LUA_REGISTRYINDEX, "lesh.string_dump");
	lua_pop(L, 1);

	// `require`: the config directory's lua/ and nothing else - not `./?.lua`,
	// which would let the directory a shell starts in supply a module, and no C
	// modules, which a static binary that exports no Lua API could not load.
	lua_getglobal(L, "package");
	const std::string root = _where.module_root();
	const std::string path = root.empty() ? std::string{} : root + "/?.lua;" + root + "/?/init.lua";
	lua_pushlstring(L, path.data(), path.size());
	lua_setfield(L, -2, "path");
	lua_pushliteral(L, "");
	lua_setfield(L, -2, "cpath");
	lua_getfield(L, -1, "loaders");
	lua_pushlightuserdata(L, this);
	lua_pushcclosure(L, search_module, 1);
	lua_rawseti(L, -2, 2);
	lua_pop(L, 2);

	install_lesh_global(L, *this);
	_L = L;
	return _L;
}

bool runtime::call_loaded(int load_status, std::string_view chunkname) {
	lua_State* const L = _L;
	if (load_status == 0) {
		load_status = lua_pcall(L, 0, 0, 0);
		if (load_status == 0) {
			_last_error.clear();
			return true;
		}
	}
	_last_error = message_of(L);
	lua_pop(L, 1);
	// An error raised with no position at all (`error(msg, 0)`, a non-string
	// error object) gets the file name, rather than a bare message.
	// A message that already starts with a `file:line:` position - this chunk's
	// or a module's it called - is left alone.
	if (!has_position(_last_error))
		_last_error = std::string{chunkname} + ": " + _last_error;
	if (_report) {
		std::fprintf(stderr, "lesh: %s\n", _last_error.c_str());
		std::fflush(stderr);
	}
	return false;
}

bool runtime::run_init() {
	const std::string file = _where.init_file();
	struct stat st{};
	if (file.empty() || ::stat(file.c_str(), &st) != 0)
		return false;
	(void)run_file(file, "init.lua");
	return true;
}

bool runtime::run_file(const std::string& path, std::string_view chunkname) {
	if (state() == nullptr)
		return false;
	return call_loaded(cache::load_file(_L, path, _where.cache, chunkname), chunkname);
}

bool runtime::run_string(std::string_view code, std::string_view chunkname) {
	if (state() == nullptr)
		return false;
	const std::string name = "=" + std::string{chunkname};
	return call_loaded(luaL_loadbuffer(_L, code.data(), code.size(), name.c_str()), chunkname);
}

} // namespace lesh::lua
