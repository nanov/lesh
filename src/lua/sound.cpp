#include "lua/sound.h"

#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"
#include "sound/engine.h"
#include "sound/note.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string_view>

// See sound.h. Every function here is a lua_CFunction whose upvalue 1 is the
// runtime. They hold nothing that needs destroying when a `luaL_error` unwinds
// through them (ADR-0013's rule for raising C frames): plain numbers only.

namespace lesh::lua {

namespace {

constexpr double kDefaultSeconds = 0.3;
constexpr double kMaxSeconds = 60;
constexpr float kDefaultVelocity = 0.8f;
constexpr double kDefaultTempo = 120;

bool enabled(lua_State* L) {
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	return self->shell().sound_enabled();
}

// A pitch: a note string as the builtin reads one, or a MIDI number.
double check_pitch(lua_State* L, int at, const char* who) {
	if (lua_type(L, at) == LUA_TNUMBER) {
		const double midi = lua_tonumber(L, at);
		if (!(midi >= 0 && midi <= 127))
			luaL_error(L, "%s: MIDI note %f is outside 0 to 127", who, midi);
		return sound::midi_to_hz(midi);
	}
	if (lua_type(L, at) == LUA_TSTRING) {
		std::size_t length = 0;
		const char* const text = lua_tolstring(L, at, &length);
		if (const auto hz = sound::parse_note({text, length}); hz)
			return *hz;
		luaL_error(L, "%s: bad note '%s'", who, text);
	}
	luaL_error(L, "%s: expected a note (a name like 'C4', 'A#3', '440hz', or a MIDI number), not %s",
	           who, luaL_typename(L, at));
	return 0;
}

double opt_positive(lua_State* L, int at, const char* who, const char* what, double fallback,
                    double most) {
	if (lua_isnoneornil(L, at))
		return fallback;
	if (lua_type(L, at) != LUA_TNUMBER)
		luaL_error(L, "%s: %s must be a number, not %s", who, what, luaL_typename(L, at));
	const double value = lua_tonumber(L, at);
	if (!(value > 0 && value <= most))
		luaL_error(L, "%s: %s must be above 0 and at most %f", who, what, most);
	return value;
}

float opt_level(lua_State* L, int at, const char* who, const char* what, float fallback) {
	if (lua_isnoneornil(L, at))
		return fallback;
	if (lua_type(L, at) != LUA_TNUMBER)
		luaL_error(L, "%s: %s must be a number from 0 to 1, not %s", who, what,
		           luaL_typename(L, at));
	const double value = lua_tonumber(L, at);
	if (!(value >= 0 && value <= 1))
		luaL_error(L, "%s: %s must be from 0 to 1", who, what);
	return static_cast<float>(value);
}

sound::wave opt_wave(lua_State* L, int at, const char* who) {
	if (lua_isnoneornil(L, at))
		return sound::wave::sine;
	if (lua_type(L, at) == LUA_TSTRING) {
		std::size_t length = 0;
		const char* const text = lua_tolstring(L, at, &length);
		if (const auto w = sound::parse_wave({text, length}); w)
			return *w;
		luaL_error(L, "%s: unknown wave '%s' (sine, square, triangle, saw or noise)", who, text);
	}
	luaL_error(L, "%s: wave must be a string, not %s", who, luaL_typename(L, at));
	return sound::wave::sine;
}

// The table form: `{ "C4", dur = 0.3, wave = "sine", vel = 0.8 }` is spread
// onto the stack as the positional form would have it - the note, then each
// named field in `names` order - so one reader serves both. A key the
// function does not take raises.
void spread(lua_State* L, const char* who, std::initializer_list<const char*> names) {
	if (lua_type(L, 1) != LUA_TTABLE)
		return;
	lua_settop(L, 1);
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		lua_pop(L, 1);
		bool known = lua_type(L, -1) == LUA_TNUMBER && lua_tonumber(L, -1) == 1;
		if (!known && lua_type(L, -1) == LUA_TSTRING) {
			const char* const key = lua_tostring(L, -1);
			for (const char* name : names)
				known = known || std::strcmp(key, name) == 0;
		}
		if (!known) {
			lua_pushvalue(L, -1);
			const char* const shown = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1)
			                                                         : luaL_typename(L, -1);
			luaL_error(L, "%s: unknown field '%s'", who, shown);
		}
	}
	lua_rawgeti(L, 1, 1);
	for (const char* name : names)
		lua_getfield(L, 1, name);
	lua_remove(L, 1);
}

