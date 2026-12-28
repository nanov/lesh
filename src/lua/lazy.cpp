#include "lua/lazy.h"
#include "lua/protected.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include "leshper/abi.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/providers.h"
#include "lua/reload.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <cstdio>
#include <string_view>

// See lazy.h. Nothing here raises into Lua (#361): `add` is the binding's
// phase 2, its arguments checked before it is called.

namespace lesh::lua {

struct lazy::key_trigger {
	spec* owner = nullptr;
	std::uint32_t map = 0;
	tl::vector<std::uint32_t> codes;
	tl::small_string label;        // the key as the config wrote it, for a warning
	tl::small_string placeholder;  // `lazy_key_<n>`
	tl::small_string previous;     // what the key ran before; empty when unbound
	bool bound = false;       // the placeholder is in the keymap
	bool restored = false;    // the module did not bind it; `previous` is back
};

struct lazy::command_trigger {
	spec* owner = nullptr;
	tl::small_string name;
	bool registered = false;  // the placeholder builtin is in the table
	// The registered row the placeholder replaced (#313): a Lua builtin, or
	// another spec's placeholder for the same name. Null fn when there was none.
	lesh_builtin_fn previous_fn = nullptr;
	void* previous_userdata = nullptr;
};

struct lazy::event_trigger {
	spec* owner = nullptr;
	std::uint64_t id = 0;
	bool subscribed = false;
};

struct lazy::spec {
	enum class phase : std::uint8_t { waiting, loading, loaded, failed };
	lazy* self = nullptr;
	tl::small_string module;
	tl::small_string file;
	std::uint32_t line = 0;
	std::uint64_t origin = 0;
	// The config load that registered it (#277), 0 outside one.
	std::uint32_t load = 0;
	phase at = phase::waiting;
	tl::vector<tl::unique<key_trigger>> keys;
	tl::vector<tl::unique<command_trigger>> commands;
	tl::vector<tl::unique<event_trigger>> events;
};

namespace {

lesh_shell* shell_handle(runtime& owner) { return ::lesh::runtime::abi_handle(owner.shell()); }

// The action bound to `codes` in `map`, or empty. Config-time and trigger-time
// only, never per key that is not a lazy one.
tl::small_string bound_to(lesh_registry* registry, std::uint32_t map,
                     const tl::vector<std::uint32_t>& codes) {
	char buffer[128];
	size_t length = 0;
	const int32_t rc = lesh_keymap_lookup(registry, map, codes.data(), codes.size(), buffer,
	                                      sizeof buffer, &length);
	if (rc == LESH_OK)
		return tl::small_string{buffer, length};
	if (rc != LESH_ERR_TOOSMALL)
		return {};
	tl::small_string name(length, '\0');
	(void)lesh_keymap_lookup(registry, map, codes.data(), codes.size(), name.data(), name.size(),
	                         &length);
	return name;
}

// Binds `codes` in `map` to `action` (empty unbinds).
bool bind_codes(lesh_registry* registry, std::uint32_t map, const tl::vector<std::uint32_t>& codes,
          std::string_view action, std::uint64_t origin) {
	std::uint32_t id = 0;
	if (!action.empty() && lesh_action_id(registry, action.data(), action.size(), &id) != LESH_OK)
		return false;
	const size_t count = codes.size();
	int32_t status = LESH_OK;
	return lesh_keymap_bind_from(registry, &map, codes.data(), &count, &id, 1, origin, &status) == 0
	       && status == LESH_OK;
}

// A word as the shell would read it back: bare when it holds nothing the
// shell treats specially, else single-quoted.
void append_word(tl::small_string& line, std::string_view word) {
	bool plain = !word.empty();
	for (const char c : word)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'
		      || c == '-' || c == '.' || c == '/' || c == ',' || c == ':' || c == '+' || c == '@'
		      || c == '%'))
			plain = false;
	if (!line.empty())
		line.push_back(' ');
	if (plain) {
		line.append(word);
		return;
	}
	line.push_back('\'');
	for (const char c : word) {
		if (c == '\'')
			line.append("'\\''");
		else
			line.push_back(c);
	}
	line.push_back('\'');
}

// Whether `name`'s registered row is still the one `trigger` placed (#313). A
// module that registered the name since, or a later spec's placeholder, owns it
// now, and taking the row would take theirs.
bool still_ours(lesh_shell* shell, const tl::small_string& name, const void* trigger) {
	lesh_builtin_fn fn = nullptr;
	void* userdata = nullptr;
	return lesh_builtin_lookup(shell, name.data(), name.size(), &fn, &userdata) == LESH_OK
	       && userdata == trigger;
}

