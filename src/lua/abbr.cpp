#include "lua/abbr.h"

#include "lua/check.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "lua/reload.h"
#include "runtime/abbreviations.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <string_view>
#include <utility>

// See abbr.h.

namespace lesh::lua {

namespace {

using ::lesh::runtime::abbreviation;
using ::lesh::runtime::abbreviation_table;
using ::lesh::runtime::shell_state;

constexpr const char* kExample = "as in lesh.abbr{ gco = \"git checkout\", L = { \"| less\", position = \"anywhere\" } }";

shell_state& shell_of(lua_State* L) {
	return *static_cast<shell_state*>(lua_touserdata(L, lua_upvalueindex(1)));
}

std::string_view text_at(lua_State* L, int at) {
	std::size_t length = 0;
	const char* const text = lua_tolstring(L, at, &length);
	return {text, length};
}

// A string that a command line can hold, or an error that names `field` of `name`.
std::string_view check_text(lua_State* L, const char* name, const char* field) {
	if (lua_type(L, -1) != LUA_TSTRING)
		raise_at_userf(L, "lesh.abbr: %s: %s must be a string, not %s", name, field, luaL_typename(L, -1));
	const std::string_view text = text_at(L, -1);
	if (text.find('\0') != std::string_view::npos)
		raise_at_userf(L, "lesh.abbr: %s: %s has a NUL byte in it", name, field);
	return text;
}

// The commands at -1: one, or a list without a hole, which `write_entry` reads by its
// length. An empty one would be fish's "no command yet", which here is `position`.
void check_commands(lua_State* L, const char* name) {
	if (lua_type(L, -1) == LUA_TSTRING) {
		if (check_text(L, name, "command").empty())
			raise_at_userf(L, "lesh.abbr: %s: command cannot be empty", name);
		return;
	}
	if (lua_type(L, -1) != LUA_TTABLE)
		raise_at_userf(L, "lesh.abbr: %s: command must be a string or a list of them, not %s", name,
		               luaL_typename(L, -1));
	const int list = lua_gettop(L);
	const std::size_t count = lua_objlen(L, list);
	for (std::size_t i = 1; i <= count; ++i) {
		lua_rawgeti(L, list, static_cast<int>(i));
		if (check_text(L, name, "a command").empty())
			raise_at_userf(L, "lesh.abbr: %s: a command cannot be empty", name);
		lua_pop(L, 1);
	}
	std::size_t held = 0;
	for (lua_pushnil(L); lua_next(L, list) != 0; lua_pop(L, 1))
		++held;
	if (count == 0 || held != count)
		raise_at_userf(L, "lesh.abbr: %s: command must be a list of strings, %s", name,
		               held == 0 ? "not an empty one" : "without holes and other keys");
}

// The name at -2 and what it stands for at -1. Raises on what cannot be one.
void check_entry(lua_State* L) {
	if (lua_type(L, -2) != LUA_TSTRING)
		raise_at_userf(L, "lesh.abbr: an abbreviation is named by a string, not a %s, %s",
		               luaL_typename(L, -2), kExample);
	const std::string_view given = text_at(L, -2);
	const char* const name = given.data();
	if (const char* const why = ::lesh::runtime::bad_abbreviation_name(given); why != nullptr)
		raise_at_userf(L, "lesh.abbr: '%s': %s", name, why);
	if (given.find('\0') != std::string_view::npos)
		raise_at_userf(L, "lesh.abbr: '%s': a name cannot have a NUL byte in it", name);
	if (lua_isnil(L, -1) || (lua_type(L, -1) == LUA_TBOOLEAN && lua_toboolean(L, -1) == 0))
		return;
	if (lua_type(L, -1) == LUA_TSTRING) {
		(void)check_text(L, name, "the text");
		return;
	}
	if (lua_type(L, -1) != LUA_TTABLE)
		raise_at_userf(L, "lesh.abbr: %s must be a string, a table or false, not %s, %s", name,
		               luaL_typename(L, -1), kExample);
	const int entry = lua_gettop(L);
	lua_rawgeti(L, entry, 1);
	(void)check_text(L, name, "the text, its first entry,");
	lua_pop(L, 1);
	bool command_only = false;
	bool has_commands = false;
	for (lua_pushnil(L); lua_next(L, entry) != 0; lua_pop(L, 1)) {
		if (lua_type(L, -2) == LUA_TNUMBER && lua_tonumber(L, -2) == 1)
			continue;
		const std::string_view field = lua_type(L, -2) == LUA_TSTRING ? text_at(L, -2) : std::string_view{};
		if (field == "position") {
			const std::string_view where = check_text(L, name, "position");
			if (where != "command" && where != "anywhere")
				raise_at_userf(L, "lesh.abbr: %s: position is 'command' or 'anywhere', not '%s'", name,
				               where.data());
			command_only = where == "command";
		} else if (field == "cursor") {
			if (check_text(L, name, "cursor").empty())
				raise_at_userf(L, "lesh.abbr: %s: cursor is a marker in the text, and cannot be empty", name);
		} else if (field == "command") {
			has_commands = true;
			check_commands(L, name);
		} else {
			raise_at_userf(L, "lesh.abbr: %s takes 'position', 'command' and 'cursor' besides the text, not %s",
			               name, field.empty() ? "a second one" : field.data());
		}
	}
	if (command_only && has_commands)
		raise_at_userf(L, "lesh.abbr: %s: position = 'command' and a command cannot go together", name);
}

tl::vector<abbreviation> rows_of(const abbreviation_table& table, std::string_view name) {
	tl::vector<abbreviation> rows;
	for (const abbreviation& one : table.rows())
		if (one.name == name)
			rows.push_back(one);
	return rows;
}

// The same entry, known to be right. Raises nothing.
void change_entry(lua_State* L, abbreviation_table& table) {
	const std::string_view name = text_at(L, -2);
	const int entry = lua_gettop(L);
	if (lua_type(L, entry) != LUA_TSTRING && lua_type(L, entry) != LUA_TTABLE) {
		(void)table.erase_all(name);
		return;
	}
	abbreviation row;
	row.name.assign(name);
	if (lua_type(L, entry) == LUA_TSTRING) {
		row.text.assign(text_at(L, entry));
	} else {
		lua_rawgeti(L, entry, 1);
		row.text.assign(text_at(L, -1));
		lua_pop(L, 1);
		for (lua_pushnil(L); lua_next(L, entry) != 0; lua_pop(L, 1)) {
			if (lua_type(L, -2) != LUA_TSTRING)
				continue;
			const std::string_view field = text_at(L, -2);
			if (field == "position") {
				row.anywhere = row.anywhere || text_at(L, -1) == "anywhere";
			} else if (field == "cursor") {
				row.marker.assign(text_at(L, -1));
			} else if (lua_type(L, -1) == LUA_TSTRING) {
				row.commands.emplace_back(text_at(L, -1));
			} else {
				const std::size_t count = lua_objlen(L, -1);
				for (std::size_t i = 1; i <= count; ++i) {
					lua_rawgeti(L, -1, static_cast<int>(i));
					row.commands.emplace_back(text_at(L, -1));
					lua_pop(L, 1);
				}
			}
		}
		row.anywhere = row.anywhere || !row.commands.empty();
	}
	table.add(std::move(row));
}

void write_entry(lua_State* L, shell_state& shell, journal* undo) {
	abbreviation_table& table = shell.change_abbreviations();
	if (undo == nullptr)
		return change_entry(L, table);
	tl::small_string name{text_at(L, -2)};
	tl::vector<abbreviation> were = rows_of(table, name);
	change_entry(L, table);
	undo->add([&shell, wrote = rows_of(table, name), were = std::move(were),
	           name = std::move(name)](bool guarded) {
		abbreviation_table& now = shell.change_abbreviations();
		if (guarded && !std::ranges::equal(rows_of(now, name), wrote))
			return false;
		(void)now.erase_all(name);
		for (const abbreviation& one : were)
			now.add(one);
		shell.abbreviations_changed();
		return true;
	});
}

key_bindings& bindings_of(lua_State* L) {
	return *static_cast<key_bindings*>(lua_touserdata(L, lua_upvalueindex(2)));
}

int read_one(lua_State* L) {
	if (lua_type(L, 2) != LUA_TSTRING)
		raise_at_userf(L, "lesh.abbr: an abbreviation is named by a string, not a %s", luaL_typename(L, 2));
	const abbreviation* found = nullptr;
	if (const abbreviation_table* const table = shell_of(L).abbreviations(); table != nullptr)
		for (const abbreviation& one : table->rows())
			if (one.name == text_at(L, 2))
				found = &one;
	if (found == nullptr) {
		lua_pushnil(L);
		return 1;
	}
	const auto push = [L](const tl::small_string& text) { lua_pushlstring(L, text.data(), text.size()); };
	if (!found->anywhere && found->marker.empty()) {
		push(found->text);
		return 1;
	}
	lua_createtable(L, 1, 3);
	push(found->text);
	lua_rawseti(L, -2, 1);
	if (!found->marker.empty()) {
		push(found->marker);
		lua_setfield(L, -2, "cursor");
	}
	if (found->commands.size() == 1) {
		push(found->commands[0]);
		lua_setfield(L, -2, "command");
	} else if (!found->commands.empty()) {
		lua_createtable(L, static_cast<int>(found->commands.size()), 0);
		for (std::size_t i = 0; i < found->commands.size(); ++i) {
			push(found->commands[i]);
			lua_rawseti(L, -2, static_cast<int>(i + 1));
		}
		lua_setfield(L, -2, "command");
	} else if (found->anywhere) {
		lua_pushliteral(L, "anywhere");
		lua_setfield(L, -2, "position");
	}
	return 1;
}

int write_one(lua_State* L) {
	lua_settop(L, 3);
	luaL_checkstack(L, 12, "lesh.abbr");
	check_entry(L);
	key_bindings& bindings = bindings_of(L);
	write_entry(L, shell_of(L), bindings.reload_journal());
	shell_of(L).abbreviations_changed();
	if (check_counts* const counts = bindings.check(); counts != nullptr)
		++counts->abbreviations;
	return 0;
}

int write_many(lua_State* L) {
	lua_settop(L, 2);
	if (lua_type(L, 2) != LUA_TTABLE)
		raise_at_userf(L, "lesh.abbr: expected a table, not %s, %s", luaL_typename(L, 2), kExample);
	luaL_checkstack(L, 12, "lesh.abbr");
	for (lua_pushnil(L); lua_next(L, 2) != 0; lua_pop(L, 1))
		check_entry(L);
	key_bindings& bindings = bindings_of(L);
	std::size_t written = 0;
	for (lua_pushnil(L); lua_next(L, 2) != 0; lua_pop(L, 1), ++written)
		write_entry(L, shell_of(L), bindings.reload_journal());
	shell_of(L).abbreviations_changed();
	if (check_counts* const counts = bindings.check(); counts != nullptr)
		counts->abbreviations += written;
	return 0;
}

} // namespace

void push_abbr(lua_State* L, shell_state& shell, key_bindings& bindings) {
	lua_newtable(L);
	lua_createtable(L, 0, 3);
	const std::pair<const char*, lua_CFunction> parts[] = {
		{"__index", read_one}, {"__newindex", write_one}, {"__call", write_many}};
	for (const auto& [name, function] : parts) {
		lua_pushlightuserdata(L, &shell);
		lua_pushlightuserdata(L, &bindings);
		lua_pushcclosure(L, function, 2);
		lua_setfield(L, -2, name);
	}
	lua_setmetatable(L, -2);
}

} // namespace lesh::lua
