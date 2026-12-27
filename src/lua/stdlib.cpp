#include "lua/stdlib.h"
#include "lua/builtin_input.h"
#include "lua/push_value.h"
#include "lua/runtime.h"
#include "lua/sound.h"
#include "leshtl/small_string.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>
#include <unistd.h>

// Every function here keeps ADR-0019's three phases (#361) without effort: it
// holds no C++ object with a destructor, so a raise in phase 1 (an argument
// check) or phase 3 (an allocation) skips nothing. Phase 2 is one libc call.

namespace lesh::lua {

namespace {

// --- raising in place of a blocking primitive (ADR-0013) ---------------------
//
// A function that waits for a child or for the terminal would freeze the line
// from a key binding or a hook, so lesh's Lua state does not offer one. Each
// keeps its name and raises, naming what to use instead - a library that
// probes `os.execute` finds a function, never nil.

int raise_message(lua_State* L, const char* message) {
	lua_Debug ar;
	// The caller's position, as `luaL_error` would give a C function's error.
	if (lua_getstack(L, 1, &ar) != 0 && lua_getinfo(L, "Sl", &ar) != 0 && ar.currentline > 0)
		lua_pushfstring(L, "%s:%d: %s", ar.short_src, ar.currentline, message);
	else
		lua_pushstring(L, message);
	return lua_error(L);
}

// Upvalue 1 is the message.
int blocked(lua_State* L) { return raise_message(L, lua_tostring(L, lua_upvalueindex(1))); }

constexpr const char* kStdin = "reading stdin is not available in lesh: it is the terminal the editor owns";

// `t[name]`, a function that raises `message`. `t` is the table on top.
void set_blocked(lua_State* L, const char* name, const char* message) {
	lua_pushstring(L, message);
	lua_pushcclosure(L, blocked, 1);
	lua_setfield(L, -2, name);
}

void set_functions(lua_State* L, const luaL_Reg* fns) {
	for (; fns->name != nullptr; ++fns) {
		lua_pushcfunction(L, fns->func);
		lua_setfield(L, -2, fns->name);
	}
}

// --- os ---------------------------------------------------------------------

// THE SHELL'S ENVIRONMENT AND NOT THE PROCESS'S (#446): what `lesh.env.NAME`
// answers, so an `export` or an `unset` since startup is seen. The shell never
// writes its exports back to `environ`, which stays as lesh was started. A Lua
// state always has a shell, `leshper lua check`'s scratch one included, so there
// is no case left for `::getenv`. Upvalue 1 is that shell.
int os_getenv(lua_State* L) {
	size_t length = 0;
	const char* const name = luaL_checklstring(L, 1, &length);
	const auto& shell = *static_cast<const lesh::runtime::shell_state*>(
		lua_touserdata(L, lua_upvalueindex(1)));
	std::string_view value;
	if (!shell.lookup_exported({name, length}, value)) {
		lua_pushnil(L);
		return 1;
	}
	if (push_short(L, value) == pushed::yes)
		return 1;
	// Long: through a block of Lua's, whose allocation may run a finalizer that
	// writes the variable, so the value is looked up again once there is room.
	for (;;) {
		const size_t room = value.size();
		void* const bytes = lua_newuserdata(L, room);
		if (!shell.lookup_exported({name, length}, value)) {
			lua_pushnil(L);
			return 1;
		}
		if (value.size() <= room) {
			std::memcpy(bytes, value.data(), value.size());
			lua_pushlstring(L, static_cast<const char*>(bytes), value.size());
			return 1;
		}
	}
}

// Processor time, as `clock()` measures it, without importing `clock`.
int os_clock(lua_State* L) {
	timespec ts{};
	(void)::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	lua_pushnumber(L, static_cast<lua_Number>(ts.tv_sec) + static_cast<lua_Number>(ts.tv_nsec) * 1e-9);
	return 1;
}

int os_difftime(lua_State* L) {
	const auto t1 = static_cast<std::time_t>(luaL_checknumber(L, 1));
	const auto t0 = static_cast<std::time_t>(luaL_optnumber(L, 2, 0));
	lua_pushnumber(L, static_cast<lua_Number>(t1) - static_cast<lua_Number>(t0));
	return 1;
}

std::int64_t floor_div(std::int64_t a, std::int64_t b) { return a / b - (a % b != 0 && (a < 0) != (b < 0)); }

// Days from 1970-01-01 to the first of month `m` (1-12) of year `y`, proleptic
// Gregorian (Howard Hinnant's `days_from_civil`).
std::int64_t days_from_civil(std::int64_t y, unsigned m) {
	y -= m <= 2;
	const std::int64_t era = floor_div(y, 400);
	const auto yoe = static_cast<unsigned>(y - era * 400);
	const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

// `gmtime_r`, without importing it: the calendar arithmetic, and "UTC" for %Z.
bool utc_time(std::time_t t, std::tm& out) {
	const std::int64_t days = floor_div(t, 86400);
	const std::int64_t secs = t - days * 86400;
	const std::int64_t z = days + 719468;
	const std::int64_t era = floor_div(z, 146097);
	const auto doe = static_cast<unsigned>(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	const unsigned month = mp < 10 ? mp + 3 : mp - 9;
	const std::int64_t year = static_cast<std::int64_t>(yoe) + era * 400 + (month <= 2);
	if (year - 1900 < INT32_MIN || year - 1900 > INT32_MAX)
		return false;
	out = std::tm{};
	out.tm_sec = static_cast<int>(secs % 60);
	out.tm_min = static_cast<int>(secs / 60 % 60);
	out.tm_hour = static_cast<int>(secs / 3600);
	out.tm_mday = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
	out.tm_mon = static_cast<int>(month - 1);
	out.tm_year = static_cast<int>(year - 1900);
	out.tm_wday = static_cast<int>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday
	out.tm_yday = static_cast<int>(days - days_from_civil(year, 1));
	out.tm_zone = const_cast<char*>("UTC");
	return true;
}

// `mktime`, without importing it: the fields read as UTC, then moved by the
// zone's offset, taken twice so a time near a DST change gets the offset in
// force at the answer rather than at the guess. `isdst` is not consulted: in
// the hour a change repeats, this answers the first of the two.
bool local_seconds(std::int64_t year, std::int64_t month0, std::int64_t day, std::int64_t hour,
                   std::int64_t min, std::int64_t sec, std::time_t& out) {
	year += floor_div(month0, 12);
	month0 -= floor_div(month0, 12) * 12;
	const std::int64_t as_utc = (days_from_civil(year, static_cast<unsigned>(month0) + 1) + day - 1) * 86400
		+ hour * 3600 + min * 60 + sec;
	std::time_t t = static_cast<std::time_t>(as_utc);
	for (int pass = 0; pass < 2; ++pass) {
		std::tm local{};
		const std::time_t probe = t;
		if (::localtime_r(&probe, &local) == nullptr)
			return false;
		t = static_cast<std::time_t>(as_utc - local.tm_gmtoff);
	}
	out = t;
	return true;
}

int date_field(lua_State* L, const char* key, int fallback) {
	lua_getfield(L, 1, key);
	int value = fallback;
	if (lua_isnumber(L, -1) != 0)
		value = static_cast<int>(lua_tointeger(L, -1));
	else if (fallback < 0)
		return luaL_error(L, "field '%s' missing in date table", key);
	lua_pop(L, 1);
	return value;
}

int os_time(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		lua_pushnumber(L, static_cast<lua_Number>(std::time(nullptr)));
		return 1;
	}
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_settop(L, 1);
	const int sec = date_field(L, "sec", 0);
	const int min = date_field(L, "min", 0);
	const int hour = date_field(L, "hour", 12);
	const int day = date_field(L, "day", -1);
	const int month = date_field(L, "month", -1);
	const int year = date_field(L, "year", -1);
	std::time_t t = 0;
	if (local_seconds(year, std::int64_t{month} - 1, day, hour, min, sec, t))
		lua_pushnumber(L, static_cast<lua_Number>(t));
	else
		lua_pushnil(L);
	return 1;
}

void set_int(lua_State* L, const char* key, int value) {
	lua_pushinteger(L, value);
	lua_setfield(L, -2, key);
}

int os_date(lua_State* L) {
	const char* format = luaL_optstring(L, 1, "%c");
	const std::time_t t = lua_isnoneornil(L, 2) ? std::time(nullptr)
	                                            : static_cast<std::time_t>(luaL_checknumber(L, 2));
	std::tm when{};
	bool ok = false;
	if (*format == '!') {
		++format;
		ok = utc_time(t, when);
	} else {
		ok = ::localtime_r(&t, &when) != nullptr;
	}
	if (!ok) {
		lua_pushnil(L);
		return 1;
	}
	if (std::strcmp(format, "*t") == 0) {
		lua_createtable(L, 0, 9);
		set_int(L, "sec", when.tm_sec);
		set_int(L, "min", when.tm_min);
		set_int(L, "hour", when.tm_hour);
		set_int(L, "day", when.tm_mday);
		set_int(L, "month", when.tm_mon + 1);
		set_int(L, "year", when.tm_year + 1900);
		set_int(L, "wday", when.tm_wday + 1);
		set_int(L, "yday", when.tm_yday + 1);
		if (when.tm_isdst >= 0) {
			lua_pushboolean(L, when.tm_isdst);
			lua_setfield(L, -2, "isdst");
		}
		return 1;
	}
	// LuaJIT's sizing: 30 bytes a conversion, grown four times at most, since
	// an empty result and a short buffer both read as 0.
	std::size_t size = 0;
	for (const char* q = format; *q != '\0'; ++q)
		size += *q == '%' ? 30 : 1;
	char local[256];
	for (int retry = 0; retry < 4 && size != 0; ++retry, size += size | 1) {
		char* const buffer = size <= sizeof local ? local : static_cast<char*>(lua_newuserdata(L, size));
		const std::size_t length = std::strftime(buffer, size <= sizeof local ? sizeof local : size, format, &when);
		if (length != 0) {
			lua_pushlstring(L, buffer, length);
			return 1;
		}
	}
	lua_pushliteral(L, "");
	return 1;
}

int os_remove(lua_State* L) {
	const char* const path = luaL_checkstring(L, 1);
	return luaL_fileresult(L, ::unlink(path) == 0, path);
}

int os_rename(lua_State* L) {
	const char* const from = luaL_checkstring(L, 1);
	const char* const to = luaL_checkstring(L, 2);
	return luaL_fileresult(L, std::rename(from, to) == 0, from);
}

void open_os(lua_State* L, runtime& self) {
	static constexpr luaL_Reg kOs[] = {
		{"clock", os_clock},   {"date", os_date},     {"difftime", os_difftime},
		{"remove", os_remove}, {"rename", os_rename}, {"time", os_time},         {nullptr, nullptr},
	};
	lua_createtable(L, 0, 9);
	set_functions(L, kOs);
	lua_pushlightuserdata(L, &self.shell());
	lua_pushcclosure(L, os_getenv, 1);
	lua_setfield(L, -2, "getenv");
	set_blocked(L, "execute", "os.execute is not available in lesh; use lesh.run{...}");
	set_blocked(L, "exit", "os.exit is not available in lesh; use lesh.cmd('exit')");
	lua_setglobal(L, "os");
}

// --- io ---------------------------------------------------------------------

constexpr const char* kFile = "lesh.file";

// `io.stdin`'s metatable: a file handle's, but for the names it answers outside
// a builtin (open_io).
constexpr const char* kInput = "lesh.stdin";

struct file_handle {
	std::FILE* f;
	bool standard; // stdin, stdout or stderr: never closed
	bool input;    // `io.stdin`, which has no FILE: see builtin_input.h
};

file_handle* new_handle(lua_State* L, std::FILE* f, bool standard) {
	auto* const h = static_cast<file_handle*>(lua_newuserdata(L, sizeof(file_handle)));
	h->f = f;
	h->standard = standard;
	h->input = false;
	luaL_getmetatable(L, kFile);
	lua_setmetatable(L, -2);
	return h;
}

file_handle* handle_at(lua_State* L, int at) {
	void* h = luaL_testudata(L, at, kFile);
	if (h == nullptr && (h = luaL_testudata(L, at, kInput)) == nullptr)
		h = luaL_checkudata(L, at, kFile);  // raises
	return static_cast<file_handle*>(h);
}

// The running builtin's standard input (#388), or the raise.
builtin_input& input_or_raise(lua_State* L) {
	builtin_input* const in = builtin_input::here();
	if (in == nullptr)
		raise_message(L, kStdin);
	return *in;
}

// Null for `io.stdin`, inside a builtin; raises for it anywhere else.
std::FILE* open_file(lua_State* L, int at) {
	file_handle* const h = handle_at(L, at);
	if (h->input) {
		(void)input_or_raise(L);
		return nullptr;
	}
	if (h->f == nullptr)
		luaL_error(L, "attempt to use a closed file");
	return h->f;
}

// One line pushed; false at the end of the file with nothing read.
bool read_line(lua_State* L, std::FILE* f, bool keep_newline) {
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	bool any = false;
	for (;;) {
		char* const p = luaL_prepbuffer(&b);
		if (std::fgets(p, LUAL_BUFFERSIZE, f) == nullptr)
			break;
		std::size_t n = std::strlen(p);
		any = true;
		if (n != 0 && p[n - 1] == '\n') {
			luaL_addsize(&b, keep_newline ? n : n - 1);
			luaL_pushresult(&b);
			return true;
		}
		luaL_addsize(&b, n);
	}
	luaL_pushresult(&b);
	return any;
}

// Up to `count` bytes pushed (SIZE_MAX: the rest); false when none were there.
bool read_bytes(lua_State* L, std::FILE* f, std::size_t count) {
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	std::size_t got = 0;
	while (count != 0) {
		const std::size_t want = count < LUAL_BUFFERSIZE ? count : LUAL_BUFFERSIZE;
		const std::size_t n = std::fread(luaL_prepbuffer(&b), 1, want, f);
		luaL_addsize(&b, n);
		got += n;
		if (count != SIZE_MAX)
			count -= n;
		if (n < want)
			break;
	}
	luaL_pushresult(&b);
	return got != 0;
}

// `file:read(...)`: "l" (the default), "L", "a" and a byte count, with or
// without LuaJIT's `*`. Not "n", which needs `fscanf`.
int read_formats(lua_State* L, std::FILE* f, int first) {
	const int top = lua_gettop(L);
	std::clearerr(f);
	int n = first;
	bool ok = true;
	if (top < first) {
		ok = read_line(L, f, false);
		n = first + 1;
	} else {
		luaL_checkstack(L, top - first + LUA_MINSTACK, "too many arguments");
		for (; n <= top && ok; ++n) {
			if (lua_type(L, n) == LUA_TNUMBER) {
				const lua_Integer count = lua_tointeger(L, n);
				if (count <= 0) {
					// The end of the file as `feof` knows it: no byte is read ahead.
					lua_pushliteral(L, "");
					ok = std::feof(f) == 0;
				} else {
					ok = read_bytes(L, f, static_cast<std::size_t>(count));
				}
				continue;
			}
			const char* p = luaL_checkstring(L, n);
			if (*p == '*')
				++p;
			if (*p == 'l' || *p == 'L')
				ok = read_line(L, f, *p == 'L');
			else if (*p == 'a')
				ok = (read_bytes(L, f, SIZE_MAX), true);
			else
				return luaL_argerror(L, n, "invalid format (\"l\", \"L\", \"a\" or a byte count)");
		}
	}
	if (std::ferror(f) != 0)
		return luaL_fileresult(L, 0, nullptr);
	if (!ok) {
		lua_pop(L, 1);
		lua_pushnil(L);
	}
	return n - first;
}

// --- standard input, inside a builtin (#388) ----------------------------------
//
// The same formats and "n", over the builtin's fd 0 (builtin_input.h). Each
// answers what ended it, with its value pushed: `bytes` for a value, `end` for
// none.

using got = builtin_input::got;

got input_line(lua_State* L, builtin_input& in, bool keep_newline, bool ahead) {
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	bool any = false;
	std::size_t seen = 0; // what is held and has no newline in it
	for (;;) {
		const std::string_view held = in.held();
		const std::size_t at = held.find('\n', seen);
		if (at != std::string_view::npos) {
			luaL_addlstring(&b, held.data(), at + (keep_newline ? 1 : 0));
			in.take(at + 1);
			luaL_pushresult(&b);
			return got::bytes;
		}
		seen = held.size();
		if (seen == builtin_input::kBlock) {
			luaL_addlstring(&b, held.data(), seen);
			in.take(seen);
			any = true;
			seen = 0;
		}
		if (const got answer = in.fill(1, ahead); answer != got::bytes) {
			if (answer != got::end)
				return answer;
			luaL_addlstring(&b, in.held().data(), seen);
			in.take(seen);
			luaL_pushresult(&b);
			return any || seen != 0 ? got::bytes : got::end;
		}
	}
}

// Up to `count` bytes (SIZE_MAX: the rest).
got input_bytes(lua_State* L, builtin_input& in, std::size_t count) {
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	bool any = false;
	while (count != 0) {
		if (in.held().empty()) {
			const got answer = in.fill(count, false);
			if (answer == got::end)
				break;
			if (answer != got::bytes)
				return answer;
		}
		const std::string_view held = in.held().substr(0, count);
		luaL_addlstring(&b, held.data(), held.size());
		in.take(held.size());
		any = true;
		if (count != SIZE_MAX)
			count -= held.size();
	}
	luaL_pushresult(&b);
	return any ? got::bytes : got::end;
}

// A number as it is written in Lua, blanks before it skipped. The character
// that ends it stays held, for the builtin's next read. As much of it as could
// be a number is gone when it is none, as with C's `scanf`.
struct number_reader {
	static constexpr int kNone = -1;
	builtin_input& in;
	got ended = got::bytes;
	std::size_t length = 0;
	bool fits = true;
	char text[201];

	int peek() {
		if (in.held().empty() && (ended = in.fill(1, false)) != got::bytes)
			return kNone;
		return static_cast<unsigned char>(in.held()[0]);
	}
	void skip_blanks() {
		for (int c = peek(); c == ' ' || (c >= '\t' && c <= '\r'); c = peek())
			in.take(1);
	}
	// One of the two, taken.
	bool one_of(char a, char b) {
		const int c = peek();
		if (c != a && c != b)
			return false;
		keep(static_cast<char>(c));
		return true;
	}
	std::size_t digits(bool hex) {
		std::size_t n = 0;
		for (int c = peek(); (c >= '0' && c <= '9') || (hex && ((c | 32) >= 'a' && (c | 32) <= 'f'));
		     c = peek(), ++n)
			keep(static_cast<char>(c));
		return n;
	}
	void keep(char c) {
		in.take(1);
		if (length == sizeof text - 1)
			fits = false;
		else
			text[length++] = c;
	}
};

got input_number(lua_State* L, builtin_input& in) {
	number_reader r{.in = in};
	r.skip_blanks();
	(void)r.one_of('-', '+');
	bool hex = false;
	std::size_t digits = 0;
	if (r.one_of('0', '0')) {
		hex = r.one_of('x', 'X');
		digits = hex ? 0 : 1;
	}
	digits += r.digits(hex);
	if (r.one_of('.', '.'))
		digits += r.digits(hex);
	if (digits != 0 && (hex ? r.one_of('p', 'P') : r.one_of('e', 'E'))) {
		(void)r.one_of('-', '+');
		(void)r.digits(false);
	}
	if (r.ended == got::error || r.ended == got::cut)
		return r.ended;
	lua_pushlstring(L, r.text, r.length);
	if (!r.fits || lua_isnumber(L, -1) == 0)
		return got::end;
	const lua_Number value = lua_tonumber(L, -1);
	lua_pop(L, 1);
	lua_pushnumber(L, value);
	return got::bytes;
}

// The answer to a read that failed, or the raise that ends the builtin.
int input_failed(lua_State* L, got why) {
	if (why == got::cut)
		return raise_message(L, "interrupted");
	return luaL_fileresult(L, 0, nullptr);
}

// `io.stdin:read(...)` and `io.read(...)`.
int input_formats(lua_State* L, builtin_input& in, int first) {
	const int top = lua_gettop(L);
	luaL_checkstack(L, top - first + LUA_MINSTACK, "too many arguments");
	got answer = got::bytes;
	int n = first;
	do {
		if (n > top) {
			answer = input_line(L, in, false, false);
		} else if (lua_type(L, n) == LUA_TNUMBER) {
			const lua_Integer count = lua_tointeger(L, n);
			if (count > 0) {
				answer = input_bytes(L, in, static_cast<std::size_t>(count));
			} else {
				answer = in.probe();
				lua_pushliteral(L, "");
			}
		} else {
			const char* p = luaL_checkstring(L, n);
			if (*p == '*')
				++p;
			if (*p == 'l' || *p == 'L') {
				answer = input_line(L, in, *p == 'L', false);
			} else if (*p == 'n') {
				answer = input_number(L, in);
			} else if (*p == 'a') {
				answer = input_bytes(L, in, SIZE_MAX);
				if (answer == got::end)
					answer = got::bytes;
			} else {
				return luaL_argerror(L, n, "invalid format (\"l\", \"L\", \"n\", \"a\" or a byte count)");
			}
		}
		++n;
	} while (n <= top && answer == got::bytes);
	if (answer == got::error || answer == got::cut)
		return input_failed(L, answer);
	if (answer == got::end) {
		lua_pop(L, 1);
		lua_pushnil(L);
	}
	return n - first;
}

// `io.lines()` and `io.stdin:lines()`: the input of the call it is used in.
int input_lines_next(lua_State* L) {
	const got answer = input_line(L, input_or_raise(L), false, true);
	if (answer == got::bytes)
		return 1;
	if (answer == got::end)
		return 0;
	if (answer == got::error)
		return luaL_error(L, "%s", std::strerror(errno));
	return input_failed(L, answer);
}

int push_input_lines(lua_State* L, int at) {
	if (lua_gettop(L) > at)
		return luaL_argerror(L, at + 1, "lines reads lines; formats are not available in lesh");
	lua_pushcfunction(L, input_lines_next);
	return 1;
}

// LUA'S STDOUT IS FLUSHED WHEN LUA RETURNS TO THE SHELL (#316): set by every
// write to stdout here and by `print`, taken by each entry's way out
// (`entered`), which flushes only then. An entry that wrote nothing pays one
// load.
bool g_stdout_pending = false;

// See stdout_route: the context whose writer stdout goes through, or null.
const lesh_builtin_context* g_stdout_route = nullptr;

// `length` bytes of `s` to `f`, stdout through the route when there is one.
bool put_bytes(std::FILE* f, const char* s, std::size_t length) {
	if (f == stdout && g_stdout_route != nullptr) [[unlikely]]
		return g_stdout_route->write(g_stdout_route, 1, s, length) == 0;
	return std::fwrite(s, 1, length, f) == length;
}

bool write_values(lua_State* L, std::FILE* f, int first) {
	bool ok = true;
	for (int i = first, top = lua_gettop(L); i <= top; ++i) {
		std::size_t length = 0;
		const char* const s = luaL_checklstring(L, i, &length);
		ok = ok && put_bytes(f, s, length);
	}
	if (f == stdout)
		g_stdout_pending = true;
	return ok;
}

// `print`, as LuaJIT's (lib_base.c): each argument through the global
// `tostring`, tab-separated, a newline after. lesh's own so that it marks
// stdout pending like `io.write`.
int base_print(lua_State* L) {
	const int n = lua_gettop(L);
	lua_getglobal(L, "tostring");
	for (int i = 1; i <= n; ++i) {
		lua_pushvalue(L, -1);
		lua_pushvalue(L, i);
		lua_call(L, 1, 1);
		std::size_t length = 0;
		const char* const s = lua_tolstring(L, -1, &length);
		if (s == nullptr)
			return luaL_error(L, "'tostring' must return a string to 'print'");
		if (i > 1)
			(void)put_bytes(stdout, "\t", 1);
		(void)put_bytes(stdout, s, length);
		lua_pop(L, 1);
	}
	(void)put_bytes(stdout, "\n", 1);
	g_stdout_pending = true;
	return 0;
}

int close_handle(lua_State* L, file_handle* h) {
	if (h->standard) {
		lua_pushnil(L);
		lua_pushliteral(L, "cannot close standard file");
		return 2;
	}
	const bool ok = std::fclose(h->f) == 0;
	h->f = nullptr;
	return luaL_fileresult(L, ok, nullptr);
}

// Upvalue 1 the file, upvalue 2 whether to close it at the end.
int lines_next(lua_State* L) {
	auto* const h = static_cast<file_handle*>(lua_touserdata(L, lua_upvalueindex(1)));
	if (h->f == nullptr)
		return luaL_error(L, "file is already closed");
	if (read_line(L, h->f, false))
		return 1;
	if (std::ferror(h->f) != 0)
		return luaL_error(L, "%s", std::strerror(errno));
	if (lua_toboolean(L, lua_upvalueindex(2)) != 0) {
		std::fclose(h->f);
		h->f = nullptr;
	}
	return 0;
}

// Pushes the iterator over the file at `at`.
int push_lines(lua_State* L, int at, bool close_at_end) {
	if (lua_gettop(L) > at)
		return luaL_argerror(L, at + 1, "lines reads lines; formats are not available in lesh");
	lua_pushvalue(L, at);
	lua_pushboolean(L, close_at_end);
	lua_pushcclosure(L, lines_next, 2);
	return 1;
}

int file_read(lua_State* L) {
	std::FILE* const f = open_file(L, 1);
	return f != nullptr ? read_formats(L, f, 2) : input_formats(L, input_or_raise(L), 2);
}

int io_read(lua_State* L) { return input_formats(L, input_or_raise(L), 1); }

int file_write(lua_State* L) {
	std::FILE* const f = open_file(L, 1);
	if (f == nullptr) {
		errno = EBADF;
		return luaL_fileresult(L, 0, nullptr);
	}
	if (!write_values(L, f, 2))
		return luaL_fileresult(L, 0, nullptr);
	lua_settop(L, 1);
	return 1;
}

int file_lines(lua_State* L) {
	return open_file(L, 1) != nullptr ? push_lines(L, 1, false) : push_input_lines(L, 1);
}

int file_flush(lua_State* L) {
	std::FILE* const f = open_file(L, 1);
	return luaL_fileresult(L, f == nullptr || std::fflush(f) == 0, nullptr);
}

int file_close(lua_State* L) {
	(void)open_file(L, 1);
	return close_handle(L, static_cast<file_handle*>(lua_touserdata(L, 1)));
}

int file_gc(lua_State* L) {
	auto* const h = static_cast<file_handle*>(luaL_checkudata(L, 1, kFile));
	if (h->f != nullptr && !h->standard)
		std::fclose(h->f);
	h->f = nullptr;
	return 0;
}

int file_tostring(lua_State* L) {
	file_handle* const h = handle_at(L, 1);
	if (h->input)
		lua_pushliteral(L, "file (stdin)");
	else if (h->f == nullptr)
		lua_pushliteral(L, "file (closed)");
	else
		lua_pushfstring(L, "file (%p)", static_cast<void*>(h->f));
	return 1;
}

// "r", "w" or "a", then "+" and "b" each at most once.
bool valid_mode(const char* mode) {
	if (*mode != 'r' && *mode != 'w' && *mode != 'a')
		return false;
	bool plus = false, binary = false;
	for (++mode; *mode != '\0'; ++mode) {
		bool& seen = *mode == '+' ? plus : binary;
		if ((*mode != '+' && *mode != 'b') || seen)
			return false;
		seen = true;
	}
	return true;
}

int io_open(lua_State* L) {
	const char* const path = luaL_checkstring(L, 1);
	const char* const mode = luaL_optstring(L, 2, "r");
	if (!valid_mode(mode))
		return luaL_argerror(L, 2, "invalid mode");
	file_handle* const h = new_handle(L, nullptr, false);
	h->f = std::fopen(path, mode);
	return h->f != nullptr ? 1 : luaL_fileresult(L, 0, path);
}

// `io.lines(path)`, and `io.lines()`, which is a builtin's standard input.
int io_lines(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		(void)input_or_raise(L);
		return push_input_lines(L, 1);
	}
	const char* const path = luaL_checkstring(L, 1);
	file_handle* const h = new_handle(L, nullptr, false);
	h->f = std::fopen(path, "r");
	if (h->f == nullptr)
		return luaL_error(L, "%s: %s", path, std::strerror(errno));
	lua_replace(L, 1);
	return push_lines(L, 1, true);
}

int io_close(lua_State* L) {
	if (lua_isnoneornil(L, 1))
		return close_handle(L, static_cast<file_handle*>(lua_touserdata(L, lua_upvalueindex(1))));
	return file_close(L);
}

int io_type(lua_State* L) {
	luaL_checkany(L, 1);
	auto* const h = static_cast<file_handle*>(luaL_testudata(L, 1, kFile));
	if (luaL_testudata(L, 1, kInput) != nullptr)
		lua_pushliteral(L, "file");
	else if (h == nullptr)
		lua_pushnil(L);
	else if (h->f == nullptr)
		lua_pushliteral(L, "closed file");
	else
		lua_pushliteral(L, "file");
	return 1;
}

// Upvalue 1 is `io.stdout`, which `io.write` answers.
int io_write(lua_State* L) {
	if (!write_values(L, stdout, 1))
		return luaL_fileresult(L, 0, nullptr);
	lua_pushvalue(L, lua_upvalueindex(1));
	return 1;
}

int io_flush(lua_State* L) { return luaL_fileresult(L, std::fflush(stdout) == 0, nullptr); }

// `io.stdin.NAME`: a file handle's method, upvalue 1 the table of them. Any
// other name is a function that raises, outside a builtin: upvalue 2.
int input_index(lua_State* L) {
	lua_settop(L, 2);
	lua_rawget(L, lua_upvalueindex(1));
	if (lua_isnil(L, -1) && builtin_input::here() == nullptr)
		lua_pushvalue(L, lua_upvalueindex(2));
	return 1;
}

int input_call(lua_State* L) {
	(void)input_or_raise(L);
	return raise_message(L, "attempt to call io.stdin");
}

void open_io(lua_State* L) {
	static constexpr luaL_Reg kMethods[] = {
		{"close", file_close}, {"flush", file_flush}, {"lines", file_lines},
		{"read", file_read},   {"write", file_write}, {nullptr, nullptr},
	};
	luaL_newmetatable(L, kFile);
	lua_createtable(L, 0, 5);
	set_functions(L, kMethods);
	lua_setfield(L, -2, "__index");
	lua_pushcfunction(L, file_gc);
	lua_setfield(L, -2, "__gc");
	lua_pushcfunction(L, file_tostring);
	lua_setfield(L, -2, "__tostring");
	luaL_newmetatable(L, kInput);
	lua_getfield(L, -2, "__index");
	lua_pushstring(L, kStdin);
	lua_pushcclosure(L, blocked, 1);
	lua_pushcclosure(L, input_index, 2);
	lua_setfield(L, -2, "__index");
	lua_pushcfunction(L, input_call);
	lua_setfield(L, -2, "__call");
	lua_pushcfunction(L, file_tostring);
	lua_setfield(L, -2, "__tostring");
	lua_pop(L, 2);

	static constexpr luaL_Reg kIo[] = {
		{"flush", io_flush}, {"lines", io_lines}, {"open", io_open},
		{"read", io_read},   {"type", io_type},   {nullptr, nullptr},
	};
	lua_createtable(L, 0, 12);
	set_functions(L, kIo);
	new_handle(L, stdout, true);
	lua_pushvalue(L, -1);
	lua_pushcclosure(L, io_write, 1);
	lua_setfield(L, -3, "write");
	lua_pushvalue(L, -1);
	lua_pushcclosure(L, io_close, 1);
	lua_setfield(L, -3, "close");
	lua_setfield(L, -2, "stdout");
	new_handle(L, stderr, true);
	lua_setfield(L, -2, "stderr");
	set_blocked(L, "popen", "io.popen is not available in lesh; use lesh.run{...}");
	new_handle(L, nullptr, true)->input = true;
	luaL_getmetatable(L, kInput);
	lua_setmetatable(L, -2);
	lua_setfield(L, -2, "stdin");
	lua_setglobal(L, "io");
}

// --- package and require ----------------------------------------------------

// `require`'s first searcher: `package.preload[name]`. Upvalue 1 is `package`.
int search_preload(lua_State* L) {
	const char* const name = luaL_checkstring(L, 1);
	lua_getfield(L, lua_upvalueindex(1), "preload");
	if (!lua_istable(L, -1))
		return luaL_error(L, "'package.preload' must be a table");
	lua_getfield(L, -1, name);
	if (lua_isnil(L, -1))
		lua_pushfstring(L, "\n\tno field package.preload['%s']", name);
	return 1;
}

// The second: the config directory's lua/, through the bytecode cache.
// Upvalue 1 is the runtime.
int search_config(lua_State* L) {
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	std::size_t length = 0;
	const char* const name = luaL_checklstring(L, 1, &length);
	// Phase 2 (#361): the strings live and die in `find_module`.
	const int status = self->find_module(L, std::string_view{name, length});
	if (status == -1) {
		const tl::small_string& tried = self->module_search();
		lua_pushlstring(L, tried.data(), tried.size());
		return 1;
	}
	if (status != 0)
		return lua_error(L);
	interpret_only(L);
	return 1;
}

// What `package.loaded[name]` holds while `name` loads: a second `require` of
// it from inside its own load is a loop.
char g_loading;

bool is_loading(lua_State* L, int at) {
	return lua_islightuserdata(L, at) && lua_touserdata(L, at) == &g_loading;
}

// LuaJIT's `require`, over `package.loaders`. Upvalue 1 is `package`.
int require(lua_State* L) {
	const char* const name = luaL_checkstring(L, 1);
	lua_settop(L, 1);
	lua_getfield(L, LUA_REGISTRYINDEX, "_LOADED"); // 2
	lua_getfield(L, 2, name);
	if (lua_toboolean(L, -1) != 0) {
		if (is_loading(L, -1))
			return luaL_error(L, "loop or previous error loading module '%s'", name);
		return 1;
	}
	lua_getfield(L, lua_upvalueindex(1), "loaders"); // 4
	if (!lua_istable(L, -1))
		return luaL_error(L, "'package.loaders' must be a table");
	lua_pushliteral(L, ""); // 5: what each searcher tried
	for (int i = 1;; ++i) {
		lua_rawgeti(L, 4, i);
		if (lua_isnil(L, -1))
			return luaL_error(L, "module '%s' not found:%s", name, lua_tostring(L, 5));
		lua_pushstring(L, name);
		lua_call(L, 1, 1);
		if (lua_isfunction(L, -1))
			break;
		if (lua_isstring(L, -1) != 0)
			lua_concat(L, 2);
		else
			lua_pop(L, 1);
	}
	lua_pushlightuserdata(L, &g_loading);
	lua_setfield(L, 2, name);
	lua_pushstring(L, name);
	lua_call(L, 1, 1);
	if (!lua_isnil(L, -1))
		lua_setfield(L, 2, name);
	lua_getfield(L, 2, name);
	if (is_loading(L, -1)) {
		lua_pushboolean(L, 1);
		lua_pushvalue(L, -1);
		lua_setfield(L, 2, name);
	}
	return 1;
}

void open_package(lua_State* L, runtime& self, const char* path) {
	lua_createtable(L, 0, 4);
	luaL_findtable(L, LUA_REGISTRYINDEX, "_LOADED", 16);
	lua_setfield(L, -2, "loaded");
	luaL_findtable(L, LUA_REGISTRYINDEX, "_PRELOAD", 4);
	lua_setfield(L, -2, "preload");
	lua_pushstring(L, path);
	lua_setfield(L, -2, "path");
	lua_createtable(L, 2, 0);
	lua_pushvalue(L, -2);
	lua_pushcclosure(L, search_preload, 1);
	lua_rawseti(L, -2, 1);
	lua_pushlightuserdata(L, &self);
	lua_pushcclosure(L, search_config, 1);
	lua_rawseti(L, -2, 2);
	lua_setfield(L, -2, "loaders");
	lua_pushvalue(L, -1);
	lua_pushcclosure(L, require, 1);
	lua_setglobal(L, "require");
	// `package.loaded.package`, as LuaJIT's luaL_register would have it.
	luaL_findtable(L, LUA_REGISTRYINDEX, "_LOADED", 16);
	lua_pushvalue(L, -2);
	lua_setfield(L, -2, "package");
	lua_pop(L, 1);
	lua_setglobal(L, "package");
}

} // namespace

stdout_route::stdout_route(const lesh_builtin_context* to) noexcept : _outer(g_stdout_route) {
	g_stdout_route = to;
}

stdout_route::~stdout_route() { g_stdout_route = _outer; }

void flush_lua_stdout() noexcept {
	if (!g_stdout_pending)
		return;
	g_stdout_pending = false;
	std::fflush(stdout);
}

void open_libraries(lua_State* L, runtime& self, const char* path) {
	static constexpr luaL_Reg kLuaJit[] = {
		{"", luaopen_base},
		{LUA_TABLIBNAME, luaopen_table},
		{LUA_STRLIBNAME, luaopen_string},
		{LUA_MATHLIBNAME, luaopen_math},
		{LUA_DBLIBNAME, luaopen_debug},
		{LUA_BITLIBNAME, luaopen_bit},
		{LUA_JITLIBNAME, luaopen_jit},
	};
	// As `luaL_openlibs` opens each: called, so the library has a C frame.
	for (const luaL_Reg& lib : kLuaJit) {
		lua_pushcfunction(L, lib.func);
		lua_pushstring(L, lib.name);
		lua_call(L, 1, 0);
	}
	lua_pushcfunction(L, base_print);
	lua_setglobal(L, "print");
	open_package(L, self, path);
	preload_sound(L, self);
	open_io(L);
	open_os(L, self);
	// `package.loaded.io` and `.os`, as their luaL_register would have it.
	luaL_findtable(L, LUA_REGISTRYINDEX, "_LOADED", 16);
	lua_getglobal(L, "io");
	lua_setfield(L, -2, "io");
	lua_getglobal(L, "os");
	lua_setfield(L, -2, "os");
	lua_pop(L, 1);
}

} // namespace lesh::lua
