#include "lua/spec_compile.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdint>
#include <iterator>
#include <utility>

namespace lesh::lua {
namespace {

using node_id = spec::builder::node_id;
using option_id = spec::builder::option_id;
using value_id = spec::builder::value_id;

// How deep `commands` may nest: past it a table that holds itself would
// recurse until the C stack ran out.
constexpr int kDeepest = 32;
// The spellings one option entry may list.
constexpr std::size_t kSpellings = 16;

struct source_word {
	std::string_view name;
	spec::sources from;
};

// The names a value's source is spelled by in Lua. `branch` is every branch,
// local and remote-tracking, as `git checkout` takes; `local_branch` and
// `remote_branch` are one side each. The plurals are #308's.
constexpr source_word kSourceWords[] = {
	{"file", spec::file},
	{"files", spec::file},
	{"dir", spec::directory},
	{"dirs", spec::directory},
	{"directory", spec::directory},
	{"directories", spec::directory},
	{"command", spec::command},
	{"commands", spec::command},
	{"signal", spec::signal},
	{"job", spec::job},
	{"variable", spec::variable},
	{"alias", spec::alias},
	{"function", spec::function},
	{"shell_option", spec::shell_option},
	{"host", spec::host},
	{"branch", spec::branch | spec::remote_branch},
	{"local_branch", spec::branch},
	{"remote_branch", spec::remote_branch},
	{"remote", spec::remote},
	{"widget", spec::widget},
	{"keymap", spec::keymap},
	{"tag", spec::tag},
};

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

// Whether the key on top of the stack is the integer `1..n`: a list's.
[[nodiscard]] bool list_key(lua_State* L, int key, std::size_t n) {
	if (lua_type(L, key) != LUA_TNUMBER)
		return false;
	const lua_Number k = lua_tonumber(L, key);
	return k >= 1 && k <= static_cast<lua_Number>(n) && k == static_cast<lua_Number>(static_cast<std::size_t>(k));
}

// What a Lua table or function already compiled to: a table named twice -
// `local file = { ... }` used by three options - is one value row, and a
// function one reference. Open addressing on the pointer, at half load.
class value_cache {
public:
	[[nodiscard]] value_id find(const void* key) const noexcept {
		if (_slots.empty())
			return spec::kNone;
		const std::size_t mask = _slots.size() - 1;
		for (std::size_t i = slot_of(key) & mask; _slots[i].key != nullptr; i = (i + 1) & mask)
			if (_slots[i].key == key)
				return _slots[i].id;
		return spec::kNone;
	}

	void put(const void* key, value_id id) {
		if ((_count + 1) * 2 > _slots.size())
			grow();
		place(key, id);
		++_count;
	}

private:
	struct slot {
		const void* key = nullptr;
		value_id id = spec::kNone;
	};

	[[nodiscard]] static std::size_t slot_of(const void* key) noexcept {
		return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(key) >> 3) * 0x9E3779B97F4A7C15ull >> 32);
	}

	void place(const void* key, value_id id) noexcept {
		const std::size_t mask = _slots.size() - 1;
		std::size_t i = slot_of(key) & mask;
		while (_slots[i].key != nullptr)
			i = (i + 1) & mask;
		_slots[i] = slot{key, id};
	}

	void grow() {
		tl::vector<slot> old = std::move(_slots);
		_slots = tl::vector<slot>(old.empty() ? 16 : old.size() * 2);
		for (const slot& one : old)
			if (one.key != nullptr)
				place(one.key, one.id);
	}

	tl::vector<slot> _slots;
	std::size_t _count = 0;
};

// One walk over a spec table into a builder. Every failure sets `error` to
// where in the table it was and what was wrong, and unwinds with false.
class compiler {
public:
	compiler(lua_State* L, spec::builder& b, tl::vector<int>& functions, tl::small_string& error,
	         std::span<const tl::small_string> expanded)
		: L(L), b(b), functions(functions), error(error), _expanded(expanded) {}