// note{ "C4", dur =, wave =, vel = } or note("C4", dur, wave, vel)
int l_note(lua_State* L) {
	constexpr const char* who = "lesh.sound.note";
	spread(L, who, {"dur", "wave", "vel"});
	const double hz = check_pitch(L, 1, who);
	const double seconds = opt_positive(L, 2, who, "dur", kDefaultSeconds, kMaxSeconds);
	const sound::wave shape = opt_wave(L, 3, who);
	const float velocity = opt_level(L, 4, who, "vel", kDefaultVelocity);
	lua_pushboolean(L, enabled(L) && sound::note(hz, seconds, shape, velocity) ? 1 : 0);
	return 1;
}

// tone(hz, dur, wave, vel)
int l_tone(lua_State* L) {
	constexpr const char* who = "lesh.sound.tone";
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "%s: frequency must be a number of Hz, not %s", who, luaL_typename(L, 1));
	const double hz = lua_tonumber(L, 1);
	if (!(hz >= 1 && hz <= 22000))
		luaL_error(L, "%s: frequency must be from 1 to 22000 Hz", who);
	const double seconds = opt_positive(L, 2, who, "dur", kDefaultSeconds, kMaxSeconds);
	const sound::wave shape = opt_wave(L, 3, who);
	const float velocity = opt_level(L, 4, who, "vel", kDefaultVelocity);
	lua_pushboolean(L, enabled(L) && sound::note(hz, seconds, shape, velocity) ? 1 : 0);
	return 1;
}

// note_on{ "C4", wave =, vel = } or note_on("C4", wave, vel) -> handle or false
int l_note_on(lua_State* L) {
	constexpr const char* who = "lesh.sound.note_on";
	spread(L, who, {"wave", "vel"});
	const double hz = check_pitch(L, 1, who);
	const sound::wave shape = opt_wave(L, 2, who);
	const float velocity = opt_level(L, 3, who, "vel", kDefaultVelocity);
	const uint32_t handle = enabled(L) ? sound::note_on(hz, shape, velocity) : 0;
	if (handle == 0)
		lua_pushboolean(L, 0);
	else
		lua_pushinteger(L, static_cast<lua_Integer>(handle));
	return 1;
}

// note_off(handle)
int l_note_off(lua_State* L) {
	constexpr const char* who = "lesh.sound.note_off";
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "%s: expected the handle note_on answered, not %s", who, luaL_typename(L, 1));
	const double handle = lua_tonumber(L, 1);
	if (!(handle >= 1 && handle <= 0x7fffffff && handle == std::floor(handle)))
		luaL_error(L, "%s: not a handle: %f", who, handle);
	lua_pushboolean(L, enabled(L) && sound::note_off(static_cast<uint32_t>(handle)) ? 1 : 0);
	return 1;
}

