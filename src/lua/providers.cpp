#include "lua/providers.h"

#include "leshper/abi.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "lua/protected.h"
#include "lua/reload.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdio>

namespace lesh::lua {

struct completion_providers::record {
	completion_providers* owner = nullptr;
	tl::small_string name;
	tl::small_string file;
	std::uint32_t line = 0;
	int fn_ref = LUA_NOREF;
	// Moved on by every registration of the name, so a handle from an earlier
	// one names nothing; false once a handle closed it.
	std::uint32_t generation = 0;
	bool live = false;
	bool reported = false;
	std::uint64_t errors = 0;
};

namespace {

// A kind name, as a provider's candidate spells it, to `lesh_pager_add`'s word.
[[nodiscard]] std::uint32_t kind_of(std::string_view name) noexcept {
	const auto with = [](std::uint32_t kind, std::uint32_t origin) {
		return kind | (origin << LESH_PAGER_ORIGIN_SHIFT);
	};
	if (name == "file") return LESH_PAGER_FILE;
	if (name == "directory" || name == "dir") return LESH_PAGER_DIRECTORY;
	if (name == "executable") return LESH_PAGER_EXECUTABLE;
	if (name == "plain") return LESH_PAGER_PLAIN;
	if (name == "option") return with(LESH_PAGER_WORD, LESH_PAGER_ORIGIN_OPTION);
	if (name == "branch") return with(LESH_PAGER_WORD, LESH_PAGER_ORIGIN_BRANCH);
	if (name == "command") return with(LESH_PAGER_WORD, LESH_PAGER_ORIGIN_COMMAND);
	if (name == "variable") return with(LESH_PAGER_WORD, LESH_PAGER_ORIGIN_VARIABLE);
	return LESH_PAGER_WORD;
}

[[nodiscard]] std::string_view to_view(lua_State* L, int index) {
	size_t n = 0;
	const char* const s = lua_tolstring(L, index, &n);
	return s == nullptr ? std::string_view{} : std::string_view{s, n};
}

} // namespace

completion_providers::completion_providers(lua_State* L, key_bindings& tasks) noexcept
	: _L(L), _tasks(&tasks) {
	_lane = lua_newthread(L);
	_lane_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_createtable(L, 0, 5);
	_ctx_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_createtable(L, 8, 0);
	lua_pushvalue(L, -1);
	_words_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_rawgeti(L, LUA_REGISTRYINDEX, _ctx_ref);
	lua_pushvalue(L, -2);
	raw_set_field(L, -2, "words");
	lua_pop(L, 2);
}

completion_providers::~completion_providers() {
	// THE REGISTRY OUTLIVES THIS OBJECT and would go on calling what is
	// registered with it: every registration goes first. The references go
	// with the state.
	if (_abi != nullptr)
		for (const tl::unique<record>& each : _records)
			if (each->live)
				_abi->set(_abi->registry, each->name, nullptr, nullptr);
}

void completion_providers::attach(const complete_abi* abi) noexcept {
	if (_abi != nullptr && _abi != abi)
		for (const tl::unique<record>& each : _records)
			if (each->live)
				_abi->set(_abi->registry, each->name, nullptr, nullptr);
	_abi = abi;
	if (_abi != nullptr)
		for (const tl::unique<record>& each : _records)
			if (each->live)
				_abi->set(_abi->registry, each->name, &on_complete, each.get());
}

completion_providers::record* completion_providers::find(std::string_view name) const noexcept {
	for (const tl::unique<record>& each : _records)
		if (each->name == name)
			return each.get();
	return nullptr;
}

std::int32_t completion_providers::add(lua_State* L, std::string_view name, int fn_index,
                                       std::string_view file, std::uint32_t line,
                                       std::uint32_t& generation) {
	if (_abi == nullptr)
		return LESH_ERR_NOTFOUND;
	const no_raise phase_two;
	record* found = find(name);
	const bool fresh = found == nullptr;
	if (fresh) {
		found = _records.emplace_back(tl::make_unique<record>()).get();
		found->owner = this;
		found->name.assign(name);
	}
	// A RELOAD (#277) keeps what the name was, to put back if the file raises.
	if (journal* const j = _tasks->reload_journal(); j != nullptr) {
		lua_rawgeti(L, LUA_REGISTRYINDEX, found->fn_ref);   // nil for LUA_NOREF
		const int old_ref = luaL_ref(L, LUA_REGISTRYINDEX);
		j->undo([this, one = found, fresh, old_ref, file = found->file, line = found->line,
		         was = found->generation, was_live = found->live] {
			luaL_unref(_L, LUA_REGISTRYINDEX, one->fn_ref);
			if (fresh) {
				if (_abi != nullptr)
					_abi->set(_abi->registry, one->name, nullptr, nullptr);
				luaL_unref(_L, LUA_REGISTRYINDEX, old_ref);
				for (auto it = _records.begin(); it != _records.end(); ++it)
					if (it->get() == one) {
						_records.erase(it);
						break;
					}
				return;
			}
			one->fn_ref = old_ref;
			one->file = file;
			one->line = line;
			one->generation = was;
			one->live = was_live;
			if (_abi != nullptr)
				_abi->set(_abi->registry, one->name, was_live ? &on_complete : nullptr,
				          was_live ? one : nullptr);
		});
		j->done([this, old_ref] { luaL_unref(_L, LUA_REGISTRYINDEX, old_ref); });
		// The old reference now belongs to the journal.
		found->fn_ref = LUA_NOREF;
	} else if (found->fn_ref != LUA_NOREF) {
		luaL_unref(L, LUA_REGISTRYINDEX, found->fn_ref);
	}
	lua_pushvalue(L, fn_index);
	found->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	found->file.assign(file);
	found->line = line;
	found->live = true;
	found->reported = false;
	generation = ++found->generation;
	_abi->set(_abi->registry, found->name, &on_complete, found);
	return LESH_OK;
}

std::int32_t completion_providers::remove(std::string_view name, std::uint32_t generation) noexcept {
	record* const found = find(name);
	if (found == nullptr || !found->live || found->generation != generation)
		return LESH_ERR_NOTFOUND;
	if (journal* const j = _tasks->reload_journal(); j != nullptr)
		j->undo([this, found] {
			found->live = true;
			if (_abi != nullptr)
				_abi->set(_abi->registry, found->name, &on_complete, found);
		});
	found->live = false;
	if (_abi != nullptr)
		_abi->set(_abi->registry, found->name, nullptr, nullptr);
	return LESH_OK;
}

bool completion_providers::live(std::string_view name, std::uint32_t generation) const noexcept {
	const record* const found = find(name);
	return found != nullptr && found->live && found->generation == generation;
}

std::uint64_t completion_providers::errors(std::string_view name) const noexcept {
	const record* const found = find(name);
	return found == nullptr ? 0 : found->errors;
}

bool completion_providers::on_complete(void* call, void* record_) {
	auto& one = *static_cast<record*>(record_);
	completion_providers& self = *one.owner;
	const complete_abi& abi = *self._abi;
	lua_State* const L = self._lane;
	const int base = lua_gettop(L);

	// The context table, refreshed in place: the words, then the rest.
	lua_rawgeti(L, LUA_REGISTRYINDEX, one.fn_ref);
	lua_rawgeti(L, LUA_REGISTRYINDEX, self._ctx_ref);
	lua_rawgeti(L, LUA_REGISTRYINDEX, self._words_ref);
	const std::size_t count = abi.word_count(call);
	for (std::size_t i = 0; i < count; ++i) {
		const std::string_view word = abi.word(call, i);
		lua_pushlstring(L, word.data(), word.size());
		lua_rawseti(L, -2, static_cast<int>(i) + 1);
	}
	for (std::size_t i = count; i < self._words_length; ++i) {
		lua_pushnil(L);
		lua_rawseti(L, -2, static_cast<int>(i) + 1);
	}
	self._words_length = count;
	lua_pop(L, 1);
	const std::size_t current = abi.current(call);
	lua_pushinteger(L, static_cast<lua_Integer>(current) + 1);
	raw_set_field(L, -2, "current");
	const std::string_view prefix = abi.word(call, current);
	lua_pushlstring(L, prefix.data(), prefix.size());
	raw_set_field(L, -2, "prefix");
	const std::string_view context = abi.context(call);
	lua_pushlstring(L, context.data(), context.size());
	raw_set_field(L, -2, "context");
	const std::string_view command = abi.word(call, 0);
	lua_pushlstring(L, command.data(), command.size());
	raw_set_field(L, -2, "command");

	int rc = 0;
	{
		const entered in{*self._tasks, entry::provider};
		rc = protected_call(L, 1, 1);
	}
	bool answered = false;
	if (rc != 0) {
		++one.errors;
		if (!one.reported) {
			one.reported = true;
			const char* const message = lua_tostring(L, -1);
			std::fprintf(stderr, "lesh: completion provider %s (%s:%u): %s\n", one.name.c_str(),
			             one.file.c_str(), one.line,
			             message != nullptr ? message : "(error object is not a string)");
			std::fflush(stderr);
		}
	} else if (lua_type(L, -1) == LUA_TTABLE) {
		answered = true;
		const int list = lua_gettop(L);
		const int n = static_cast<int>(lua_objlen(L, list));
		for (int i = 1; i <= n; ++i) {
			lua_rawgeti(L, list, i);
			if (lua_type(L, -1) == LUA_TSTRING) {
				abi.add(call, to_view(L, -1), {}, LESH_PAGER_WORD);
			} else if (lua_type(L, -1) == LUA_TTABLE) {
				const int item = lua_gettop(L);
				lua_rawgeti(L, item, 1);
				if (lua_isnil(L, -1)) {
					lua_pop(L, 1);
					raw_get_field(L, item, "label");
				}
				lua_rawgeti(L, item, 2);
				if (lua_isnil(L, -1)) {
					lua_pop(L, 1);
					raw_get_field(L, item, "description");
				}
				raw_get_field(L, item, "kind");
				if (lua_type(L, -3) == LUA_TSTRING)
					abi.add(call, to_view(L, -3),
					        lua_type(L, -2) == LUA_TSTRING ? to_view(L, -2) : std::string_view{},
					        lua_type(L, -1) == LUA_TSTRING ? kind_of(to_view(L, -1)) : LESH_PAGER_WORD);
				lua_pop(L, 3);
			}
			lua_pop(L, 1);
		}
		const char* const wants[] = {"files", "dirs", "commands"};
		for (std::uint32_t w = 0; w < 3; ++w) {
			raw_get_field(L, list, wants[w]);
			if (lua_toboolean(L, -1) != 0)
				abi.want(call, w);
			lua_pop(L, 1);
		}
	} else if (lua_type(L, -1) == LUA_TSTRING) {
		// `return "files"` / `"dirs"` / `"commands"`: the generic answer alone.
		const std::string_view word = to_view(L, -1);
		answered = true;
		if (word == "files")
			abi.want(call, 0);
		else if (word == "dirs" || word == "directories")
			abi.want(call, 1);
		else if (word == "commands")
			abi.want(call, 2);
	}
	lua_settop(L, base);
	return answered;
}

} // namespace lesh::lua
