#include "lua/providers.h"

#include "leshtl/clock.h"
#include "leshper/abi.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "lua/protected.h"
#include "lua/reload.h"
#include "lua/runaway_guard.h"
#include "lua/spec_compile.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <chrono>
#include <cstdio>

namespace lesh::lua {

struct completion_providers::record {
	completion_providers* owner = nullptr;
	tl::small_string name;
	tl::small_string file;
	std::uint32_t line = 0;
	// The function, or - for a SPEC (#407) - the table, compiled into `spec`
	// on its first Tab.
	int fn_ref = LUA_NOREF;
	bool is_spec = false;
	tl::unique<spec::command_spec> spec;
	// The spec's escape hatches: the id a value carries is an index here.
	tl::vector<int> functions;
	// The subcommands a Tab descended into, each its path of names joined by
	// `\x1f`: compiled whole, where the rest of a large table is only names
	// (#407 phase 3).
	tl::vector<tl::small_string> expanded;
	bool compile_failed = false;
	// Moved on by every registration of the name, so a handle from an earlier
	// one names nothing; false once a handle closed it.
	std::uint32_t generation = 0;
	// The same for a builtin's spec, which has no handle (#540).
	std::uint32_t written = 0;
	bool live = false;
	bool reported = false;
	// Its last call took longer than a pause may (#453).
	bool slow = false;
	std::uint64_t errors = 0;
	// A Lua builtin's spec (#422) rather than a provider: its `--help` usage
	// line and its `builtin_spec_*` flags.
	bool builtin = false;
	std::uint8_t spec_flags = 0;
	tl::small_string usage;
};

namespace {

// WHAT A COMPLETION FUNCTION MAY COST ON A PAUSE (#453). Its Lua cannot start a
// program or wait for one (context.h), so all it can do is compute and read
// files; the first is stopped at 10 ms of the thread's CPU, the guard's clock,
// and the second is seen afterwards, past 50 ms on the wall. One that went over
// is left to Tab, until a Tab finds it quick again.
constexpr std::chrono::milliseconds kPauseBudget{10};
constexpr std::chrono::milliseconds kPauseWall{50};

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

const spec::owner_hooks completion_providers::kSpecHooks{&completion_providers::on_resolve,
                                                         &completion_providers::on_dynamic,
                                                         &completion_providers::on_expand};

void completion_providers::publish(record& one) const noexcept {
	if (_abi == nullptr)
		return;
	if (one.builtin) {
		if (_abi->set_builtin_spec != nullptr)
			_abi->set_builtin_spec(_abi->registry, one.name, one.live ? &kSpecHooks : nullptr, &one);
		return;
	}
	if (one.is_spec && _abi->set_spec != nullptr)
		_abi->set_spec(_abi->registry, one.name, &kSpecHooks, &one);
	else if (!one.is_spec)
		_abi->set(_abi->registry, one.name, &on_complete, &one);
}

void completion_providers::forget_compiled(record& one) noexcept {
	for (const int ref : one.functions)
		luaL_unref(_L, LUA_REGISTRYINDEX, ref);
	one.functions.clear();
	one.expanded.clear();
	one.spec.reset();
	one.compile_failed = false;
}

completion_providers::completion_providers(lua_State* L, key_bindings& tasks) noexcept
	: _L(L), _tasks(&tasks) {
	_lane = lua_newthread(L);
	_lane_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_createtable(L, 0, 7);
	_ctx_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_createtable(L, 8, 0);
	lua_pushvalue(L, -1);
	_words_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_rawgeti(L, LUA_REGISTRYINDEX, _ctx_ref);
	lua_pushvalue(L, -2);
	raw_set_field(L, -2, "words");
	lua_pop(L, 2);
	// `ctx.path`, refilled in place like `words`: set only for a spec's hatch.
	lua_createtable(L, 4, 0);
	_path_ref = luaL_ref(L, LUA_REGISTRYINDEX);
}

completion_providers::~completion_providers() {
	// THE REGISTRY OUTLIVES THIS OBJECT and would go on calling what is
	// registered with it: every registration goes first. The references go
	// with the state.
	if (_abi != nullptr)
		unpublish_all();
}

void completion_providers::unpublish_all() noexcept {
	for (const tl::unique<record>& each : _records)
		if (each->live)
			_abi->set(_abi->registry, each->name, nullptr, nullptr);
	if (_abi->set_builtin_spec != nullptr)
		for (const tl::unique<record>& each : _builtin_specs)
			if (each->live)
				_abi->set_builtin_spec(_abi->registry, each->name, nullptr, nullptr);
}

void completion_providers::attach(const complete_abi* abi) noexcept {
	if (_abi != nullptr && _abi != abi)
		unpublish_all();
	_abi = abi;
	if (_abi != nullptr) {
		for (const tl::unique<record>& each : _records)
			if (each->live)
				publish(*each);
		for (const tl::unique<record>& each : _builtin_specs)
			if (each->live)
				publish(*each);
	}
}

// --- a builtin's spec (#422) ------------------------------------------------------

completion_providers::record* completion_providers::builtin_record(std::string_view name) const noexcept {
	record* const* const found = _builtin_index.find(name);
	return found != nullptr && (*found)->live ? *found : nullptr;
}

std::string_view completion_providers::usage(const record& one) noexcept { return one.usage; }
std::uint8_t completion_providers::flags(const record& one) noexcept { return one.spec_flags; }

const spec::command_spec* completion_providers::resolve(record& one) { return on_resolve(&one); }

const spec::command_spec* completion_providers::expand(record& one, const spec::command_spec& spec,
                                                       spec::index node) {
	return on_expand(&one, spec, node);
}

void completion_providers::set_builtin_spec(lua_State* L, std::string_view name, int table_index,
                                            std::string_view usage, std::uint8_t flags,
                                            std::string_view file, std::uint32_t line) {
	const no_raise phase_two;
	record* const* const indexed = _builtin_index.find(name);
	record* found = indexed == nullptr ? nullptr : *indexed;
	if (table_index == 0) {
		// No spec: the name's goes, unless a lazy line declared it and this
		// is the module it loads registering the builtin bare.
		if (found == nullptr || !found->live
		    || ((found->spec_flags & builtin_spec_lazy) != 0 && (flags & builtin_spec_lazy) == 0))
			return;
	}
	if (found == nullptr) {
		found = _builtin_specs.emplace_back(tl::make_unique<record>()).get();
		found->owner = this;
		found->builtin = true;
		found->is_spec = true;
		found->name.assign(name);
		_builtin_index[name] = found;
	}
	// A RELOAD (#277) puts the name's spec back as it was if the file raises.
	if (journal* const j = _tasks->reload_journal(); j != nullptr) {
		lua_rawgeti(L, LUA_REGISTRYINDEX, found->fn_ref);   // nil for LUA_NOREF
		const int old_ref = luaL_ref(L, LUA_REGISTRYINDEX);
		j->add([this, one = found, old_ref, file = found->file, line = found->line,
		        was_live = found->live, was_flags = found->spec_flags, was_usage = found->usage,
		        was = found->written](bool guarded) {
			if (guarded && one->written != was + 1)
				return false;
			one->written = was;
			luaL_unref(_L, LUA_REGISTRYINDEX, one->fn_ref);
			forget_compiled(*one);
			if (one->live != was_live)
				was_live ? ++_builtin_live : --_builtin_live;
			one->fn_ref = old_ref;
			one->file = file;
			one->line = line;
			one->live = was_live;
			one->spec_flags = was_flags;
			one->usage = was_usage;
			one->reported = false;
			publish(*one);
			return true;
		},
		[this, old_ref] { luaL_unref(_L, LUA_REGISTRYINDEX, old_ref); });
		found->fn_ref = LUA_NOREF;
	} else if (found->fn_ref != LUA_NOREF) {
		luaL_unref(L, LUA_REGISTRYINDEX, found->fn_ref);
		found->fn_ref = LUA_NOREF;
	}
	++found->written;
	forget_compiled(*found);
	const bool was_live = found->live;
	found->live = table_index != 0;
	if (found->live) {
		lua_pushvalue(L, table_index);
		found->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	if (found->live != was_live)
		found->live ? ++_builtin_live : --_builtin_live;
	found->spec_flags = flags;
	found->usage.assign(usage);
	found->file.assign(file);
	found->line = line;
	found->reported = false;
	publish(*found);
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
	const bool is_spec = lua_type(L, fn_index) == LUA_TTABLE;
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
		j->add([this, one = found, fresh, old_ref, file = found->file, line = found->line,
		        was = found->generation, was_live = found->live, was_spec = found->is_spec](bool guarded) {
			if (guarded && one->generation != was + 1)
				return false;
			luaL_unref(_L, LUA_REGISTRYINDEX, one->fn_ref);
			// What was compiled was the new table's: the old one compiles again
			// on its next Tab.
			forget_compiled(*one);
			if (fresh) {
				if (_abi != nullptr)
					_abi->set(_abi->registry, one->name, nullptr, nullptr);
				luaL_unref(_L, LUA_REGISTRYINDEX, old_ref);
				for (auto it = _records.begin(); it != _records.end(); ++it)
					if (it->get() == one) {
						_records.erase(it);
						break;
					}
				return true;
			}
			one->fn_ref = old_ref;
			one->file = file;
			one->line = line;
			one->generation = was;
			one->live = was_live;
			one->is_spec = was_spec;
			if (_abi != nullptr) {
				if (was_live)
					publish(*one);
				else
					_abi->set(_abi->registry, one->name, nullptr, nullptr);
			}
			return true;
		},
		[this, old_ref] { luaL_unref(_L, LUA_REGISTRYINDEX, old_ref); });
		// The old reference now belongs to the journal.
		found->fn_ref = LUA_NOREF;
	} else if (found->fn_ref != LUA_NOREF) {
		luaL_unref(L, LUA_REGISTRYINDEX, found->fn_ref);
	}
	forget_compiled(*found);
	lua_pushvalue(L, fn_index);
	found->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	found->is_spec = is_spec;
	found->file.assign(file);
	found->line = line;
	found->live = true;
	found->reported = false;
	found->slow = false;
	generation = ++found->generation;
	publish(*found);
	return LESH_OK;
}

std::int32_t completion_providers::remove(std::string_view name, std::uint32_t generation) noexcept {
	record* const found = find(name);
	if (found == nullptr || !found->live || found->generation != generation)
		return LESH_ERR_NOTFOUND;
	if (journal* const j = _tasks->reload_journal(); j != nullptr)
		j->add([this, found, generation](bool guarded) {
			if (guarded && found->generation != generation)
				return false;
			found->live = true;
			publish(*found);
			return true;
		});
	found->live = false;
	if (_abi != nullptr)
		_abi->set(_abi->registry, found->name, nullptr, nullptr);
	return LESH_OK;
}

void completion_providers::remove_from(std::string_view file, std::string_view folder) {
	for (std::size_t at = 0; at < _records.size(); ++at) {
		record& one = *_records[at];
		if (one.live && (one.file == file || std::string_view{one.file}.starts_with(folder)))
			(void)remove(one.name, one.generation);
	}
}

bool completion_providers::live(std::string_view name, std::uint32_t generation) const noexcept {
	const record* const found = find(name);
	return found != nullptr && found->live && found->generation == generation;
}

std::uint64_t completion_providers::errors(std::string_view name) const noexcept {
	const record* const found = find(name);
	return found == nullptr ? 0 : found->errors;
}

void completion_providers::report(record& one, const char* message) {
	++one.errors;
	if (one.reported)
		return;
	one.reported = true;
	_tasks->before_report();
	std::fprintf(stderr, "lesh: %s %s (%s:%u): %s\n", one.builtin ? "builtin spec" : "completion provider",
	             one.name.c_str(), one.file.c_str(), one.line,
	             message != nullptr ? message : "(error object is not a string)");
	std::fflush(stderr);
}

const spec::command_spec* completion_providers::on_resolve(void* record_) {
	auto& one = *static_cast<record*>(record_);
	if (one.spec != nullptr)
		return one.spec.get();
	if (one.compile_failed)
		return nullptr;
	// THE FIRST TAB compiles the table (#407), on the lane, in one walk.
	return one.owner->compile(one);
}

const spec::command_spec* completion_providers::compile(record& one) {
	lua_State* const L = _lane;
	// A recompile references every function again.
	for (const int ref : one.functions)
		luaL_unref(_L, LUA_REGISTRYINDEX, ref);
	one.functions.clear();
	lua_rawgeti(L, LUA_REGISTRYINDEX, one.fn_ref);
	tl::small_string error;
	one.spec = compile_spec(L, -1, one.name, one.functions, error,
	                        std::span<const tl::small_string>{one.expanded.data(), one.expanded.size()});
	lua_pop(L, 1);
	if (one.spec == nullptr) {
		one.compile_failed = true;
		report(one, error.c_str());
	}
	return one.spec.get();
}

const spec::command_spec* completion_providers::on_expand(void* record_, const spec::command_spec& old,
                                                          spec::index node) {
	auto& one = *static_cast<record*>(record_);
	if (one.compile_failed || one.spec.get() != &old)
		return nullptr;
	// THE FIRST DESCENT into a deferred subcommand compiles the table again
	// with that subtree whole (#407 phase 3): the root and the subtrees
	// already descended into are walked again, the rest stay names.
	spec::index chain[64];
	std::size_t depth = 0;
	for (spec::index n = node; n != 0 && n != spec::kNone && depth < 64; n = old.at(n).parent)
		chain[depth++] = n;
	tl::small_string path;
	for (std::size_t i = depth; i-- > 0;) {
		if (i + 1 != depth)
			path.push_back('\x1f');
		path.append(old.view(old.at(chain[i]).name));
	}
	for (const tl::small_string& seen : one.expanded)
		if (std::string_view{seen} == std::string_view{path})
			return nullptr;
	one.expanded.push_back(std::move(path));
	return one.owner->compile(one);
}

bool completion_providers::on_dynamic(void* call, void* record_, std::uint32_t id,
                                      const spec::position& at) {
	auto& one = *static_cast<record*>(record_);
	if (id >= one.functions.size())
		return false;
	return one.owner->call_function(one, one.functions[id], call, &at);
}

bool completion_providers::on_complete(void* call, void* record_) {
	auto& one = *static_cast<record*>(record_);
	return one.owner->call_function(one, one.fn_ref, call);
}

bool completion_providers::call_function(record& one, int fn_ref, void* call,
                                         const spec::position* at) {
	completion_providers& self = *this;
	const complete_abi& abi = *self._abi;
	lua_State* const L = self._lane;
	const int base = lua_gettop(L);
	const bool pause = abi.automatic != nullptr && abi.automatic(call);
	if (pause && one.slow) {
		abi.leave_to_key(call);
		return true;
	}

	// The context table, refreshed in place: the words, then the rest.
	lua_rawgeti(L, LUA_REGISTRYINDEX, fn_ref);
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
	// A spec's hatch is told where it was asked (#407 phase 2): the
	// subcommands the line named, and the option whose value is wanted.
	if (at != nullptr && one.spec != nullptr) {
		const spec::command_spec& s = *one.spec;
		spec::index chain[64];
		std::size_t depth = 0;
		for (spec::index n = at->node; n != 0 && n != spec::kNone && depth < 64; n = s.at(n).parent)
			chain[depth++] = n;
		lua_rawgeti(L, LUA_REGISTRYINDEX, self._path_ref);
		for (std::size_t i = 0; i < depth; ++i) {
			const std::string_view name = s.view(s.at(chain[depth - 1 - i]).name);
			lua_pushlstring(L, name.data(), name.size());
			lua_rawseti(L, -2, static_cast<int>(i) + 1);
		}
		for (std::size_t i = depth; i < self._path_length; ++i) {
			lua_pushnil(L);
			lua_rawseti(L, -2, static_cast<int>(i) + 1);
		}
		self._path_length = depth;
		raw_set_field(L, -2, "path");
		if (at->what == spec::position::kind::option_value && at->option != spec::kNone) {
			const std::string_view name = s.view(s.names(s.option_at(at->option))[0]);
			lua_pushlstring(L, name.data(), name.size());
		} else {
			lua_pushnil(L);
		}
		raw_set_field(L, -2, "option");
	} else {
		lua_pushnil(L);
		raw_set_field(L, -2, "path");
		lua_pushnil(L);
		raw_set_field(L, -2, "option");
	}

	int rc = 0;
	bool cut = false;
	guarded_slice slice{kPauseBudget, "ran %d ms on a pause"};
	const auto started = tl::steady_clock::now();
	{
		const entered in{*self._tasks, entry::provider};
		if (pause)
			(void)guard_arm(L, slice);
		rc = protected_call(L, 1, 1);
		cut = lua_running::interrupted();
	}
	const bool stopped = pause && guard_disarm(slice);
	one.slow = stopped || tl::steady_clock::now() - started > kPauseWall;
	bool answered = false;
	if (stopped) {
		// Not an error of the function's: a Tab lets it run to its end.
		abi.leave_to_key(call);
		answered = true;
	} else if (rc != 0) {
		if (!cut)
			self.report(one, lua_tostring(L, -1));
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