// tune("C4 E4 G4:2", { tempo =, wave =, vel = })
int l_tune(lua_State* L) {
	constexpr const char* who = "lesh.sound.tune";
	std::size_t length = 0;
	if (lua_type(L, 1) != LUA_TSTRING)
		luaL_error(L, "%s: expected a tune string like 'C4 E4 G4:2', not %s", who,
		           luaL_typename(L, 1));
	const char* const text = lua_tolstring(L, 1, &length);
	if (!lua_isnoneornil(L, 2) && lua_type(L, 2) != LUA_TTABLE)
		luaL_error(L, "%s: options must be a table, not %s", who, luaL_typename(L, 2));
	double tempo = kDefaultTempo;
	sound::wave shape = sound::wave::sine;
	float velocity = kDefaultVelocity;
	if (lua_type(L, 2) == LUA_TTABLE) {
		lua_pushnil(L);
		while (lua_next(L, 2) != 0) {
			lua_pop(L, 1);
			const bool known = lua_type(L, -1) == LUA_TSTRING &&
			                   (std::strcmp(lua_tostring(L, -1), "tempo") == 0 ||
			                    std::strcmp(lua_tostring(L, -1), "wave") == 0 ||
			                    std::strcmp(lua_tostring(L, -1), "vel") == 0);
			if (!known) {
				lua_pushvalue(L, -1);
				luaL_error(L, "%s: unknown option '%s'", who,
				           lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1)
				                                          : luaL_typename(L, -1));
			}
		}
		lua_settop(L, 2);
		lua_getfield(L, 2, "tempo");
		lua_getfield(L, 2, "wave");
		lua_getfield(L, 2, "vel");
		tempo = opt_positive(L, 3, who, "tempo", kDefaultTempo, 3600);
		shape = opt_wave(L, 4, who);
		velocity = opt_level(L, 5, who, "vel", kDefaultVelocity);
	}
	sound::tune_step steps[sound::kMaxTuneSteps];
	const sound::tune_parse parsed = sound::parse_tune({text, length}, steps);
	if (!parsed.ok) {
		if (parsed.bad.empty())
			luaL_error(L, "%s: a tune is 1 to %d notes", who, static_cast<int>(sound::kMaxTuneSteps));
		lua_pushlstring(L, parsed.bad.data(), parsed.bad.size());
		luaL_error(L, "%s: bad note in tune: '%s'", who, lua_tostring(L, -1));
	}
	lua_pushboolean(L, enabled(L) && sound::tune({steps, parsed.count}, tempo, shape, velocity)
	                       ? 1 : 0);
	return 1;
}

// stop() stops everything; stop(handle) what one handle names - a file
// playing or a held note.
int l_stop(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		lua_pushboolean(L, enabled(L) && sound::stop() ? 1 : 0);
		return 1;
	}
	constexpr const char* who = "lesh.sound.stop";
	if (lua_type(L, 1) != LUA_TNUMBER)
		luaL_error(L, "%s: expected a handle, not %s", who, luaL_typename(L, 1));
	const double handle = lua_tonumber(L, 1);
	if (!(handle >= 1 && handle <= 0xffffffffu && handle == std::floor(handle)))
		luaL_error(L, "%s: not a handle: %f", who, handle);
	lua_pushboolean(L, enabled(L) && sound::stop(static_cast<uint32_t>(handle)) ? 1 : 0);
	return 1;
}

// One warning, at the caller's line, through the shell's report.
void warn_at_caller(lua_State* L, const char* who, const char* subject, std::size_t subject_length,
                    const char* why) {
	luaL_where(L, 1);
	lua_pushlstring(L, subject, subject_length);
	lua_pushfstring(L, "%s%s: %s: %s", lua_tostring(L, -2), who, lua_tostring(L, -1), why);
	std::size_t n = 0;
	const char* const text = lua_tolstring(L, -1, &n);
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	(void)lesh_report(lesh::runtime::abi_handle(self->shell()), text, n);
	lua_pop(L, 3);
}

const char* check_path(lua_State* L, const char* who, std::size_t& length) {
	if (lua_type(L, 1) != LUA_TSTRING)
		luaL_error(L, "%s: expected a path, not %s", who, luaL_typename(L, 1));
	return lua_tolstring(L, 1, &length);
}

