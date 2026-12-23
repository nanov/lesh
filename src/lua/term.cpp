#include "lua/term.h"

#include "lua/key_bindings.h"
#include "lua/protected.h"
#include "ui/terminal_caps.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cmath>
#include <cstring>
#include <string_view>

// See term.h.

namespace lesh::lua {

namespace {

// THE FIELDS, in `pairs` order. Their names are the strings table's first
// entries, so a field's number is its name's index there.
enum field : int {
	f_none,
	f_host,
	f_answered,
	f_version,
	f_color_scheme,
	f_truecolor,
	f_kitty_keyboard,
	f_synchronized_output,
	f_grapheme_clusters,
	f_color_scheme_reports,
	f_focus_reporting,
	f_sgr_mouse,
	f_clipboard,
	kFields = f_clipboard,
};

constexpr std::string_view kFieldNames[kFields] = {
	"host",
	"answered",
	"version",
	"color_scheme",
	"truecolor",
	"kitty_keyboard",
	"synchronized_output",
	"grapheme_clusters",
	"color_scheme_reports",
	"focus_reporting",
	"sgr_mouse",
	"clipboard",
};

// `terminal_host`'s numbers, appended to and never renumbered (terminal_host.h).
constexpr std::string_view kHostNames[] = {"unknown", "rex",   "ghostty", "kitty",
                                           "other",   "iterm", "wezterm"};
constexpr int kHosts = static_cast<int>(std::size(kHostNames));

// The rest of the strings table, after the field names.
constexpr int kHostBase = kFields;                // + host's number + 1
constexpr int kCapabilityBase = kHostBase + kHosts;  // + unknown/no/yes + 1
constexpr int kDark = kCapabilityBase + 4;
constexpr int kLight = kDark + 1;
constexpr int kVersion = kLight + 1;              // XTVERSION's text, kept
constexpr int kStrings = kVersion;

constexpr std::string_view kCapabilityNames[] = {"unknown", "no", "yes"};

constexpr const char* kCapsKey = "lesh.term.caps";
constexpr const char* kTermKey = "lesh.term";
constexpr const char* kCapsMeta = "lesh.term.caps.meta";

// The userdata's block: where the caps come from, and the text the kept
// version string was made from.
struct caps_view {
	key_bindings* bindings;
	std::uint8_t version_size;
	char version[sizeof(ui::terminal_caps::version)];
};

const ui::terminal_caps& caps_of(const caps_view& view) noexcept {
	static const ui::terminal_caps none{};
	const binding_host* const host = view.bindings->host();
	const ui::terminal_caps* const caps = host != nullptr ? host->terminal_caps() : nullptr;
	return caps != nullptr ? *caps : none;
}

// The field a key names, or `f_none`. Length first, then the bytes: no hash,
// no allocation, a dozen candidates at most and usually one.
int field_of(std::string_view key) noexcept {
	for (int f = 0; f < kFields; ++f)
		if (kFieldNames[f].size() == key.size()
		    && std::memcmp(kFieldNames[f].data(), key.data(), key.size()) == 0)
			return f + 1;
	return f_none;
}

// Pushes the value of field `f`. `strings` is the strings table's index.
void push_field(lua_State* L, caps_view& view, int f, int strings) {
	const ui::terminal_caps& caps = caps_of(view);
	const auto capability = [&](ui::capability c) {
		lua_rawgeti(L, strings, kCapabilityBase + 1 + static_cast<int>(c));
	};
	switch (f) {
	case f_host: {
		const int host = static_cast<int>(caps.host);
		lua_rawgeti(L, strings, kHostBase + 1 + (host < kHosts ? host : 0));
		break;
	}
	case f_answered:
		lua_pushboolean(L, caps.answered ? 1 : 0);
		break;
	case f_version: {
		// MADE ONCE PER CHANGE: the terminal's text is the one string not known
		// in advance, so the view keeps the last one it made and the bytes it
		// made it from.
		const std::string_view now = caps.version_text();
		if (now != std::string_view{view.version, view.version_size}) {
			lua_pushlstring(L, now.data(), now.size());
			lua_rawseti(L, strings, kVersion);
			std::memcpy(view.version, now.data(), now.size());
			view.version_size = static_cast<std::uint8_t>(now.size());
		}
		lua_rawgeti(L, strings, kVersion);
		break;
	}
	case f_color_scheme:
		lua_rawgeti(L, strings,
		            caps.color_scheme == 1   ? kDark
		            : caps.color_scheme == 2 ? kLight
		                                     : kCapabilityBase + 1);
		break;
	case f_truecolor:
		lua_pushboolean(L, caps.truecolor ? 1 : 0);
		break;
	case f_kitty_keyboard: capability(caps.kitty_keyboard); break;
	case f_synchronized_output: capability(caps.synchronized_output); break;
	case f_grapheme_clusters: capability(caps.grapheme_clusters); break;
	case f_color_scheme_reports: capability(caps.color_scheme_reports); break;
	case f_focus_reporting: capability(caps.focus_reporting); break;
	case f_sgr_mouse: capability(caps.sgr_mouse); break;
	case f_clipboard: capability(caps.clipboard); break;
	default: lua_pushnil(L); break;
	}
}

// __index(view, key). Upvalue 1 is the strings table.
int caps_index(lua_State* L) {
	auto* const view = static_cast<caps_view*>(lua_touserdata(L, 1));
	int f = f_none;
	if (lua_type(L, 2) == LUA_TSTRING) {
		std::size_t n = 0;
		const char* const key = lua_tolstring(L, 2, &n);
		f = field_of(std::string_view{key, n});
	}
	if (f == f_none) {
		if (lua_type(L, 2) == LUA_TSTRING)
			return luaL_error(L, "lesh.term.caps: no field '%s'", lua_tostring(L, 2));
		return luaL_error(L, "lesh.term.caps: a field name is a string, not %s",
		                  luaL_typename(L, 2));
	}
	push_field(L, *view, f, lua_upvalueindex(1));
	return 1;
}

int caps_newindex(lua_State* L) {
	return luaL_error(L, "lesh.term.caps is read-only");
}

// The `pairs` step: the field after `key` and its value, nil after the last.
// Upvalue 1 is the strings table; the names it answers are the kept ones.
int caps_next(lua_State* L) {
	auto* const view = static_cast<caps_view*>(luaL_checkudata(L, 1, kCapsMeta));
	int f = f_host;
	if (!lua_isnil(L, 2)) {
		std::size_t n = 0;
		const char* const key = lua_type(L, 2) == LUA_TSTRING ? lua_tolstring(L, 2, &n) : nullptr;
		const int at = key != nullptr ? field_of(std::string_view{key, n}) : f_none;
		if (at == f_none)
			return luaL_error(L, "lesh.term.caps: invalid key to 'next'");
		f = at + 1;
	}
	if (f > kFields) {
		lua_pushnil(L);
		return 1;
	}
	lua_rawgeti(L, lua_upvalueindex(1), f);
	push_field(L, *view, f, lua_upvalueindex(1));
	return 2;
}

// __pairs(view): the step above, the view, nil. Upvalue 1 is the step,
// made once with the view.
int caps_pairs(lua_State* L) {
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_pushvalue(L, 1);
	lua_pushnil(L);
	return 3;
}

int caps_tostring(lua_State* L) {
	lua_pushliteral(L, "lesh.term.caps");
	return 1;
}

// A byte `text` may not hold: a C0 control or DEL (ESC and BEL end the
// sequence; CAN and SUB abort it), a C1 control as UTF-8 (U+0080..U+009F),
// or a byte that is not where UTF-8 puts it - a bare 0x9C is ST to a terminal
// reading eight-bit controls. Answers the offset of the first, or npos.
std::size_t first_forbidden(std::string_view text) noexcept {
	const auto* const bytes = reinterpret_cast<const unsigned char*>(text.data());
	const std::size_t n = text.size();
	for (std::size_t i = 0; i < n;) {
		const unsigned char b = bytes[i];
		if (b < 0x20 || b == 0x7F)
			return i;
		if (b < 0x80) {
			++i;
			continue;
		}
		const std::size_t length = b >= 0xF0 && b <= 0xF4 ? 4 : b >= 0xE0 ? 3 : b >= 0xC2 ? 2 : 0;
		if (length == 0 || b > 0xF4 || i + length > n)
			return i;
		if (b == 0xC2 && bytes[i + 1] < 0xA0)
			return i;  // U+0080..U+009F
		for (std::size_t k = 1; k < length; ++k)
			if ((bytes[i + k] & 0xC0) != 0x80)
				return i;
		i += length;
	}
	return std::string_view::npos;
}

// lesh.term.osc(n, text) -> boolean. Upvalue 1 is the key bindings.
int term_osc(lua_State* L) {
	auto& bindings = *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(1)));
	const lua_Number number = lua_type(L, 1) == LUA_TNUMBER ? lua_tonumber(L, 1) : -1;
	if (!(number >= 0 && number <= 4294967295.0 && std::floor(number) == number))
		return luaL_error(L, "lesh.term.osc: n must be a non-negative integer, not %s",
		                  lua_type(L, 1) == LUA_TNUMBER ? lua_tostring(L, 1) : luaL_typename(L, 1));
	if (lua_type(L, 2) != LUA_TSTRING)
		return luaL_error(L, "lesh.term.osc: text must be a string, not %s", luaL_typename(L, 2));
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, 2, &length);
	const std::string_view body{text, length};
	if (const std::size_t at = first_forbidden(body); at != std::string_view::npos)
		return luaL_error(L, "lesh.term.osc: text holds a control byte (0x%02X) at %d",
		                  static_cast<unsigned>(static_cast<unsigned char>(body[at])),
		                  static_cast<int>(at + 1));
	binding_host* const host = bindings.host();
	const bool written = host != nullptr && host->write_osc(static_cast<std::uint32_t>(number), body);
	lua_pushboolean(L, written ? 1 : 0);
	return 1;
}