// `require(name)`, run by `lazy::load` under its pcall.
int require_module(lua_State* L) {
	lua_getglobal(L, "require");
	lua_insert(L, 1);
	lua_call(L, 1, 0);
	return 0;
}

// `keys` as the prelude lays it out, `{ map, n, code1..coden, ... }`, checked
// whole before anything is made (#313): a count that is not a whole number
// the list holds walked the list backwards, or not at all, forever.
bool well_formed_keys(lua_State* L, int index) {
	const auto total = static_cast<lua_Number>(lua_objlen(L, index));
	for (lua_Number at = 1; at + 1 <= total;) {
		lua_rawgeti(L, index, static_cast<int>(at + 1));
		const lua_Number n = lua_tonumber(L, -1);
		const bool number = lua_type(L, -1) == LUA_TNUMBER;
		lua_pop(L, 1);
		if (!number || !(n >= 0 && at + 1 + n <= total) || n != static_cast<lua_Number>(static_cast<int>(n)))
			return false;
		at += 2 + n;
	}
	return true;
}

void report(runtime& owner, key_bindings& tasks, std::string_view text) {
	if (check_counts* const counts = tasks.check(); counts != nullptr) {
		counts->warnings.emplace_back(text.data(), text.size());
		return;
	}
	(void)lesh_report(shell_handle(owner), text.data(), text.size());
}

} // namespace

lazy::lazy(lua_State* L, runtime& owner, key_bindings& tasks, callbacks& shell_callbacks) noexcept
	: _L(L), _owner(owner), _tasks(tasks), _callbacks(shell_callbacks) {}

lazy::~lazy() {
	// THE SHELL OUTLIVES THIS OBJECT: every row and subscription still the
	// placeholder's goes, so nothing calls a trigger that is about to be freed.
	// A placeholder action stays registered, as every Lua action does; the
	// session tears the editor down before it dispatches again.
	lesh_shell* const shell = shell_handle(_owner);
	for (const tl::unique<spec>& s : _specs) {
		for (const tl::unique<command_trigger>& c : s->commands)
			if (c->registered && still_ours(shell, c->name, c.get()))
				(void)lesh_builtin_unregister(shell, c->name.data(), c->name.size());
		for (const tl::unique<event_trigger>& e : s->events)
			if (e->subscribed)
				(void)lesh_hook_remove(shell, e->id);
	}
}

std::size_t lazy::loaded() const noexcept {
	std::size_t n = 0;
	for (const tl::unique<spec>& s : _specs)
		if (s->at == spec::phase::loaded || s->at == spec::phase::failed)
			++n;
	return n;
}

bool lazy::keys_well_formed(lua_State* L, int index) noexcept { return well_formed_keys(L, index); }