	bool node(int t, node_id at, int depth) {
		if (depth > kDeepest)
			return fail("commands nest deeper than 32 levels");
		if (lua_checkstack(L, 24) == 0)
			return fail("out of Lua stack");
		const bool root = depth == 0;
		lua_pushnil(L);
		while (lua_next(L, t) != 0) {
			const std::string_view key = lua_type(L, -2) == LUA_TSTRING ? string_at(L, -2) : std::string_view{};
			lua_pop(L, 1);
			if (key != "options" && key != "commands" && key != "args" && key != "positional"
			    && key != "desc") {
				lua_pop(L, 1);
				return fail_field(key, "desc, options, commands, args, positional");
			}
		}
		// The command's own description (#422): a subcommand's is read where
		// its node is made.
		if (root) {
			raw_field(L, t, "desc");
			if (!lua_isnil(L, -1) && lua_type(L, -1) != LUA_TSTRING) {
				lua_pop(L, 1);
				return fail("desc must be a string");
			}
			if (!lua_isnil(L, -1))
				b.describe(at, string_at(L, -1));
			lua_pop(L, 1);
		}

		const option_id first_option = static_cast<option_id>(b.option_count());
		raw_field(L, t, "options");
		if (!lua_isnil(L, -1) && !options(lua_gettop(L), at, first_option))
			return false;
		lua_pop(L, 1);
		_scopes.push_back(scope{first_option, static_cast<option_id>(b.option_count())});

		raw_field(L, t, "positional");
		if (!lua_isnil(L, -1) && !positionals(lua_gettop(L), at))
			return false;
		lua_pop(L, 1);

		raw_field(L, t, "args");
		if (!lua_isnil(L, -1)) {
			const std::size_t mark = enter(".args");
			value_id rest = spec::kNone;
			if (!value(lua_gettop(L), rest))
				return false;
			b.rest(at, rest);
			leave(mark);
		}
		lua_pop(L, 1);

		raw_field(L, t, "commands");
		if (!lua_isnil(L, -1) && !commands(lua_gettop(L), at, depth))
			return false;
		lua_pop(L, 1);
		_scopes.pop_back();
		return true;
	}

private:
	struct scope {
		option_id first;
		option_id last;
	};
	struct pending_exclusion {
		option_id from;
		std::string_view spelling;  // the table's own string: it outlives the walk
	};

	bool fail(std::string_view what) {
		error.clear();
		if (!_where.empty()) {
			// The path is built with a leading dot.
			error.append(std::string_view{_where}.substr(1));
			error.append(": ");
		}
		error.append(what);
		return false;
	}

	bool fail_field(std::string_view key, std::string_view expected) {
		tl::small_string what;
		what.append("unknown field '");
		what.append(key.empty() ? std::string_view{"?"} : key);
		what.append("' (expected ");
		what.append(expected);
		what.append(")");
		return fail(what);
	}

	std::size_t enter(std::string_view segment) {
		const std::size_t mark = _where.size();
		_where.append(segment);
		return mark;
	}
	std::size_t enter_index(std::string_view segment, std::size_t i) {
		const std::size_t mark = enter(segment);
		char digits[24];
		int n = 0;
		do {
			digits[n++] = static_cast<char>('0' + i % 10);
			i /= 10;
		} while (i != 0);
		_where.append("[");
		while (n > 0)
			_where.push_back(digits[--n]);
		_where.append("]");
		return mark;
	}
	void leave(std::size_t mark) { _where.resize(mark); }

	// --- options -----------------------------------------------------------