// lesh.term.clipboard(text) -> true | false, reason. Upvalue 1 is the key
// bindings, 2 to 5 the reasons, made once with the closure so that a refusal
// allocates nothing. Any bytes: base64 carries them. The host encodes, caps
// and gates.
int term_clipboard(lua_State* L) {
	auto& bindings = *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(1)));
	if (lua_type(L, 1) != LUA_TSTRING)
		return luaL_error(L, "lesh.term.clipboard: text must be a string, not %s",
		                  luaL_typename(L, 1));
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, 1, &length);
	binding_host* const host = bindings.host();
	const clipboard_outcome outcome = host != nullptr
	                                      ? host->write_clipboard(std::string_view{text, length})
	                                      : clipboard_outcome::no_terminal;
	if (outcome == clipboard_outcome::written) {
		lua_pushboolean(L, 1);
		return 1;
	}
	lua_pushboolean(L, 0);
	lua_pushvalue(L, lua_upvalueindex(outcome == clipboard_outcome::too_large       ? 3
	                                  : outcome == clipboard_outcome::not_supported ? 4
	                                  : outcome == clipboard_outcome::turned_off    ? 5
	                                                                                : 2));
	return 2;
}

void push_string(lua_State* L, std::string_view s) { lua_pushlstring(L, s.data(), s.size()); }

} // namespace