int lazy::add(lua_State* L, std::string_view module) noexcept {
	const no_raise phase_two;
	// (module, keys, commands, events, file, line), every type checked by the
	// prelude and the binding.
	lesh_shell* const shell = shell_handle(_owner);
	lesh_registry* const registry = _tasks.registry();

	// A RELOAD (#277) KEEPS THE SPEC IT FINDS. A module an earlier load
	// declared is required once, as `require` caches it: loaded, a new
	// placeholder would only shadow what it bound; waiting, the first spec's
	// placeholders already wait for it. Either way the reload leaves it be.
	journal* const j = _tasks.reload_journal();
	if (j != nullptr)
		for (const tl::unique<spec>& older : _specs)
			if (older->load != j->generation()
			    && std::string_view{older->module} == module)
				return 0;

	auto made = tl::make_unique<spec>();
	spec& s = *made;
	s.self = this;
	s.load = j != nullptr ? j->generation() : _tasks.config_load();
	s.module.assign(module);
	// Its undo runs LAST, after every placeholder it made has been taken back.
	if (j != nullptr)
		j->undo([this, gone = &s] {
			for (auto it = _specs.begin(); it != _specs.end(); ++it)
				if (it->get() == gone) {
					_specs.erase(it);
					return;
				}
		});
	if (lua_type(L, 5) == LUA_TSTRING) {
		size_t n = 0;
		const char* const file = lua_tolstring(L, 5, &n);
		s.file.assign(file, n);
	}
	s.line = static_cast<std::uint32_t>(lua_tointeger(L, 6));
	const auto where = _owner.shell().make_origin(s.file, s.line);
	s.origin = (std::uint64_t{where.file} << 32) | where.line;

	// COMMANDS FIRST: the one refusal that raises, and nothing is registered
	// when it does.
	const auto commands = static_cast<int>(lua_objlen(L, 3));
	for (int i = 1; i <= commands; ++i) {
		lua_rawgeti(L, 3, i);
		size_t n = 0;
		const char* const name = lua_tolstring(L, -1, &n);
		auto c = tl::make_unique<command_trigger>();
		c->owner = &s;
		c->name.assign(name, n);
		if (j != nullptr)
			remember_builtin(*j, shell, c->name);
		if (lesh_builtin_lookup(shell, c->name.data(), c->name.size(), &c->previous_fn,
		                        &c->previous_userdata) != LESH_OK)
			c->previous_fn = nullptr;
		const int32_t rc = lesh_builtin_register(shell, c->name.data(), c->name.size(), &on_command,
		                                         c.get());
		if (rc != LESH_OK) {
			for (std::size_t done = s.commands.size(); done-- != 0;)
				put_back(shell, *s.commands[done]);
			return 1;   // the name, still on the stack
		}
		lua_pop(L, 1);
		// `help NAME` reads a spec the lazy line declared (#422) without the load.
		(void)lesh_builtin_set_help(shell, c->name.data(), c->name.size(), &callbacks::on_help,
		                            &_callbacks);
		c->registered = true;
		s.commands.push_back(std::move(c));
	}

	// KEYS: `{ map, n, code1..coden, ... }`, each bound to a placeholder of its
	// own, which remembers what the key ran before.
	const auto total = static_cast<int>(lua_objlen(L, 2));
	for (int at = 1; at + 1 <= total;) {
		lua_rawgeti(L, 2, at);
		lua_rawgeti(L, 2, at + 1);
		const auto map = static_cast<std::uint32_t>(lua_tointeger(L, -2));
		const auto n = static_cast<int>(lua_tointeger(L, -1));
		lua_pop(L, 2);
		auto k = tl::make_unique<key_trigger>();
		k->owner = &s;
		k->map = map;
		for (int j = 0; j < n; ++j) {
			lua_rawgeti(L, 2, at + 2 + j);
			k->codes.push_back(static_cast<std::uint32_t>(lua_tonumber(L, -1)));
			lua_pop(L, 1);
		}
		at += 2 + n;
		if (registry == nullptr)
			continue;
		k->placeholder = "lazy_key_";
		k->placeholder += tl::decimal{++_next_action};
		k->previous = bound_to(registry, map, k->codes);
		if (j != nullptr) {
			remember_action(*j, registry, k->placeholder);
			remember_key(*j, registry, map, k->codes.data(), k->codes.size());
		}
		if (lesh_action_register(registry, k->placeholder.c_str(), &on_key, k.get()) != LESH_OK)
			continue;
		k->bound = bind_codes(registry, map, k->codes, k->placeholder, s.origin);
		if (k->bound)
			s.keys.push_back(std::move(k));
		else  // #313: the action must not outlive the trigger it points at
			(void)lesh_action_unregister(registry, k->placeholder.c_str());
	}

	// EVENTS.
	const auto events = static_cast<int>(lua_objlen(L, 4));
	for (int i = 1; i <= events; ++i) {
		lua_rawgeti(L, 4, i);
		const auto event = static_cast<std::uint32_t>(lua_tointeger(L, -1));
		lua_pop(L, 1);
		auto e = tl::make_unique<event_trigger>();
		e->owner = &s;
		if (lesh_hook_add(shell, event, &on_event, e.get(), &e->id) == LESH_OK) {
			e->subscribed = true;
			if (j != nullptr)
				j->undo([shell, at = e.get()] {
					if (at->subscribed)
						(void)lesh_hook_remove(shell, at->id);
					at->subscribed = false;
				});
			s.events.push_back(std::move(e));
		}
	}
	_specs.push_back(std::move(made));
	return 0;
}