	bool options(int list, node_id at, option_id first) {
		if (lua_type(L, list) != LUA_TTABLE)
			return fail("options must be a table");
		const std::size_t mark = enter(".options");
		const std::size_t pending_from = _exclusions.size();
		const std::size_t n = lua_objlen(L, list);
		for (std::size_t i = 1; i <= n; ++i) {
			const std::size_t item_mark = enter_index("", i);
			lua_rawgeti(L, list, static_cast<int>(i));
			bool ok = true;
			if (lua_type(L, -1) == LUA_TSTRING) {
				b.option(at, {string_at(L, -1)});
			} else if (lua_type(L, -1) == LUA_TTABLE) {
				ok = option_entry(lua_gettop(L), at);
			} else {
				ok = fail("an option is a spelling, { spellings..., description, fields } or "
				          "[spelling] = description");
			}
			if (!ok)
				return false;
			lua_pop(L, 1);
			leave(item_mark);
		}
		// `["--force"] = "overwrite"`: a spelling and its description.
		lua_pushnil(L);
		while (lua_next(L, list) != 0) {
			if (list_key(L, -2, n)) {
				lua_pop(L, 1);
				continue;
			}
			if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING) {
				lua_pop(L, 2);
				return fail("an option is a spelling, { spellings..., description, fields } or "
				            "[spelling] = description");
			}
			b.option(at, {string_at(L, -2)}, string_at(L, -1));
			lua_pop(L, 1);
		}