void push_term_caps(lua_State* L, key_bindings& bindings) {
	lua_getfield(L, LUA_REGISTRYINDEX, kCapsKey);
	if (lua_isuserdata(L, -1))
		return;
	lua_pop(L, 1);

	// THE STRINGS, made here and referenced for the state's life.
	lua_createtable(L, kStrings, 0);
	const int strings = lua_gettop(L);
	for (int f = 0; f < kFields; ++f) {
		push_string(L, kFieldNames[f]);
		lua_rawseti(L, strings, f + 1);
	}
	for (int h = 0; h < kHosts; ++h) {
		push_string(L, kHostNames[h]);
		lua_rawseti(L, strings, kHostBase + 1 + h);
	}
	for (int c = 0; c < 3; ++c) {
		push_string(L, kCapabilityNames[c]);
		lua_rawseti(L, strings, kCapabilityBase + 1 + c);
	}
	lua_pushliteral(L, "dark");
	lua_rawseti(L, strings, kDark);
	lua_pushliteral(L, "light");
	lua_rawseti(L, strings, kLight);
	lua_pushliteral(L, "");
	lua_rawseti(L, strings, kVersion);

	auto* const view = static_cast<caps_view*>(lua_newuserdata(L, sizeof(caps_view)));
	view->bindings = &bindings;
	view->version_size = 0;
	const int ud = lua_gettop(L);
	luaL_newmetatable(L, kCapsMeta);
	lua_pushvalue(L, strings);
	lua_pushcclosure(L, caps_index, 1);
	raw_set_field(L, -2, "__index");
	lua_pushcfunction(L, caps_newindex);
	raw_set_field(L, -2, "__newindex");
	lua_pushvalue(L, strings);
	lua_pushcclosure(L, caps_next, 1);
	lua_pushcclosure(L, caps_pairs, 1);
	raw_set_field(L, -2, "__pairs");
	lua_pushcfunction(L, caps_tostring);
	raw_set_field(L, -2, "__tostring");
	// Its metatable is not the user's to read or replace.
	lua_pushliteral(L, "lesh.term.caps");
	raw_set_field(L, -2, "__metatable");
	lua_setmetatable(L, ud);
	lua_pushvalue(L, ud);
	lua_setfield(L, LUA_REGISTRYINDEX, kCapsKey);
	lua_remove(L, strings);
}

void push_term(lua_State* L, key_bindings& bindings) {
	lua_getfield(L, LUA_REGISTRYINDEX, kTermKey);
	if (lua_istable(L, -1))
		return;
	lua_pop(L, 1);
	lua_createtable(L, 0, 5);
	push_term_caps(L, bindings);
	raw_set_field(L, -2, "caps");
	lua_pushlightuserdata(L, &bindings);
	lua_pushcclosure(L, term_osc, 1);
	raw_set_field(L, -2, "osc");
	lua_pushlightuserdata(L, &bindings);
	lua_pushliteral(L, "no terminal");
	lua_pushliteral(L, "too large");
	lua_pushliteral(L, "not supported");
	lua_pushliteral(L, "turned off");
	lua_pushcclosure(L, term_clipboard, 5);
	raw_set_field(L, -2, "clipboard");
	add_term_signals(L, bindings);
	lua_pushvalue(L, -1);
	lua_setfield(L, LUA_REGISTRYINDEX, kTermKey);
}

void push_color_scheme(lua_State* L, std::int32_t scheme) {
	// Interned and kept by the caps view's strings table: found, not made.
	if (scheme == 2)
		lua_pushliteral(L, "light");
	else
		lua_pushliteral(L, "dark");
}

} // namespace lesh::lua