void lazy::load(spec& s) {
	if (s.at != spec::phase::waiting)
		return;
	s.at = spec::phase::loading;
	lesh_shell* const shell = shell_handle(_owner);
	lesh_registry* const registry = _tasks.registry();
	if (_lane == nullptr) {
		_lane = lua_newthread(_L);
		_lane_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
	lua_State* const L = _lane;
	const int base = lua_gettop(L);
	// A LOAD INSIDE A RELOAD (#315, #312) - a trigger `lesh.cmd` fired - is the
	// reload's to keep or undo: the module's writes are journalled as any
	// config's, and a rollback puts the spec back to waiting with every
	// placeholder armed again, and `package.loaded` without the module, so
	// its next trigger loads it for real. This undo is older than everything
	// the load writes, so it runs last.
	journal* const j = _tasks.reload_journal();
	if (j != nullptr) {
		// Raw, here and in the undo (#361): neither is under a pcall, and
		// `package.loaded` is the user's to give a metatable.
		raw_get_field(L, LUA_REGISTRYINDEX, "_LOADED");
		raw_get_field(L, -1, s.module.c_str());
		const bool was_loaded = !lua_isnil(L, -1);
		lua_settop(L, base);
		j->undo([this, at = &s, was_loaded] {
			at->at = spec::phase::waiting;
			for (const tl::unique<key_trigger>& k : at->keys) {
				k->bound = true;
				k->restored = false;
			}
			for (const tl::unique<command_trigger>& c : at->commands)
				c->registered = true;
			if (was_loaded || _lane == nullptr)
				return;
			raw_get_field(_lane, LUA_REGISTRYINDEX, "_LOADED");
			lua_pushnil(_lane);
			raw_set_field(_lane, -2, at->module.c_str());
			lua_pop(_lane, 1);
		});
	}
	// The events go first, whichever trigger fired: a module loads once. In
	// a reload, only once it commits; until then a waiting spec is all a
	// subscription checks, and a rollback keeps them.
	for (const tl::unique<event_trigger>& e : s.events) {
		if (!e->subscribed)
			continue;
		const auto unsubscribe = [shell, at = e.get()] {
			if (at->subscribed)
				(void)lesh_hook_remove(shell, at->id);
			at->subscribed = false;
		};
		if (j != nullptr)
			j->done(unsubscribe);
		else
			unsubscribe();
	}
	// A LAZY LOAD IS CONFIG TIME: the module may call what init.lua may. It is
	// not init.lua's load, though, so its timers are not that load's (#277):
	// a reload does not run the module again to start them again.
	const std::uint32_t outer_load = _tasks.config_load();
	_tasks.set_config_load(0);
	// `require` is looked up INSIDE the pcall (#361): `lua_getglobal` runs the
	// globals' `__index`, and a strict-globals module's raises. Out here that
	// error unwound the shell's frames - this is a command's or a hook's.
	lua_pushcfunction(L, &require_module);
	lua_pushlstring(L, s.module.data(), s.module.size());
	bool ok = false;
	{
		// A config entry, so scope 0 (#313): a job the module starts at load
		// is config time's, not the hook's or builtin's that happened to need
		// the module first, and must not stop when that call returns.
		const entered in{_tasks, entry::config};
		ok = protected_call(L, 1, 0) == 0;
	}
	_owner.load_over();
	_tasks.set_config_load(outer_load);
	if (!ok) {
		const char* const message = lua_tostring(L, -1);
		tl::small_string text = "lazy module '" + s.module + "': ";
		text += message != nullptr ? message : "(error object is not a string)";
		report(_owner, _tasks, text);
	}
	lua_settop(L, base);
	s.at = ok ? spec::phase::loaded : spec::phase::failed;
	// What `settle` is about to write, journalled first: the placeholders
	// it unbinds and unregisters come back on a rollback.
	if (j != nullptr) {
		for (const tl::unique<key_trigger>& k : s.keys)
			if (k->bound)
				remember_key(*j, registry, k->map, k->codes.data(), k->codes.size());
		for (const tl::unique<command_trigger>& c : s.commands)
			if (c->registered)
				remember_builtin(*j, shell, c->name);
	}
	settle(s);
}

void lazy::settle(spec& s) {
	lesh_registry* const registry = _tasks.registry();
	for (const tl::unique<key_trigger>& k : s.keys) {
		if (!k->bound || registry == nullptr)
			continue;
		k->bound = false;
		// STILL THE PLACEHOLDER: the module did not bind it, so what it ran
		// before comes back.
		if (bound_to(registry, k->map, k->codes) == k->placeholder) {
			(void)bind_codes(registry, k->map, k->codes, k->previous, 0);
			k->restored = true;
		}
	}
	lesh_shell* const shell = shell_handle(_owner);
	for (const tl::unique<command_trigger>& c : s.commands) {
		if (!c->registered)
			continue;
		c->registered = false;
		// A module that registered the name as a builtin replaced this row;
		// otherwise the placeholder goes, and the name means whatever else it
		// means - a function the module defined, an alias, a program.
		put_back(shell, *c);
		// A spec the lazy line declared (#422) stays only for a Lua builtin.
		if (!_callbacks.has_builtin(c->name) && _callbacks.providers() != nullptr)
			_callbacks.providers()->set_builtin_spec(_lane, c->name, 0, {}, builtin_spec_lazy, {}, 0);
	}
}

// The row is OURS ONLY WHILE IT HOLDS OUR TRIGGER (#313): asking whether a Lua
// builtin of the name exists said yes for one the placeholder had replaced, so
// the placeholder stayed and ran itself to the eval limit. What the
// placeholder replaced comes back - a Lua builtin, or another spec's
// placeholder that is still waiting - and otherwise the row goes.
void lazy::put_back(lesh_shell* shell, command_trigger& c) {
	if (!still_ours(shell, c.name, &c))
		return;
	bool restore = c.previous_fn != nullptr;
	if (restore && c.previous_fn == &on_command)
		restore = static_cast<command_trigger*>(c.previous_userdata)->registered;
	if (restore)
		(void)lesh_builtin_register(shell, c.name.data(), c.name.size(), c.previous_fn,
		                            c.previous_userdata);
	else
		(void)lesh_builtin_unregister(shell, c.name.data(), c.name.size());
}

void lazy::load_all() {
	for (std::size_t i = 0; i < _specs.size(); ++i)
		load(*_specs[i]);
}

std::int32_t lazy::on_key(lesh_editor* editor, const lesh_invocation* how, void* trigger) {
	auto& k = *static_cast<key_trigger*>(trigger);
	spec& s = *k.owner;
	lazy& self = *s.self;
	lesh_registry* const registry = self._tasks.registry();
	self.load(s);
	if (registry == nullptr)
		return LESH_OK;
	// THE KEY RUNS: what the module bound it to, or what it ran before.
	const tl::small_string target = bound_to(registry, k.map, k.codes);
	if (target.empty() || target == k.placeholder)
		return LESH_OK;
	if (k.restored && s.at == spec::phase::loaded) {
		const tl::small_string text = "lazy module '" + s.module + "' (" + s.file + ":"
		                         + tl::decimal{s.line}.view() + ") did not bind the key it waited for";
		report(self._owner, self._tasks, text);
	}
	return lesh_action_invoke(editor, target.c_str(), how);
}

std::int32_t lazy::on_command(const lesh_builtin_context* ctx, char** argv, void* trigger) {
	auto& c = *static_cast<command_trigger*>(trigger);
	spec& s = *c.owner;
	lazy& self = *s.self;
	// A SPEC ON THE LAZY LINE (#422) answers `--help` and refuses a bad word
	// with the module still unloaded.
	if (s.at == spec::phase::waiting)
		if (const std::int32_t gated = self._callbacks.spec_gate(ctx, argv); gated >= 0)
			return gated;
	lesh::runtime::shell_state& shell = self._owner.shell();
	const bool private_input = shell.take_private_input();
	self.load(s);
	// A command that fired while its own module was loading - the module ran
	// it at load time - has nothing to hand on to yet.
	if (s.at == spec::phase::loading)
		return 127;
	// A PIPE OF ITS OWN (#388) is still its own for the builtin the module
	// registered, which `eval` below could not say: its command is no stage. In
	// `cat log | mycmd | head` a forked child loads the module every time.
	if (std::string_view alias;
	    private_input && self._callbacks.has_builtin(c.name) && !shell.has_function(argv[0]) &&
	    !shell.find_alias(argv[0], alias)) {
		shell.set_private_input(true);
		return callbacks::on_builtin(ctx, argv, &self._callbacks);
	}
	// Run again by its argv, the placeholder gone: the command search finds
	// what the module made of the name.
	tl::small_string line;
	for (char** at = argv; at != nullptr && *at != nullptr; ++at)
		append_word(line, *at);
	return self._owner.executor().run_eval(line);
}

void lazy::on_event(lesh_shell*, const lesh_hook_event* event, void* trigger) {
	auto& e = *static_cast<event_trigger*>(trigger);
	spec& s = *e.owner;
	lazy& self = *s.self;
	if (event == nullptr || s.at != spec::phase::waiting)
		return;
	const std::size_t mark = self._callbacks.hook_mark();
	self.load(s);
	// THE EVENT THAT LOADED IT reaches the handlers the module subscribed.
	self._callbacks.deliver_since(mark, *event);
}

} // namespace lesh::lua
