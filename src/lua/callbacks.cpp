#include "lua/callbacks.h"
#include "lua/builtin_input.h"
#include "lua/protected.h"
#include "leshtl/small_string.h"

#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/providers.h"
#include "lua/reload.h"
#include "spec/check.h"
#include "lua/stdlib.h"
#include "lua/term.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdio>

// See callbacks.h. Nothing here raises: these are called by the shell, from C,
// every Lua call is protected, and the tables a handler is handed - an event's,
// a module's context - are refreshed raw, since a handler may give them a
// metatable and a raise out here would unwind the shell's frames (#361).

namespace lesh::lua {

struct callbacks::hook_record {
	callbacks* owner = nullptr;
	int fn_ref = LUA_NOREF;
	int event_ref = LUA_NOREF;
	std::uint32_t event = 0;
	std::uint64_t id = 0;
	tl::small_string file;
	std::uint32_t line = 0;
	std::uint64_t errors = 0;
	// Its place in the subscription order (#315): what the marks compare, as
	// an index would if records were never erased.
	std::size_t seq = 0;
	bool reported = false;
	bool live = false;
};

struct callbacks::builtin_record {
	tl::small_string name;
	tl::small_string file;
	std::uint32_t line = 0;
	// Moved on by every registration of the name, so a handle from an earlier
	// one names nothing (#316); false once a handle closed it.
	std::uint32_t generation = 0;
	bool live = true;
};

struct callbacks::module_record {
	callbacks* owner = nullptr;
	int fn_ref = LUA_NOREF;
	int ctx_ref = LUA_NOREF;
	tl::small_string name;
	tl::small_string file;
	std::uint32_t line = 0;
	std::uint64_t errors = 0;
	bool reported = false;
};

callbacks::callbacks(lua_State* L, lesh_shell* shell, key_bindings& tasks) noexcept
	: _L(L), _shell(shell), _tasks(&tasks) {
	_lane = lua_newthread(L);
	_lane_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_newtable(L);
	_builtins_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_newtable(L);
	_argv_tables_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_newtable(L);
	_opts_tables_ref = luaL_ref(L, LUA_REGISTRYINDEX);
}

callbacks::~callbacks() {
	// THE SHELL OUTLIVES THIS OBJECT, and keeps calling what is registered on
	// it: every subscription and every row goes, so nothing calls a record that
	// is about to be freed. The Lua references go with the state.
	for (const tl::unique<hook_record>& each : _hooks)
		if (each->live)
			(void)lesh_hook_remove(_shell, each->id);
	for (const tl::unique<builtin_record>& each : _builtins)
		if (each->live)
			(void)lesh_builtin_unregister(_shell, each->name.data(), each->name.size());
}

void callbacks::report(std::string_view message) {
	++_reports;
	_tasks->before_report();
	std::fprintf(stderr, "lesh: %.*s\n", static_cast<int>(message.size()), message.data());
	std::fflush(stderr);
}

void callbacks::report_once(bool& reported, std::uint64_t& errors, lua_State* L) {
	++errors;
	if (reported)
		return;
	reported = true;
	const char* const message = lua_tostring(L, -1);
	report(message != nullptr ? message : "(error object is not a string)");
}

// --- hooks ---------------------------------------------------------------------

namespace {

// The fields an event's table carries, set once at subscription so a refresh
// only overwrites: a table that never grows never reallocates.
void seed_event_table(lua_State* L, std::uint32_t event, key_bindings& bindings) {
	switch (event) {
	case LESH_HOOK_TERM_CAPS:
		// THE VIEW ITSELF (#410): live, so there is nothing to refresh.
		push_term_caps(L, bindings);
		break;
	case LESH_HOOK_COLOR_SCHEME:
		// The view pins `dark` and `light`, so a refresh finds them.
		push_term_caps(L, bindings);
		lua_pop(L, 1);
		lua_createtable(L, 0, 1);
		push_color_scheme(L, 1);
		raw_set_field(L, -2, "scheme");
		break;
	case LESH_HOOK_FOCUS:
		lua_createtable(L, 0, 1);
		lua_pushboolean(L, 1);
		raw_set_field(L, -2, "focused");
		break;
	case LESH_HOOK_PREEXEC:
		lua_createtable(L, 0, 1);
		lua_pushliteral(L, "");
		raw_set_field(L, -2, "line");
		break;
	case LESH_HOOK_PRECMD:
		lua_createtable(L, 0, 2);
		lua_pushinteger(L, 0);
		raw_set_field(L, -2, "status");
		lua_pushinteger(L, 0);
		raw_set_field(L, -2, "duration_ms");
		break;
	case LESH_HOOK_CHPWD:
		lua_createtable(L, 0, 2);
		lua_pushliteral(L, "");
		raw_set_field(L, -2, "old");
		lua_pushliteral(L, "");
		raw_set_field(L, -2, "new");
		break;
	default:
		lua_createtable(L, 0, 1);
		lua_pushinteger(L, 0);
		raw_set_field(L, -2, "status");
		break;
	}
}

void refresh_event_table(lua_State* L, const lesh_hook_event& ev) {
	switch (ev.event) {
	case LESH_HOOK_TERM_CAPS:
		break;
	case LESH_HOOK_COLOR_SCHEME:
		push_color_scheme(L, ev.status);
		raw_set_field(L, -2, "scheme");
		break;
	case LESH_HOOK_FOCUS:
		lua_pushboolean(L, ev.status == 1 ? 1 : 0);
		raw_set_field(L, -2, "focused");
		break;
	case LESH_HOOK_PREEXEC:
		lua_pushlstring(L, ev.line != nullptr ? ev.line : "", ev.line_len);
		raw_set_field(L, -2, "line");
		break;
	case LESH_HOOK_PRECMD:
		lua_pushinteger(L, ev.status);
		raw_set_field(L, -2, "status");
		lua_pushnumber(L, static_cast<lua_Number>(ev.duration_ms));
		raw_set_field(L, -2, "duration_ms");
		break;
	case LESH_HOOK_CHPWD:
		lua_pushlstring(L, ev.old_dir != nullptr ? ev.old_dir : "", ev.old_dir_len);
		raw_set_field(L, -2, "old");
		lua_pushlstring(L, ev.new_dir != nullptr ? ev.new_dir : "", ev.new_dir_len);
		raw_set_field(L, -2, "new");
		break;
	default:
		lua_pushinteger(L, ev.status);
		raw_set_field(L, -2, "status");
		break;
	}
}

} // namespace

std::int32_t callbacks::add_hook(lua_State* L, std::uint32_t event, int fn_index,
                                 std::string_view file, std::uint32_t line,
                                 std::uint64_t& id_out) noexcept {
	const no_raise phase_two;
	compact_hooks();
	hook_record& record = *_hooks.emplace_back(tl::make_unique<hook_record>());
	record.owner = this;
	record.seq = _next_seq++;
	record.event = event;
	record.file.assign(file);
	record.line = line;
	const std::int32_t rc = lesh_hook_add(_shell, event, &on_event, &record, &id_out);
	if (rc != LESH_OK) {
		_hooks.pop_back();
		return rc;
	}
	record.id = id_out;
	record.live = true;
	lua_pushvalue(L, fn_index);
	record.fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	seed_event_table(L, event, *_tasks);
	record.event_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	// The host delivers what already happened, or turns on what the event
	// needs (#410).
	if (binding_host* const host = _tasks->host(); host != nullptr)
		host->hook_subscribed(event, record.seq);
	if (journal* const j = reload_journal(); j != nullptr)
		j->undo([this, id = record.id] { (void)remove_hook(id); });
	return LESH_OK;
}

journal* callbacks::reload_journal() const noexcept { return _tasks->reload_journal(); }

void callbacks::compact_hooks() {
	// REMOVED RECORDS ARE ERASED (#315), so a one-shot hook per prompt does not
	// grow the table. Not while a handler runs - `on_event` and `deliver_since`
	// hold a record or walk by index - and not while a reload's journal may
	// still put a parked one back. The shell never calls a removed record again.
	if (_dispatching != 0 || _tasks->attached_journal() != nullptr)
		return;
	tl::erase_if(_hooks, [](const tl::unique<hook_record>& r) {
		return !r->live && r->fn_ref == LUA_NOREF;
	});
}

void callbacks::remove_from(std::string_view file, std::string_view folder) {
	const auto of_it = [&](std::string_view one) {
		return one == file || one.starts_with(folder);
	};
	for (std::size_t at = 0; at < _hooks.size(); ++at)
		if (_hooks[at]->live && of_it(_hooks[at]->file))
			(void)remove_hook(_hooks[at]->id);
	for (std::size_t at = 0; at < _builtins.size(); ++at) {
		builtin_record& one = *_builtins[at];
		lesh_builtin_fn fn = nullptr;
		void* userdata = nullptr;
		if (one.live && of_it(one.file)
		    && lesh_builtin_lookup(_shell, one.name.data(), one.name.size(), &fn, &userdata) == LESH_OK
		    && userdata == this)
			(void)remove_builtin(one.name, one.generation);
	}
}

void callbacks::replace_by_origin() {
	const std::size_t mark = _reload_mark;
	const std::size_t count = _hooks.size();
	for (std::size_t i = 0; i < count; ++i) {
		const hook_record& made = *_hooks[i];
		if (made.seq < mark || !made.live || made.file.empty())
			continue;
		for (std::size_t old = 0; old < count; ++old) {
			const hook_record& was = *_hooks[old];
			if (was.seq < mark && was.live && was.event == made.event && was.line == made.line
			    && was.file == made.file)
				(void)remove_hook(was.id);
		}
	}
	_reload_mark = 0;
	compact_hooks();
}

std::int32_t callbacks::remove_hook(std::uint64_t id) {
	journal* const j = reload_journal();
	for (std::size_t at = 0; at < _hooks.size(); ++at) {
		hook_record& record = *_hooks[at];
		if (!record.live || record.id != id)
			continue;
		record.live = false;
		// PARKED, NOT REMOVED (#277): a hook from before a reload, taken off
		// by the file being reloaded. It stays subscribed and is skipped, so a
		// rollback puts it back as it was, id and all.
		if (j != nullptr && record.seq < _reload_mark) {
			hook_record* const parked = &record;
			j->add(
				[parked](bool) {
					parked->live = true;
					return true;
				},
				[this, parked] {
					(void)lesh_hook_remove(_shell, parked->id);
					luaL_unref(_L, LUA_REGISTRYINDEX, parked->fn_ref);
					luaL_unref(_L, LUA_REGISTRYINDEX, parked->event_ref);
					parked->fn_ref = parked->event_ref = LUA_NOREF;
				});
			return LESH_OK;
		}
		(void)lesh_hook_remove(_shell, id);
		luaL_unref(_L, LUA_REGISTRYINDEX, record.fn_ref);
		luaL_unref(_L, LUA_REGISTRYINDEX, record.event_ref);
		record.fn_ref = record.event_ref = LUA_NOREF;
		return LESH_OK;
	}
	return LESH_ERR_NOTFOUND;
}

void callbacks::push_hook_list(lua_State* L) const {
	lua_newtable(L);
	int n = 0;
	for (const tl::unique<hook_record>& each : _hooks) {
		const hook_record& record = *each;
		if (!record.live)
			continue;
		lua_createtable(L, 0, 4);
		char name[32];
		size_t length = 0;
		if (lesh_hook_event_name(record.event, name, sizeof name, &length) == LESH_OK) {
			lua_pushlstring(L, name, length);
			raw_set_field(L, -2, "event");
		}
		if (!record.file.empty()) {
			lua_pushlstring(L, record.file.data(), record.file.size());
			raw_set_field(L, -2, "file");
			lua_pushinteger(L, record.line);
			raw_set_field(L, -2, "line");
		}
		lua_pushnumber(L, static_cast<lua_Number>(record.errors));
		raw_set_field(L, -2, "errors");
		lua_rawseti(L, -2, ++n);
	}
}

void callbacks::deliver_since(std::size_t mark, const lesh_hook_event& event) {
	// By index and up to the size now: a handler subscribing another while it
	// runs adds one this delivery does not reach, as the shell's dispatch does.
	const std::size_t count = _hooks.size();
	++_dispatching;
	for (std::size_t i = 0; i < count; ++i) {
		hook_record* const record = _hooks[i].get();
		if (record->seq >= mark && record->live && record->event == event.event)
			on_event(_shell, &event, record);
	}
	--_dispatching;
	compact_hooks();
}

bool callbacks::has_builtin(std::string_view name) const noexcept {
	for (const tl::unique<builtin_record>& each : _builtins)
		if (each->name == name && each->live)
			return true;
	return false;
}

bool callbacks::hook_live(std::uint64_t id) const noexcept {
	for (const tl::unique<hook_record>& each : _hooks)
		if (each->id == id)
			return each->live;
	return false;
}

bool callbacks::builtin_live(std::string_view name, std::uint32_t generation) const noexcept {
	for (const tl::unique<builtin_record>& each : _builtins)
		if (each->name == name)
			return each->live && each->generation == generation;
	return false;
}

std::int32_t callbacks::remove_builtin(std::string_view name, std::uint32_t generation) noexcept {
	const no_raise phase_two;
	builtin_record* found = nullptr;
	for (const tl::unique<builtin_record>& each : _builtins)
		if (each->name == name)
			found = each.get();
	if (found == nullptr || !found->live || found->generation != generation)
		return LESH_ERR_NOTFOUND;
	journal* const j = reload_journal();
	if (j != nullptr)
		remember_builtin(*j, _shell, name, nullptr);
	(void)lesh_builtin_unregister(_shell, name.data(), name.size());
	// Its spec goes with it, whoever declared it: a removal flagged as a lazy
	// line's takes a lazy line's spec too.
	if (_providers != nullptr)
		_providers->set_builtin_spec(_L, name, 0, {}, builtin_spec_lazy, {}, 0);
	// The function stays in the dispatch table until it is registered again:
	// nothing calls a name the shell no longer has.
	found->live = false;
	if (j != nullptr)
		j->add([found, generation](bool guarded) {
			if (guarded && found->generation != generation)
				return false;
			found->live = true;
			return true;
		});
	return LESH_OK;
}

void callbacks::on_event(lesh_shell*, const lesh_hook_event* event, void* record_) {
	auto& record = *static_cast<hook_record*>(record_);
	if (!record.live || event == nullptr)
		return;
	callbacks& self = *record.owner;
	lua_State* const L = self._lane;
	const int base = lua_gettop(L);
	lua_rawgeti(L, LUA_REGISTRYINDEX, record.fn_ref);
	lua_rawgeti(L, LUA_REGISTRYINDEX, record.event_ref);
	refresh_event_table(L, *event);
	// A SCOPE FOR THE JOBS THE HANDLER STARTS (#261): they stop when it returns,
	// unless detached.
	const std::uint64_t scope = self._tasks->new_scope();
	++self._dispatching;
	int rc = 0;
	bool cut = false; // by Ctrl-C: nothing is said
	{
		const entered in{*self._tasks, entry::hook, scope};
		rc = protected_call(L, 1, 0);
		cut = lua_running::interrupted();
	}
	if (rc != 0 && !cut)
		self.report_once(record.reported, record.errors, L);
	--self._dispatching;
	if (self._jobs != nullptr)
		self._jobs->end_scope(scope);
	lua_settop(L, base);
	// `record` is not touched past here: it may be erased now.
	self.compact_hooks();
}

std::uint64_t callbacks::hook_errors(std::uint64_t id) const noexcept {
	for (const tl::unique<hook_record>& each : _hooks)
		if (each->id == id)
			return each->errors;
	return 0;
}

// --- builtins ------------------------------------------------------------------

std::int32_t callbacks::add_builtin(lua_State* L, std::string_view name, int fn_index,
                                    std::string_view file, std::uint32_t line,
                                    std::uint32_t& generation, int spec_index,
                                    std::string_view usage, std::uint8_t flags) noexcept {
	const no_raise phase_two;
	journal* const j = reload_journal();
	journal::step row;
	if (j != nullptr)
		row = builtin_row(_shell, name, this);
	const std::int32_t rc = lesh_builtin_register(_shell, name.data(), name.size(), &on_builtin, this);
	if (rc != LESH_OK)
		return rc;
	(void)lesh_builtin_set_help(_shell, name.data(), name.size(), &on_help, this);
	// ITS SPEC (#422), kept as a table until something needs it compiled.
	if (_providers != nullptr)
		_providers->set_builtin_spec(L, name, spec_index, usage, flags, file, line);
	lua_rawgeti(L, LUA_REGISTRYINDEX, _builtins_ref);
	lua_pushlstring(L, name.data(), name.size());
	// A RELOAD (#277) keeps the function the name dispatched to, to put back.
	int old_ref = LUA_NOREF;
	if (j != nullptr) {
		lua_pushvalue(L, -1);
		lua_rawget(L, -3);
		old_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	lua_pushvalue(L, fn_index);
	lua_rawset(L, -3);
	lua_pop(L, 1);
	builtin_record* found = nullptr;
	for (const tl::unique<builtin_record>& each : _builtins)
		if (each->name == name)
			found = each.get();
	const bool fresh = found == nullptr;
	if (fresh) {
		found = _builtins.emplace_back(tl::make_unique<builtin_record>()).get();
		found->name.assign(name);
	}
	if (j != nullptr) {
		auto put_back = [this, record = found, fresh, old_ref, file = found->file,
		                 line = found->line, was = found->generation, was_live = found->live,
		                 row = std::move(row)](bool guarded) mutable {
			if (guarded && record->generation != was + 1)
				return false;
			(void)row(guarded);
			lua_State* const S = _L;
			lua_rawgeti(S, LUA_REGISTRYINDEX, _builtins_ref);
			lua_pushlstring(S, record->name.data(), record->name.size());
			lua_rawgeti(S, LUA_REGISTRYINDEX, old_ref);   // nil for LUA_REFNIL
			lua_rawset(S, -3);
			lua_pop(S, 1);
			luaL_unref(S, LUA_REGISTRYINDEX, old_ref);
			if (fresh) {
				for (auto it = _builtins.begin(); it != _builtins.end(); ++it)
					if (it->get() == record) {
						_builtins.erase(it);
						break;
					}
				return true;
			}
			record->file = file;
			record->line = line;
			record->generation = was;
			record->live = was_live;
			return true;
		};
		j->add(std::move(put_back), [this, old_ref] { luaL_unref(_L, LUA_REGISTRYINDEX, old_ref); });
	}
	found->file.assign(file);
	found->line = line;
	found->live = true;
	generation = ++found->generation;
	return LESH_OK;
}

void callbacks::push_argv(char** argv) {
	// One table per nesting depth - a builtin run by `lesh.cmd` inside another
	// gets its own - made on that depth's first use and refreshed after.
	lua_State* const L = _lane;
	const std::uint32_t depth = _builtin_depth;
	lua_rawgeti(L, LUA_REGISTRYINDEX, _argv_tables_ref);
	lua_rawgeti(L, -1, static_cast<int>(depth) + 1);
	if (lua_isnil(L, -1)) {
		lua_pop(L, 1);
		lua_createtable(L, 4, 0);
		lua_pushvalue(L, -1);
		lua_rawseti(L, -3, static_cast<int>(depth) + 1);
	}
	lua_remove(L, -2);
	if (_argv_lengths.size() <= depth)
		_argv_lengths.resize(depth + 1);  // value-initialised: zeros
	std::uint32_t n = 0;
	for (; argv[n] != nullptr; ++n) {
		lua_pushstring(L, argv[n]);
		lua_rawseti(L, -2, static_cast<int>(n) + 1);
	}
	for (std::uint32_t i = n; i < _argv_lengths[depth]; ++i) {
		lua_pushnil(L);
		lua_rawseti(L, -2, static_cast<int>(i) + 1);
	}
	_argv_lengths[depth] = n;
}

// --- a builtin's spec (#422) ---------------------------------------------------------

namespace {

// Where a builtin writes: the shell's descriptor through its context, which
// knows a capture, or straight to the descriptor without one.
void write_to(const lesh_builtin_context* ctx, int fd, std::string_view text) {
	if (ctx != nullptr && ctx->write != nullptr) {
		(void)ctx->write(ctx, fd, text.data(), text.size());
		return;
	}
	std::FILE* const stream = fd == 1 ? stdout : stderr;
	std::fwrite(text.data(), 1, text.size(), stream);
	std::fflush(stream);
}

// `t`'s every key gone, in place: a table that is refilled keeps its size.
void clear_table(lua_State* L, int t) {
	lua_pushnil(L);
	while (lua_next(L, t) != 0) {
		lua_pop(L, 1);
		lua_pushvalue(L, -1);
		lua_pushnil(L);
		lua_rawset(L, t);
	}
}

// The checked line into `{ path, options, operands }` (#422), the three tables
// at `path`, `options` and `operands`.
class opts_filler final : public spec::check_visitor {
public:
	opts_filler(lua_State* L, const spec::command_spec& spec, int path, int options, int operands)
		: L(L), _spec(spec), _path(path), _options(options), _operands(operands) {}

	void subcommand(spec::index node) override {
		const std::string_view name = _spec.view(_spec.at(node).name);
		lua_pushlstring(L, name.data(), name.size());
		lua_rawseti(L, _path, ++_path_n);
	}

	void option(spec::index o, std::string_view value, bool has_value) override {
		const std::string_view key = spec::option_key(_spec, o);
		const bool repeatable = (_spec.option_at(o).flags & spec::option_repeatable) != 0;
		lua_pushlstring(L, key.data(), key.size());
		if (!repeatable) {
			// A flag is true, a value its string; the last one given wins.
			if (has_value)
				lua_pushlstring(L, value.data(), value.size());
			else
				lua_pushboolean(L, 1);
			lua_rawset(L, _options);
			return;
		}
		lua_pushvalue(L, -1);
		lua_rawget(L, _options);
		if (!has_value) {
			// A repeatable flag counts: `-vvv` is 3.
			const lua_Integer was = lua_type(L, -1) == LUA_TNUMBER ? lua_tointeger(L, -1) : 0;
			lua_pop(L, 1);
			lua_pushinteger(L, was + 1);
			lua_rawset(L, _options);
			return;
		}
		// A repeatable value is a list of them, in order.
		if (lua_type(L, -1) != LUA_TTABLE) {
			lua_pop(L, 1);
			lua_createtable(L, 2, 0);
			lua_pushvalue(L, -2);
			lua_pushvalue(L, -2);
			lua_rawset(L, _options);
		}
		lua_pushlstring(L, value.data(), value.size());
		lua_rawseti(L, -2, static_cast<int>(lua_objlen(L, -2)) + 1);
		lua_pop(L, 2);
	}

	void operand(std::string_view word, spec::index, std::uint32_t) override {
		lua_pushlstring(L, word.data(), word.size());
		lua_rawseti(L, _operands, ++_operands_n);
	}

private:
	lua_State* L;
	const spec::command_spec& _spec;
	int _path;
	int _options;
	int _operands;
	int _path_n = 0;
	int _operands_n = 0;
};

// How many deferred subtrees one check may build: one per subcommand word.
constexpr int kExpansions = 64;

} // namespace

std::int32_t callbacks::spec_gate(const lesh_builtin_context* ctx, char** argv) {
	// NO SPEC, ONE LOAD: nothing below runs for a builtin without one.
	if (_providers == nullptr || !_providers->has_builtin_specs() || argv == nullptr || argv[0] == nullptr)
		return -1;
	completion_providers::record* const one = _providers->builtin_record(argv[0]);
	if (one == nullptr)
		return -1;
	const spec::command_spec* spec = _providers->resolve(*one);
	const spec::word_list words = spec::argv_words(argv);
	const std::uint32_t flags =
		(completion_providers::flags(*one) & builtin_spec_no_help) != 0 ? spec::check_no_help : 0;
	spec::check_result verdict;
	for (int round = 0; spec != nullptr; ++round) {
		verdict = spec::check(*spec, words, nullptr, flags);
		if (verdict.what != spec::check_result::problem::deferred)
			break;
		spec = round < kExpansions ? _providers->expand(*one, *spec, verdict.node) : nullptr;
	}
	// A spec that cannot be compiled was reported once; the builtin runs.
	if (spec == nullptr || verdict.ok())
		return -1;
	tl::small_string text;
	if (verdict.what == spec::check_result::problem::help) {
		spec::write_help(*spec, verdict.node, completion_providers::usage(*one), text);
		write_to(ctx, 1, text);
		return 0;
	}
	spec::describe(*spec, words, verdict, text);
	text.push_back('\n');
	write_to(ctx, 2, text);
	return 2;
}

bool callbacks::push_opts(const char* const* argv) {
	lua_State* const L = _lane;
	completion_providers::record* const one = _providers->builtin_record(argv[0]);
	const spec::command_spec* const spec = one == nullptr ? nullptr : _providers->resolve(*one);
	if (spec == nullptr)
		return false;
	// One table per nesting depth, as argv's, with its three made once.
	const std::uint32_t depth = _builtin_depth;
	lua_rawgeti(L, LUA_REGISTRYINDEX, _opts_tables_ref);
	lua_rawgeti(L, -1, static_cast<int>(depth) + 1);
	if (lua_isnil(L, -1)) {
		lua_pop(L, 1);
		lua_createtable(L, 0, 3);
		for (const char* field : {"path", "options", "operands"}) {
			lua_newtable(L);
			raw_set_field(L, -2, field);
		}
		lua_pushvalue(L, -1);
		lua_rawseti(L, -3, static_cast<int>(depth) + 1);
	}
	lua_remove(L, -2);
	const int opts = lua_gettop(L);
	raw_get_field(L, opts, "path");
	raw_get_field(L, opts, "options");
	raw_get_field(L, opts, "operands");
	const int path = opts + 1;
	for (int t = path; t <= opts + 3; ++t)
		clear_table(L, t);
	opts_filler fill{L, *spec, path, path + 1, path + 2};
	const std::uint32_t flags =
		(completion_providers::flags(*one) & builtin_spec_no_help) != 0 ? spec::check_no_help : 0;
	(void)spec::check(*spec, spec::argv_words(argv), &fill, flags);
	lua_settop(L, opts);
	return true;
}

std::int32_t callbacks::on_help(const lesh_builtin_context* ctx, const char* name, std::size_t name_len,
                                void* self_) {
	callbacks& self = *static_cast<callbacks*>(self_);
	if (self._providers == nullptr || name == nullptr)
		return LESH_ERR_NOTFOUND;
	completion_providers::record* const one = self._providers->builtin_record({name, name_len});
	if (one == nullptr || (completion_providers::flags(*one) & builtin_spec_no_help) != 0)
		return LESH_ERR_NOTFOUND;
	const spec::command_spec* const spec = self._providers->resolve(*one);
	if (spec == nullptr)
		return LESH_ERR_NOTFOUND;
	tl::small_string text;
	spec::write_help(*spec, 0, completion_providers::usage(*one), text);
	write_to(ctx, 1, text);
	return LESH_OK;
}

std::int32_t callbacks::on_builtin(const lesh_builtin_context* ctx, char** argv, void* self_) {
	callbacks& self = *static_cast<callbacks*>(self_);
	lua_State* const L = self._lane;
	if (argv == nullptr || argv[0] == nullptr)
		return 2;
	// THE SPEC FIRST (#422): `--help`, or a word it refuses, and `run` is not
	// called at all.
	if (const std::int32_t gated = self.spec_gate(ctx, argv); gated >= 0)
		return gated;
	// THE CALL'S CONTEXT (#433): what `lesh.in_subshell()` reads, and inside
	// an in-process `$( )` where `print` and `io.write` go - the capture.
	const lesh_builtin_context* const outer_context = self._context;
	self._context = ctx;
	const stdout_route route{ctx != nullptr && ctx->stdout_kind == LESH_STREAM_CAPTURE ? ctx
	                                                                                    : nullptr};
	struct context_back {
		callbacks& self;
		const lesh_builtin_context* outer;
		~context_back() { self._context = outer; }
	} const back{self, outer_context};
	const int base = lua_gettop(L);
	// THE ONE TRAMPOLINE, dispatching on the name it was called by.
	lua_rawgeti(L, LUA_REGISTRYINDEX, self._builtins_ref);
	raw_get_field(L, -1, argv[0]);
	lua_remove(L, -2);
	if (!lua_isfunction(L, -1)) {
		lua_settop(L, base);
		return 127;
	}
	self.push_argv(argv);
	// A spec'd builtin's `run(argv, opts)`: the parsed view, for it alone.
	int args = 1;
	if (self._providers != nullptr && self._providers->has_builtin_specs() && self.push_opts(argv))
		args = 2;
	++self._builtin_depth;
	const std::uint64_t scope = self._tasks->new_scope();
	// Its standard input (#388), and its status when a signal ended it.
	lesh::runtime::shell_state& shell = self._tasks->shell();
	int cut_status = -1;
	int rc = 0;
	{
		const builtin_input input{shell, *self._tasks, shell.take_private_input()};
		const entered in{*self._tasks, entry::builtin, scope};
		rc = protected_call(L, args, 1);
		if (input.was_cut())
			cut_status = input.cut_status();
		else if (lua_running::interrupted())
			cut_status = 128 + SIGINT;
	}
	if (self._jobs != nullptr)
		self._jobs->end_scope(scope);
	--self._builtin_depth;
	std::int32_t status = 0;
	if (rc != 0 && cut_status >= 0) {
		status = cut_status; // nothing is said, as when `read` is interrupted
	} else if (rc != 0) {
		const char* const message = lua_tostring(L, -1);
		self.report(message != nullptr ? message : "(error object is not a string)");
		status = 1;
	} else {
		switch (lua_type(L, -1)) {
		case LUA_TNUMBER:
			status = static_cast<std::int32_t>(lua_tointeger(L, -1));
			break;
		case LUA_TNIL:
			break;
		case LUA_TBOOLEAN:
			status = lua_toboolean(L, -1) != 0 ? 0 : 1;
			break;
		default: {
			char message[160];
			std::snprintf(message, sizeof message, "%s: a builtin returns a status number, not a %s",
			              argv[0], luaL_typename(L, -1));
			self.report(message);
			status = 1;
		}
		}
	}
	lua_settop(L, base);
	// `print` and `io.write` are stdio's, buffered: drained here, while fd 1 and
	// 2 are still the builtin's - a redirection's file, a pipeline's pipe, a
	// `$( )`'s capture - and before the executor puts them back or a child exits.
	std::fflush(stdout);
	std::fflush(stderr);
	return status;
}

// --- prompt modules --------------------------------------------------------------

std::int32_t callbacks::add_module(lua_State* L, std::string_view name, int fn_index,
                                   std::string_view file, std::uint32_t line) noexcept {
	const no_raise phase_two;
	if (_prompt == nullptr || _registry == nullptr)
		return LESH_ERR_NOTFOUND;
	module_record* record = nullptr;
	for (const tl::unique<module_record>& each : _modules)
		if (each->name == name)
			record = each.get();
	const bool fresh = record == nullptr;
	if (fresh) {
		record = _modules.emplace_back(tl::make_unique<module_record>()).get();
		record->owner = this;
		record->name.assign(name);
	}
	// A RELOAD (#277) keeps what the name resolved to and the function this
	// record called, to put back.
	journal* const j = reload_journal();
	lesh_prompt_saved* saved = nullptr;
	if (j != nullptr && _prompt->save_module != nullptr)
		(void)_prompt->save_module(_registry, record->name.c_str(), &saved);
	// THE ENGINE REFILLS A NAME IN PLACE, so a re-registration keeps this record
	// as its userdata and only the function changes.
	const std::int32_t rc = _prompt->module_register(_registry, record->name.c_str(), &on_render, record);
	if (rc != LESH_OK) {
		if (saved != nullptr)
			_prompt->discard(saved);
		if (fresh)
			_modules.pop_back();
		return rc;
	}
	key_bindings::touch mine;
	if (_tasks->attached_journal() != nullptr)
		mine = _tasks->touched(key_bindings::touch::module, name);
	if (j != nullptr) {
		const auto put_back = [this, record, saved, old_ref = record->fn_ref, file = record->file,
		                       line = record->line, mine](bool guarded) {
			if (guarded && !_tasks->untouched_since(mine))
				return false;
			if (saved != nullptr)
				(void)_prompt->restore(_registry, saved);
			luaL_unref(_L, LUA_REGISTRYINDEX, record->fn_ref);
			record->fn_ref = old_ref;
			record->file = file;
			record->line = line;
			return true;
		};
		j->add(put_back, [this, saved, old_ref = record->fn_ref] {
			if (saved != nullptr)
				_prompt->discard(saved);
			luaL_unref(_L, LUA_REGISTRYINDEX, old_ref);
		});
	} else if (record->fn_ref != LUA_NOREF) {
		luaL_unref(L, LUA_REGISTRYINDEX, record->fn_ref);
	}
	lua_pushvalue(L, fn_index);
	record->fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	if (record->ctx_ref == LUA_NOREF) {
		lua_createtable(L, 0, 2);
		lua_pushinteger(L, 0);
		raw_set_field(L, -2, "status");
		lua_pushliteral(L, "");
		raw_set_field(L, -2, "arg");
		record->ctx_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	record->file.assign(file);
	record->line = line;
	record->reported = false;
	return LESH_OK;
}

std::int32_t callbacks::on_render(lesh_prompt_context* context, void* record_) {
	auto& record = *static_cast<module_record*>(record_);
	callbacks& self = *record.owner;
	const prompt_abi& verbs = *self._prompt;
	lua_State* const L = self._lane;
	const int base = lua_gettop(L);
	lua_rawgeti(L, LUA_REGISTRYINDEX, record.fn_ref);
	lua_rawgeti(L, LUA_REGISTRYINDEX, record.ctx_ref);
	std::int32_t status = 0;
	(void)verbs.last_status(context, &status);
	lua_pushinteger(L, status);
	raw_set_field(L, -2, "status");
	// The placement's argument, through a scratch whose size is kept.
	if (self._arg_scratch.size() < 64)
		self._arg_scratch.resize(64);
	std::size_t length = 0;
	if (verbs.arg(context, self._arg_scratch.data(), self._arg_scratch.size(), &length)
	    == LESH_ERR_TOOSMALL) {
		self._arg_scratch.resize(length);
		(void)verbs.arg(context, self._arg_scratch.data(), self._arg_scratch.size(), &length);
	}
	if (length != 0)
		lua_pushlstring(L, self._arg_scratch.data(), length);
	else
		lua_pushnil(L);
	raw_set_field(L, -2, "arg");

	int rc = 0;
	bool cut = false;
	{
		const entered in{*self._tasks, entry::prompt_module};
		rc = protected_call(L, 1, 1);
		cut = lua_running::interrupted();
	}
	std::int32_t answer = LESH_PROMPT_OMITTED;
	if (rc != 0 && !cut) {
		self.report_once(record.reported, record.errors, L);
	} else if (lua_type(L, -1) == LUA_TSTRING) {
		size_t n = 0;
		const char* const text = lua_tolstring(L, -1, &n);
		if (n != 0) {
			(void)verbs.write(context, text, n);
			answer = LESH_PROMPT_READY;
		}
	} else if (!lua_isnil(L, -1) && !(lua_isboolean(L, -1) && lua_toboolean(L, -1) == 0)) {
		lua_pushfstring(L, "prompt module %s (%s:%d) returned a %s, not a string",
		                record.name.c_str(), record.file.c_str(), static_cast<int>(record.line),
		                luaL_typename(L, -1));
		self.report_once(record.reported, record.errors, L);
	}
	lua_settop(L, base);
	return answer;
}

std::uint64_t callbacks::module_errors(std::string_view name) const noexcept {
	for (const tl::unique<module_record>& each : _modules)
		if (each->name == name)
			return each->errors;
	return 0;
}

} // namespace lesh::lua