// play(path) -> handle; false with no sound; nil and the reason when the file
// cannot be played.
int l_play(lua_State* L) {
	std::size_t length = 0;
	const char* const path = check_path(L, "lesh.sound.play", length);
	if (!enabled(L)) {
		lua_pushboolean(L, 0);
		return 1;
	}
	const char* why = nullptr;
	const char* font_why = nullptr;
	const uint32_t handle = sound::play({path, length}, why, font_why);
	if (font_why != nullptr) {
		const std::string_view font = sound::soundfont();
		warn_at_caller(L, "lesh.sound.play", font.data(), font.size(), font_why);
	}
	if (handle != 0) {
		lua_pushinteger(L, static_cast<lua_Integer>(handle));
		return 1;
	}
	if (why == nullptr) {
		lua_pushboolean(L, 0);
		return 1;
	}
	lua_pushnil(L);
	lua_pushstring(L, why);
	return 2;
}

// soundfont(path) -> true, or false with one warning when there is no such
// file; soundfont() -> the path named, or nil. Reads nothing: the first song
// that needs the font loads it (play), so init.lua can call this every start.
int l_soundfont(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		const std::string_view path = sound::soundfont();
		if (path.empty())
			lua_pushnil(L);
		else
			lua_pushlstring(L, path.data(), path.size());
		return 1;
	}
	constexpr const char* who = "lesh.sound.soundfont";
	std::size_t length = 0;
	const char* const path = check_path(L, who, length);
	// The held option, not the detected one: detection loads the platform's
	// audio library, which this call must not.
	auto* const self = static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
	if (!self->shell().opts().sound) {
		lua_pushboolean(L, 0);
		return 1;
	}
	const char* why = nullptr;
	if (sound::load_soundfont({path, length}, why)) {
		lua_pushboolean(L, 1);
		return 1;
	}
	if (why != nullptr)
		warn_at_caller(L, who, path, length, why);
	lua_pushboolean(L, 0);
	return 1;
}

// volume(v) -> bool; volume() -> the current volume
int l_volume(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		lua_pushnumber(L, static_cast<lua_Number>(sound::volume()));
		return 1;
	}
	const float value = opt_level(L, 1, "lesh.sound.volume", "volume", 1.0f);
	lua_pushboolean(L, enabled(L) && sound::set_volume(value) ? 1 : 0);
	return 1;
}

int l_available(lua_State* L) {
	lua_pushboolean(L, enabled(L) ? 1 : 0);
	return 1;
}

constexpr luaL_Reg kFunctions[] = {
	{"note", l_note},         {"tone", l_tone},   {"note_on", l_note_on},
	{"note_off", l_note_off}, {"tune", l_tune},   {"stop", l_stop},
	{"volume", l_volume},     {"available", l_available}, {"play", l_play},
	{"soundfont", l_soundfont},
};

// The preload loader: builds the module. Upvalue 1 is the runtime.
int open_sound(lua_State* L) {
	lua_createtable(L, 0, static_cast<int>(std::size(kFunctions)));
	for (const luaL_Reg& f : kFunctions) {
		lua_pushvalue(L, lua_upvalueindex(1));
		lua_pushcclosure(L, f.func, 1);
		lua_setfield(L, -2, f.name);
	}
	return 1;
}

} // namespace

void preload_sound(lua_State* L, runtime& self) {
	luaL_findtable(L, LUA_REGISTRYINDEX, "_PRELOAD", 4);
	lua_pushlightuserdata(L, &self);
	lua_pushcclosure(L, open_sound, 1);
	lua_setfield(L, -2, "lesh.sound");
	lua_pop(L, 1);
}

void push_sound(lua_State* L) {
	luaL_findtable(L, LUA_REGISTRYINDEX, "_LOADED", 16);
	lua_getfield(L, -1, "lesh.sound");
	if (lua_istable(L, -1)) {
		lua_remove(L, -2);
		return;
	}
	lua_pop(L, 1);
	luaL_findtable(L, LUA_REGISTRYINDEX, "_PRELOAD", 4);
	lua_getfield(L, -1, "lesh.sound");
	lua_remove(L, -2);
	lua_pushliteral(L, "lesh.sound");
	lua_call(L, 1, 1);
	lua_pushvalue(L, -1);
	lua_setfield(L, -3, "lesh.sound");
	lua_remove(L, -2);
}

} // namespace lesh::lua