		// `excludes`, now that every option of the node is known: its own, then
		// the persistent ones above it.
		for (std::size_t e = pending_from; e < _exclusions.size(); ++e) {
			const pending_exclusion& one = _exclusions[e];
			option_id found = spec::kNone;
			for (option_id o = first; o < b.option_count() && found == spec::kNone; ++o)
				if (b.spelled(o, one.spelling))
					found = o;
			for (std::size_t s = _scopes.size(); s-- > 0 && found == spec::kNone;)
				for (option_id o = _scopes[s].first; o < _scopes[s].last; ++o)
					if ((b.option_flags(o) & spec::option_persistent) != 0 && b.spelled(o, one.spelling)) {
						found = o;
						break;
					}
			if (found == spec::kNone) {
				tl::small_string what;
				what.append("excludes '");
				what.append(one.spelling);
				what.append("', which is no option here");
				return fail(what);
			}
			b.exclusive(one.from, found);
		}
		_exclusions.truncate(pending_from);
		leave(mark);
		return true;
	}

	bool option_entry(int item, node_id at) {
		std::string_view spellings[kSpellings];
		std::size_t count = 0;
		std::string_view description;
		const std::size_t n = lua_objlen(L, item);
		for (std::size_t i = 1; i <= n; ++i) {
			lua_rawgeti(L, item, static_cast<int>(i));
			const std::string_view s = string_at(L, -1);
			lua_pop(L, 1);
			if (s.empty())
				return fail("an option's list is its spellings, then a description");
			const bool spelling = description.empty() && (count == 0 || s.front() == '-');
			if (spelling) {
				if (count == kSpellings)
					return fail("an option has at most 16 spellings");
				spellings[count++] = s;
			} else if (description.empty()) {
				description = s;
			} else {
				return fail("an option's list is its spellings, then one description");
			}
		}
		if (count == 0)
			return fail("an option's list starts with its spelling");

		value_id takes = spec::kNone;
		std::uint8_t flags = 0;
		const std::size_t excludes_from = _exclusions.size();
		lua_pushnil(L);
		while (lua_next(L, item) != 0) {
			if (list_key(L, -2, n)) {
				lua_pop(L, 1);
				continue;
			}
			const std::string_view key = lua_type(L, -2) == LUA_TSTRING ? string_at(L, -2) : std::string_view{};
			const int field = lua_gettop(L);
			if (key == "desc" || key == "description") {
				if (lua_type(L, field) != LUA_TSTRING) {
					lua_pop(L, 2);
					return fail("desc must be a string");
				}
				if (!description.empty()) {
					lua_pop(L, 2);
					return fail("an option has one description");
				}
				description = string_at(L, field);
			} else if (key == "arg") {
				const std::size_t mark = enter(".arg");
				if (!value(field, takes)) {
					lua_pop(L, 2);
					return false;
				}
				leave(mark);
			} else if (key == "repeatable" || key == "persistent") {
				if (lua_type(L, field) != LUA_TBOOLEAN) {
					lua_pop(L, 2);
					tl::small_string what;
					what.append(key);
					what.append(" must be true or false");
					return fail(what);
				}
				if (lua_toboolean(L, field) != 0)
					flags |= key == "repeatable" ? spec::option_repeatable : spec::option_persistent;
			} else if (key == "excludes") {
				if (!exclusions(field)) {
					lua_pop(L, 2);
					return false;
				}
			} else {
				lua_pop(L, 2);
				return fail_field(key, "desc, arg, repeatable, persistent, excludes");
			}
			lua_pop(L, 1);
		}
		const option_id made = b.option(at, std::span<const std::string_view>{spellings, count},
		                                description, takes, flags);
		for (std::size_t e = excludes_from; e < _exclusions.size(); ++e)
			_exclusions[e].from = made;
		return true;
	}

	bool exclusions(int list) {
		if (lua_type(L, list) != LUA_TTABLE)
			return fail("excludes is a list of option spellings");
		lua_pushnil(L);
		while (lua_next(L, list) != 0) {
			if (lua_type(L, -2) != LUA_TNUMBER || lua_type(L, -1) != LUA_TSTRING) {
				lua_pop(L, 2);
				return fail("excludes is a list of option spellings");
			}
			_exclusions.push_back(pending_exclusion{spec::kNone, string_at(L, -1)});
			lua_pop(L, 1);
		}
		return true;
	}

	// --- operands and subcommands -------------------------------------------

	bool positionals(int list, node_id at) {
		const std::size_t mark = enter(".positional");
		if (lua_type(L, list) != LUA_TTABLE)
			return fail("positional is a list of values, one per operand");
		const std::size_t n = lua_objlen(L, list);
		lua_pushnil(L);
		while (lua_next(L, list) != 0) {
			const bool ok = list_key(L, -2, n);
			lua_pop(L, 1);
			if (!ok) {
				lua_pop(L, 1);
				return fail("positional is a list of values, one per operand");
			}
		}
		for (std::size_t i = 1; i <= n; ++i) {
			const std::size_t item_mark = enter_index("", i);
			lua_rawgeti(L, list, static_cast<int>(i));
			value_id v = spec::kNone;
			if (!value(lua_gettop(L), v))
				return false;
			b.positional(at, v);
			lua_pop(L, 1);
			leave(item_mark);
		}
		leave(mark);
		return true;
	}

	// Whether the subcommand at `_path` was descended into.
	[[nodiscard]] bool expanded() const noexcept {
		for (const tl::small_string& one : _expanded)
			if (std::string_view{one} == std::string_view{_path})
				return true;
		return false;
	}

	bool commands(int map, node_id at, int depth) {
		const std::size_t mark = enter(".commands");
		if (lua_type(L, map) != LUA_TTABLE)
			return fail("commands is a table of name = { ... }");
		// MANY SUBCOMMANDS: each one's subtree waits for a Tab that descends
		// into it.
		std::size_t entries = 0;
		lua_pushnil(L);
		while (lua_next(L, map) != 0) {
			lua_pop(L, 1);
			if (++entries > kEagerCommands) {
				lua_pop(L, 1);  // the key: the count stops here
				break;
			}
		}
		const bool lazy = entries > kEagerCommands;
		lua_pushnil(L);
		while (lua_next(L, map) != 0) {
			const std::string_view name = string_at(L, -2);
			if (name.empty() || lua_type(L, -1) != LUA_TTABLE) {
				lua_pop(L, 2);
				return fail("commands is a table of name = { ... }");
			}
			const std::size_t name_mark = enter(".");
			_where.append(name);
			const int table = lua_gettop(L);
			raw_field(L, table, "desc");
			if (!lua_isnil(L, -1) && lua_type(L, -1) != LUA_TSTRING) {
				lua_pop(L, 3);
				return fail("desc must be a string");
			}
			const node_id child = b.subcommand(at, name, string_at(L, -1));
			lua_pop(L, 1);
			const std::size_t path_mark = _path.size();
			if (path_mark != 0)
				_path.push_back('\x1f');
			_path.append(name);
			if (lazy && !expanded()) {
				b.set_node_flags(child, spec::node_deferred);
			} else if (!node(table, child, depth + 1)) {
				lua_pop(L, 2);
				return false;
			}
			_path.resize(path_mark);
			lua_pop(L, 1);
			leave(name_mark);
		}
		leave(mark);
		return true;
	}

	// --- values --------------------------------------------------------------

	[[nodiscard]] static spec::sources source_of(std::string_view name) noexcept {
		for (const source_word& one : kSourceWords)
			if (one.name == name)
				return one.from;
		return 0;
	}

	bool source(std::string_view name, spec::sources& into) {
		const spec::sources from = source_of(name);
		if (from == 0) {
			tl::small_string what;
			what.append("'");
			what.append(name);
			what.append("' is not a source (file, dir, command, signal, job, variable, alias, "
			            "function, shell_option, host, branch, local_branch, remote_branch, "
			            "remote, tag, widget, keymap)");
			return fail(what);
		}
		into |= from;
		return true;
	}

	// A value: the words of a list, a source's name, a function, or
	// `{ type = ..., choices = ..., placeholder = ... }`.
	bool value(int at, value_id& out) {
		switch (lua_type(L, at)) {
			case LUA_TSTRING: {
				spec::sources from = 0;
				if (!source(string_at(L, at), from))
					return false;
				for (const auto& [sources, id] : _sources)
					if (sources == from) {
						out = id;
						return true;
					}
				out = b.value(from);
				_sources.push_back({from, out});
				return true;
			}
			case LUA_TFUNCTION: {
				const void* const key = lua_topointer(L, at);
				out = _cache.find(key);
				if (out != spec::kNone)
					return true;
				out = b.value();
				b.dynamic(out, static_cast<std::uint32_t>(functions.size()));
				lua_pushvalue(L, at);
				functions.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
				_cache.put(key, out);
				return true;
			}
			case LUA_TTABLE: {
				const void* const key = lua_topointer(L, at);
				out = _cache.find(key);
				if (out != spec::kNone)
					return true;
				if (!(is_record(at) ? record(at, out) : list_value(at, out)))
					return false;
				_cache.put(key, out);
				return true;
			}
			default:
				return fail("a value is a list of words, a source name, a function or "
				            "{ type, choices, placeholder }");
		}
	}

	[[nodiscard]] bool is_record(int at) {
		bool record = false;
		for (const char* field : {"type", "choices", "placeholder"}) {
			raw_field(L, at, field);
			record = record || !lua_isnil(L, -1);
			lua_pop(L, 1);
		}
		return record;
	}

	bool list_value(int at, value_id& out) {
		out = b.value();
		return words(at, out);
	}

	bool record(int at, value_id& out) {
		spec::sources from = 0;
		std::string_view placeholder;
		lua_pushnil(L);
		while (lua_next(L, at) != 0) {
			const std::string_view key = lua_type(L, -2) == LUA_TSTRING ? string_at(L, -2) : std::string_view{};
			bool ok = true;
			if (key == "type") {
				ok = types(lua_gettop(L), from);
			} else if (key == "placeholder") {
				placeholder = string_at(L, -1);
				if (placeholder.empty())
					ok = fail("placeholder must be a string");
			} else if (key != "choices") {
				ok = fail_field(key, "type, choices, placeholder");
			}
			if (!ok) {
				lua_pop(L, 2);
				return false;
			}
			lua_pop(L, 1);
		}
		out = b.value(from, placeholder);
		raw_field(L, at, "choices");
		if (!lua_isnil(L, -1)) {
			const std::size_t mark = enter(".choices");
			if (lua_type(L, -1) != LUA_TTABLE || !words(lua_gettop(L), out)) {
				if (error.empty())
					fail("choices is a list of words");
				lua_pop(L, 1);
				return false;
			}
			leave(mark);
		}
		lua_pop(L, 1);
		return true;
	}

	// `type = "branch"` or `type = { "branch", "file" }`.
	bool types(int at, spec::sources& from) {
		if (lua_type(L, at) == LUA_TSTRING)
			return source(string_at(L, at), from);
		if (lua_type(L, at) != LUA_TTABLE)
			return fail("type is a source name or a list of them");
		lua_pushnil(L);
		while (lua_next(L, at) != 0) {
			if (lua_type(L, -1) != LUA_TSTRING) {
				lua_pop(L, 2);
				return fail("type is a source name or a list of them");
			}
			if (!source(string_at(L, -1), from)) {
				lua_pop(L, 2);
				return false;
			}
			lua_pop(L, 1);
		}
		return true;
	}

	// The words of a list into `to`'s choices: `"word"`, `{ "word",
	// "description" }` (or `desc =`), or `word = "description"`.
	bool words(int list, value_id to) {
		lua_pushnil(L);
		while (lua_next(L, list) != 0) {
			bool ok = true;
			if (lua_type(L, -2) == LUA_TNUMBER && lua_type(L, -1) == LUA_TSTRING)
				b.choice(to, string_at(L, -1));
			else if (lua_type(L, -2) == LUA_TNUMBER && lua_type(L, -1) == LUA_TTABLE)
				ok = word_entry(lua_gettop(L), to);
			else if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING)
				b.choice(to, string_at(L, -2), string_at(L, -1));
			else
				ok = fail("words are strings, { word, description } or [word] = description");
			if (!ok) {
				lua_pop(L, 2);
				return false;
			}
			lua_pop(L, 1);
		}
		return true;
	}

	bool word_entry(int item, value_id to) {
		std::string_view label;
		std::string_view description;
		lua_pushnil(L);
		while (lua_next(L, item) != 0) {
			const int key_type = lua_type(L, -2);
			const std::string_view key = key_type == LUA_TSTRING ? string_at(L, -2) : std::string_view{};
			const std::string_view s = string_at(L, -1);
			lua_pop(L, 1);
			if (key_type == LUA_TNUMBER && lua_tonumber(L, -1) == 1)
				label = s;
			else if ((key_type == LUA_TNUMBER && lua_tonumber(L, -1) == 2) || key == "desc"
			         || key == "description")
				description = s;
			else {
				lua_pop(L, 1);
				return fail("words are strings, { word, description } or [word] = description");
			}
		}
		if (label.empty())
			return fail("words are strings, { word, description } or [word] = description");
		b.choice(to, label, description);
		return true;
	}

	lua_State* L;
	spec::builder& b;
	tl::vector<int>& functions;
	tl::small_string& error;
	// Where the walk is, as a path for the messages: `.commands.build.options[2]`.
	tl::small_string _where;
	// The subcommands from the command down to the node being compiled, by
	// name, joined by `\x1f`; and those to compile whole.
	tl::small_string _path;
	std::span<const tl::small_string> _expanded;
	tl::vector<scope> _scopes;
	tl::vector<pending_exclusion> _exclusions;
	tl::vector<std::pair<spec::sources, value_id>> _sources;
	value_cache _cache;
};

} // namespace

tl::unique<spec::command_spec> compile_spec(lua_State* L, int index, std::string_view command,
                                            tl::vector<int>& functions, tl::small_string& error,
                                            std::span<const tl::small_string> expanded) {
	const int top = lua_gettop(L);
	index = index < 0 ? top + index + 1 : index;
	spec::builder b{command};
	compiler walk{L, b, functions, error, expanded};
	const bool ok = walk.node(index, spec::builder::root, 0);
	lua_settop(L, top);
	if (!ok)
		return nullptr;
	return b.finish();
}

std::string_view source_name(std::size_t index) noexcept {
	return index < std::size(kSourceWords) ? kSourceWords[index].name : std::string_view{};
}

} // namespace lesh::lua
