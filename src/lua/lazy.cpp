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
#include "lua/reactors.h"
#include "lua/reload.h"
#include "lua/runtime.h"
#include "lua/timers.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <string_view>
#include <unistd.h>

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
	std::uint32_t event = 0;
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
	int opts_ref = LUA_NOREF;
	// Its last load raised; it waits again.
	bool failed = false;
	// Taken back by a reload that is still running.
	bool gone = false;
	// In a check, it had shell code, which a check does not run.
	bool shell_code = false;

	// A plugin of the user's own (#540), and nothing of a `lesh.lazy`.
	tl::small_string name;
	tl::small_string when;  // what it waits for, as the user wrote it
	bool start = false;
	tl::vector<key_bindings::key_before> keys_before;
	// What each of those keys ran when the load was over, so a reload can tell a key
	// that somebody bound since.
	tl::vector<key_bindings::key_before> keys_after;
	// The modules it required that nobody had before.
	tl::vector<tl::small_string> modules;

	[[nodiscard]] bool own() const noexcept { return !name.empty(); }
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

// `require(name)`, and `setup(opts or {})` of the table it returns, when that has one.
// Run by `lazy::load` under its pcall with (name, opts or nil).
int require_module(lua_State* L) {
	lua_getglobal(L, "require");
	lua_pushvalue(L, 1);
	lua_call(L, 1, 1);
	const int made = lua_gettop(L);
	if (lua_type(L, made) == LUA_TTABLE) {
		lua_getfield(L, made, "setup");
		if (lua_type(L, -1) == LUA_TFUNCTION) {
			if (lua_type(L, 2) == LUA_TTABLE)
				lua_pushvalue(L, 2);
			else
				lua_newtable(L);
			lua_call(L, 1, 0);
			return 0;
		}
	}
	if (lua_type(L, 2) == LUA_TTABLE)
		luaL_error(L, "it is given opts, but its file returns no table with a setup function to take them");
	return 0;
}

// An error's text as one line that a terminal can be sent: what is no text becomes a
// space, and a long one is cut.
tl::small_string one_line(std::string_view text) {
	constexpr std::size_t kMost = 400;
	tl::small_string out;
	bool space = false;
	for (std::size_t i = 0; i < text.size(); ++i) {
		const auto byte = static_cast<unsigned char>(text[i]);
		const bool c1 = byte == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) < 0xA0;
		if (byte <= ' ' || byte == 0x7F || c1) {
			space = !out.empty();
			i += c1 ? 1 : 0;
			continue;
		}
		if (space)
			out.push_back(' ');
		space = false;
		out.push_back(text[i]);
	}
	if (out.size() > kMost) {
		std::size_t end = kMost;
		while (end != 0 && (static_cast<unsigned char>(out[end]) & 0xC0) == 0x80)
			--end;
		out.resize(end);
		out.append("...");
	}
	return out;
}

std::uint32_t key_named(std::string_view name) {
	std::uint32_t code = 0;
	(void)lesh_key_lookup(name.data(), name.size(), &code);
	return code;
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
	if (journal* const j = tasks.attached_journal(); j != nullptr && j->reload() != nullptr)
		++j->reload()->warnings;
	if (binding_host* const host = tasks.host(); host != nullptr)
		host->before_report();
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

int lazy::add(lua_State* L, std::string_view module, const parts& in) noexcept {
	const no_raise phase_two;
	// Every type checked by the prelude and the binding.
	lesh_shell* const shell = shell_handle(_owner);
	lesh_registry* const registry = _tasks.registry();

	// A RELOAD (#277) KEEPS THE SPEC IT FINDS. A module an earlier load
	// declared is required once, as `require` caches it: loaded, a new
	// placeholder would only shadow what it bound; waiting, the first spec's
	// placeholders already wait for it. Either way the reload leaves it be.
	journal* const j = _tasks.reload_journal();
	journal* const reload = j != nullptr ? j->reload() : nullptr;
	if (reload != nullptr && in.name.empty())
		for (const tl::unique<spec>& older : _specs)
			if (!older->gone && older->load != reload->generation()
			    && std::string_view{older->module} == module) {
				// An event that a failed load had stopped waits again.
				if (older->at == spec::phase::waiting)
					for (const tl::unique<event_trigger>& e : older->events)
						if (!e->subscribed)
							wait_for(shell, *e, j);
				return 0;
			}

	auto made = tl::make_unique<spec>();
	spec& s = *made;
	s.self = this;
	s.load = reload != nullptr ? reload->generation() : _tasks.config_load();
	s.module.assign(module);
	s.name.assign(in.name);
	// Its undo runs LAST, after every placeholder it made has been taken back.
	if (j != nullptr)
		j->undo([this, gone = &s] { erase(gone); });
	s.file.assign(in.file);
	s.line = in.line;
	if (in.opts != 0 && lua_type(L, in.opts) == LUA_TTABLE) {
		// The user's own table, and no copy: `setup` gets that one.
		lua_pushvalue(L, in.opts);
		s.opts_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	const auto where = _owner.shell().make_origin(s.file, s.line);
	s.origin = (std::uint64_t{where.file} << 32) | where.line;

	// COMMANDS FIRST: the one refusal that raises, and nothing is registered
	// when it does.
	const auto commands = static_cast<int>(lua_objlen(L, in.commands));
	for (int i = 1; i <= commands; ++i) {
		lua_rawgeti(L, in.commands, i);
		size_t n = 0;
		const char* const name = lua_tolstring(L, -1, &n);
		auto c = tl::make_unique<command_trigger>();
		c->owner = &s;
		c->name.assign(name, n);
		if (j != nullptr)
			remember_builtin(*j, shell, c->name, c.get());
		if (lesh_builtin_lookup(shell, c->name.data(), c->name.size(), &c->previous_fn,
		                        &c->previous_userdata) != LESH_OK)
			c->previous_fn = nullptr;
		const int32_t rc = lesh_builtin_register(shell, c->name.data(), c->name.size(), &on_command,
		                                         c.get());
		if (rc != LESH_OK) {
			for (std::size_t done = s.commands.size(); done-- != 0;)
				put_back(shell, *s.commands[done]);
			luaL_unref(L, LUA_REGISTRYINDEX, s.opts_ref);
			lua_pop(L, 1);
			return i;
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
	const auto total = static_cast<int>(lua_objlen(L, in.keys));
	for (int at = 1, label = 1; at + 1 <= total; ++label) {
		lua_rawgeti(L, in.keys, at);
		lua_rawgeti(L, in.keys, at + 1);
		const auto map = static_cast<std::uint32_t>(lua_tointeger(L, -2));
		const auto n = static_cast<int>(lua_tointeger(L, -1));
		lua_pop(L, 2);
		auto k = tl::make_unique<key_trigger>();
		k->owner = &s;
		k->map = map;
		if (in.labels != 0) {
			lua_rawgeti(L, in.labels, label);
			if (const char* const text = lua_tostring(L, -1); text != nullptr)
				k->label.assign(text);
			lua_pop(L, 1);
		}
		for (int one = 0; one < n; ++one) {
			lua_rawgeti(L, in.keys, at + 2 + one);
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
			std::uint32_t id = 0;
			remember_action(*j, registry, k->placeholder, k.get());
			if (lesh_action_register(registry, k->placeholder.c_str(), &on_key, k.get()) != LESH_OK)
				continue;
			(void)lesh_action_id(registry, k->placeholder.data(), k->placeholder.size(), &id);
			remember_key(*j, registry, map, k->codes.data(), k->codes.size(), id);
		} else if (lesh_action_register(registry, k->placeholder.c_str(), &on_key, k.get()) != LESH_OK) {
			continue;
		}
		k->bound = bind_codes(registry, map, k->codes, k->placeholder, s.origin);
		if (k->bound)
			s.keys.push_back(std::move(k));
		else  // #313: the action must not outlive the trigger it points at
			(void)lesh_action_unregister(registry, k->placeholder.c_str());
	}

	// EVENTS.
	const auto events = static_cast<int>(lua_objlen(L, in.events));
	for (int i = 1; i <= events; ++i) {
		lua_rawgeti(L, in.events, i);
		auto e = tl::make_unique<event_trigger>();
		e->event = static_cast<std::uint32_t>(lua_tointeger(L, -1));
		lua_pop(L, 1);
		e->owner = &s;
		if (wait_for(shell, *e, j))
			s.events.push_back(std::move(e));
	}
	_specs.push_back(std::move(made));
	return 0;
}

// The event's subscription, which `j`, when there is one, takes off again.
bool lazy::wait_for(lesh_shell* shell, event_trigger& e, journal* j) {
	if (lesh_hook_add(shell, e.event, &on_event, &e, &e.id) != LESH_OK)
		return false;
	e.subscribed = true;
	if (j != nullptr)
		j->undo([shell, at = &e] { unsubscribe(shell, *at); });
	return true;
}

void lazy::unsubscribe(lesh_shell* shell, event_trigger& e) {
	if (e.subscribed)
		(void)lesh_hook_remove(shell, e.id);
	e.subscribed = false;
}

void lazy::load(spec& s) {
	if (s.at != spec::phase::waiting || s.gone)
		return;
	s.at = spec::phase::loading;
	lesh_shell* const shell = shell_handle(_owner);
	if (_lane == nullptr) {
		_lane = lua_newthread(_L);
		_lane_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
	lua_State* const L = _lane;
	const int base = lua_gettop(L);
	(void)lua_checkstack(L, 12);
	// THE LOAD'S OWN JOURNAL (#540). In a reload (#315, #312) - a plugin of `start =
	// true`, or a trigger that `lesh.cmd` fired - a load that succeeds is the reload's
	// to keep or undo.
	journal* const outer = _tasks.attached_journal();
	journal j{outer};
	// The oldest step runs last: the placeholders are in their tables again by then,
	// and wait.
	j.undo([at = &s] {
		at->at = spec::phase::waiting;
		for (const tl::unique<key_trigger>& k : at->keys) {
			k->bound = true;
			k->restored = false;
		}
		for (const tl::unique<command_trigger>& c : at->commands)
			c->registered = true;
	});
	// Until the load is over an event that comes finds it `loading`.
	for (const tl::unique<event_trigger>& e : s.events)
		j.done([shell, at = e.get()] { unsubscribe(shell, *at); });

	// WHAT `package.loaded` HAD (#540): what a failed load required goes with it, or
	// the next one would find a library whose hooks were undone. Raw, here and in the
	// undo (#361): neither is under a pcall, and the table is the user's to give a
	// metatable.
	lua_newtable(L);
	raw_get_field(L, LUA_REGISTRYINDEX, "_LOADED");
	for (lua_pushnil(L); lua_next(L, -2) != 0; lua_pop(L, 1))
		if (lua_type(L, -2) == LUA_TSTRING) {
			lua_pushvalue(L, -2);
			lua_pushboolean(L, 1);
			lua_rawset(L, -6);
		}
	lua_pop(L, 1);
	_loaded_before.push_back(luaL_ref(L, LUA_REGISTRYINDEX));

	const std::size_t mark = _callbacks.begin_load();
	_tasks.set_journal(&j);
	s.keys_before.clear();
	s.keys_after.clear();
	const check_counts* const counts = _tasks.check();
	const std::size_t shell_code = counts != nullptr ? counts->commands + counts->sources : 0;
	tl::vector<key_bindings::key_before>* const outer_log = _tasks.set_key_log(s.own() ? &s.keys_before : nullptr);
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
	lua_rawgeti(L, LUA_REGISTRYINDEX, s.opts_ref);  // nil for LUA_NOREF
	bool ok = false;
	{
		// A config entry, so scope 0 (#313): a job the module starts at load
		// is config time's, not the hook's or builtin's that happened to need
		// the module first, and must not stop when that call returns.
		const entered in{_tasks, entry::config};
		ok = protected_call(L, 2, 0) == 0;
	}
	_owner.load_over();
	_tasks.set_config_load(outer_load);
	(void)_tasks.set_key_log(outer_log);
	// Detached: what the steps below write is nobody's to undo, or `j`'s by name.
	_tasks.set_journal(nullptr);

	tl::small_string text;
	if (!ok) {
		size_t length = 0;
		const char* const message = lua_tolstring(L, -1, &length);
		text = one_line(message != nullptr ? std::string_view{message, length} : "(error object is not a string)");
		// `require` says where it looked, in a line for each place.
		if (s.own() && text.starts_with("module '" + s.module + "' not found:"))
			text = "there is no file " + _owner.where().config + "/lua/plugins/" + s.name + ".lua";
	}
	lua_settop(L, base);

	// The modules that are new.
	s.modules.clear();
	lua_rawgeti(L, LUA_REGISTRYINDEX, _loaded_before.back());
	raw_get_field(L, LUA_REGISTRYINDEX, "_LOADED");
	for (lua_pushnil(L); lua_next(L, -2) != 0; lua_pop(L, 1)) {
		if (lua_type(L, -2) != LUA_TSTRING)
			continue;
		lua_pushvalue(L, -2);
		lua_rawget(L, -5);
		if (lua_isnil(L, -1)) {
			size_t length = 0;
			const char* const name = lua_tolstring(L, -3, &length);
			s.modules.emplace_back(std::string_view{name, length});
		}
		lua_pop(L, 1);
	}
	lua_settop(L, base);
	luaL_unref(L, LUA_REGISTRYINDEX, _loaded_before.back());
	_loaded_before.pop_back();
	j.undo([this, names = s.modules] { forget_modules(names); });

	s.shell_code = counts != nullptr && counts->commands + counts->sources != shell_code;
	s.failed = !ok;
	if (ok) {
		s.at = spec::phase::loaded;
		// A load around this one keeps these if it fails itself.
		if (!_loaded_before.empty()) {
			lua_rawgeti(L, LUA_REGISTRYINDEX, _loaded_before.back());
			for (const tl::small_string& name : s.modules) {
				lua_pushboolean(L, 1);
				raw_set_field(L, -2, name.c_str());
			}
			lua_settop(L, base);
		}
		for (const key_bindings::key_before& one : s.keys_before)
			s.keys_after.push_back(_tasks.key_now(one.map, one.codes.data(), one.codes.size()));
		settle(s, j);
		j.commit();
	} else {
		j.rollback();
		s.modules.clear();
		s.keys_before.clear();
	}
	_callbacks.end_load(mark);
	_tasks.set_journal(outer);
	if (outer == nullptr)
		_tasks.forget_touches();
	if (!ok)
		say(s, text);
}

// `lesh: ` and which of the config's lines asked for it, as nobody sees the load.
void lazy::say(const spec& s, std::string_view what) {
	tl::small_string text;
	if (s.own())
		text = "plugin '" + s.name + "' (" + s.file + ":" + tl::decimal{s.line}.view() + "): ";
	else
		text = "lazy module '" + s.module + "': ";
	text.append(what);
	report(_owner, _tasks, text);
}

void lazy::forget_modules(const tl::vector<tl::small_string>& names) {
	if (_lane == nullptr)
		return;
	raw_get_field(_lane, LUA_REGISTRYINDEX, "_LOADED");
	for (const tl::small_string& name : names) {
		lua_pushnil(_lane);
		raw_set_field(_lane, -2, name.c_str());
	}
	lua_pop(_lane, 1);
}

// The placeholders that are still there after a load that went well. `j` has them
// back if the reload around it fails.
void lazy::settle(spec& s, journal& j) {
	lesh_registry* const registry = _tasks.registry();
	for (const tl::unique<key_trigger>& k : s.keys) {
		if (!k->bound || registry == nullptr)
			continue;
		k->bound = false;
		// STILL THE PLACEHOLDER: the module did not bind it, so what it ran
		// before comes back.
		if (bound_to(registry, k->map, k->codes) == k->placeholder) {
			remember_key(j, registry, k->map, k->codes.data(), k->codes.size(), 0);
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
		if (still_ours(shell, c->name, c.get()))
			remember_builtin(j, shell, c->name, nullptr);
		put_back(shell, *c);
		// A spec the lazy line declared (#422) stays only for a Lua builtin.
		if (!_callbacks.has_builtin(c->name))
			forget_spec(c->name, j);
	}
}

void lazy::forget_spec(std::string_view command, journal& j) {
	if (_callbacks.providers() == nullptr)
		return;
	journal* const was = _tasks.attached_journal();
	_tasks.set_journal(j.reload());
	_callbacks.providers()->set_builtin_spec(_L, command, 0, {}, builtin_spec_lazy, {}, 0);
	_tasks.set_journal(was);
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
		if (!_specs[i]->failed)
			load(*_specs[i]);
}

void lazy::start_plugins() noexcept {
	const no_raise phase_two;
	for (std::size_t i = 0; i < _specs.size(); ++i)
		if (_specs[i]->start && !_specs[i]->failed)
			load(*_specs[i]);
}

bool lazy::add_plugins(lua_State* L, int list, std::string_view file, std::uint32_t line,
                       tl::small_string& why) noexcept {
	const no_raise phase_two;
	const auto text = [L](int at) {
		size_t length = 0;
		const char* const bytes = lua_tolstring(L, at, &length);
		return std::string_view{bytes != nullptr ? bytes : "", length};
	};
	// ALL OR NONE: a refusal takes back those before it.
	journal* const outer = _tasks.attached_journal();
	journal j{outer};
	_tasks.set_journal(&j);
	const auto count = static_cast<int>(lua_objlen(L, list));
	for (int at = 1; at <= count && why.empty(); ++at) {
		const int base = lua_gettop(L);
		lua_rawgeti(L, list, at);
		for (int field = 1; field <= 8; ++field)
			lua_rawgeti(L, base + 1, field);
		const auto part = [base](int field) { return base + 1 + field; };
		const tl::small_string name{text(part(1))};
		for (const tl::unique<spec>& other : _specs) {
			if (!other->own() || other->gone)
				continue;
			if (other->name == name) {
				why = name + ": is already a plugin (" + other->file + ":" + tl::decimal{other->line}.view() + ")";
				break;
			}
			// TWO THAT WAIT FOR ONE KEY OR COMMAND: a Lua table has no order that could
			// say which is the later one.
			const auto both = [&](std::string_view what, std::string_view which) {
				const bool first = std::string_view{other->name} < std::string_view{name};
				why = tl::small_string{what} + " '" + which + "' is given to both '" + (first ? other->name : name)
				      + "' and '" + (first ? name : other->name) + "'";
			};
			const auto codes = static_cast<int>(lua_objlen(L, part(2)));
			for (int k = 1, label = 1; k + 1 <= codes && why.empty(); ++label) {
				lua_rawgeti(L, part(2), k);
				lua_rawgeti(L, part(2), k + 1);
				const auto map = static_cast<std::uint32_t>(lua_tointeger(L, -2));
				const auto n = static_cast<int>(lua_tointeger(L, -1));
				lua_pop(L, 2);
				tl::vector<std::uint32_t> key;
				for (int one = 0; one < n; ++one) {
					lua_rawgeti(L, part(2), k + 2 + one);
					key.push_back(static_cast<std::uint32_t>(lua_tonumber(L, -1)));
					lua_pop(L, 1);
				}
				k += 2 + n;
				for (const tl::unique<key_trigger>& theirs : other->keys)
					if (theirs->map == map && std::ranges::equal(theirs->codes, key)) {
						lua_rawgeti(L, part(8), label);
						both("the key", text(-1));
						lua_pop(L, 1);
						break;
					}
			}
			const auto commands = static_cast<int>(lua_objlen(L, part(3)));
			for (int c = 1; c <= commands && why.empty(); ++c) {
				lua_rawgeti(L, part(3), c);
				for (const tl::unique<command_trigger>& theirs : other->commands)
					if (theirs->name == text(-1)) {
						both("the command", text(-1));
						break;
					}
				lua_pop(L, 1);
			}
			if (!why.empty())
				break;
		}
		if (why.empty()) {
			const parts in{.keys = part(2), .commands = part(3), .events = part(4), .opts = part(5),
			               .labels = part(8), .name = name, .file = file, .line = line};
			if (const int refused = add(L, "plugins." + name, in); refused != 0) {
				lua_rawgeti(L, part(3), refused);
				why = name + ": " + text(-1) + ": is a shell builtin and cannot be replaced";
			} else {
				spec& made = *_specs.back();
				made.start = lua_toboolean(L, part(6)) != 0;
				made.when.assign(text(part(7)));
			}
		}
		lua_settop(L, base);
	}
	_tasks.set_journal(nullptr);
	if (why.empty())
		j.commit();
	else
		j.rollback();
	_tasks.set_journal(outer);
	if (outer == nullptr)
		_tasks.forget_touches();
	return why.empty();
}

// --- a reload (#540) -----------------------------------------------------------------

void lazy::erase(const spec* gone) {
	for (auto it = _specs.begin(); it != _specs.end(); ++it) {
		if (it->get() != gone)
			continue;
		// Another's placeholder for the same key or command would give it back.
		for (const tl::unique<spec>& other : _specs) {
			for (const tl::unique<command_trigger>& theirs : other->commands)
				for (const tl::unique<command_trigger>& ours : gone->commands)
					if (theirs->previous_userdata == ours.get()) {
						theirs->previous_fn = ours->previous_fn;
						theirs->previous_userdata = ours->previous_userdata;
					}
			for (const tl::unique<key_trigger>& theirs : other->keys)
				for (const tl::unique<key_trigger>& ours : gone->keys)
					if (theirs->previous == ours->placeholder)
						theirs->previous = ours->previous;
		}
		for (const tl::unique<event_trigger>& e : gone->events)
			unsubscribe(shell_handle(_owner), *e);
		luaL_unref(_L, LUA_REGISTRYINDEX, gone->opts_ref);
		_specs.erase(it);
		return;
	}
}

void lazy::take_back(journal& j) noexcept {
	const no_raise phase_two;
	lesh_registry* const registry = _tasks.registry();
	lesh_shell* const shell = shell_handle(_owner);
	for (std::size_t i = 0; i < _specs.size(); ++i) {
		spec& s = *_specs[i];
		if (!s.own() || s.gone)
			continue;
		if (s.at == spec::phase::loaded) {
			// WHAT ITS FILE MADE, by the file every registration keeps: also what its
			// functions made later. Its aliases, options and variables stay, as init.lua's
			// do.
			const tl::small_string file = "lua/plugins/" + s.name + ".lua";
			const tl::small_string folder = "lua/plugins/" + s.name + "/";
			_callbacks.remove_from(file, folder);
			if (_callbacks.providers() != nullptr)
				_callbacks.providers()->remove_from(file, folder);
			if (reactors* const own = _tasks.lua_reactors(); own != nullptr)
				own->remove_from(file, folder);
			_owner.shell_timers()->stop_from(file, folder);
			for (std::size_t at = s.keys_before.size(); registry != nullptr && at-- != 0;) {
				key_bindings::key_before& was = s.keys_before[at];
				const key_bindings::key_before& after = s.keys_after[at];
				const key_bindings::key_before now = _tasks.key_now(was.map, was.codes.data(), was.codes.size());
				if (now.action != after.action || now.origin != after.origin)
					continue;
				// Twice in one load: the first one knows what there was before.
				bool earlier = false;
				for (std::size_t k = 0; k < at && !earlier; ++k)
					earlier = s.keys_before[k].map == was.map && std::ranges::equal(s.keys_before[k].codes, was.codes);
				if (earlier)
					continue;
				tl::small_string action = was.action;
				std::uint64_t origin = was.origin;
				for (const tl::unique<key_trigger>& k : s.keys)
					if (k->placeholder == action) {
						action = k->previous;
						origin = 0;
					}
				remember_key(j, registry, was.map, was.codes.data(), was.codes.size(), 0);
				// Unbound first, or 0 would keep the origin that is there.
				(void)bind_codes(registry, was.map, was.codes, {}, 0);
				(void)bind_codes(registry, was.map, was.codes, action, origin);
			}
			_tasks.remove_actions_of(j, file, folder);
			tl::vector<tl::small_string> read;
			for (const tl::small_string& name : s.modules)
				if (name == s.module || std::string_view{name}.starts_with(s.module + "."))
					read.push_back(name);
			raw_get_field(_L, LUA_REGISTRYINDEX, "_LOADED");
			for (const tl::small_string& name : read) {
				raw_get_field(_L, -1, name.c_str());
				const int value = luaL_ref(_L, LUA_REGISTRYINDEX);
				j.add(
					[L = _L, name, value](bool) {
						raw_get_field(L, LUA_REGISTRYINDEX, "_LOADED");
						lua_rawgeti(L, LUA_REGISTRYINDEX, value);
						raw_set_field(L, -2, name.c_str());
						lua_pop(L, 1);
						luaL_unref(L, LUA_REGISTRYINDEX, value);
						return true;
					},
					[L = _L, value] { luaL_unref(L, LUA_REGISTRYINDEX, value); });
			}
			lua_pop(_L, 1);
			forget_modules(read);
		}
		for (const tl::unique<key_trigger>& k : s.keys) {
			if (registry == nullptr)
				break;
			if (bound_to(registry, k->map, k->codes) == k->placeholder) {
				remember_key(j, registry, k->map, k->codes.data(), k->codes.size(), 0);
				(void)bind_codes(registry, k->map, k->codes, k->previous, 0);
			}
			remember_action(j, registry, k->placeholder, nullptr);
			(void)lesh_action_unregister(registry, k->placeholder.c_str());
		}
		for (const tl::unique<command_trigger>& c : s.commands)
			if (still_ours(shell, c->name, c.get())) {
				remember_builtin(j, shell, c->name, nullptr);
				put_back(shell, *c);
				if (!_callbacks.has_builtin(c->name))
					forget_spec(c->name, j);
			}
		s.gone = true;
		j.add(
			[at = &s](bool) {
				at->gone = false;
				return true;
			},
			[this, at = &s] { erase(at); });
	}
}

// --- what `leshper` shows -------------------------------------------------------------

void lazy::warn_unused() {
	for (const tl::unique<spec>& s : _specs) {
		if (s->at != spec::phase::loaded || !s->own() || s->shell_code)
			continue;
		for (const tl::unique<key_trigger>& k : s->keys)
			if (k->restored)
				say(*s, "did not bind the key " + k->label + " that it waits for");
		for (const tl::unique<command_trigger>& c : s->commands)
			if (!_callbacks.has_builtin(c->name))
				say(*s, "did not make the command " + c->name + " that it waits for");
	}
}

namespace {

constexpr std::string_view kStates[] = {"waits", "loads", "loaded", "failed"};

} // namespace

void lazy::list_plugins(tl::small_string& out) const {
	tl::vector<const spec*> own;
	std::size_t width = 0;
	for (const tl::unique<spec>& s : _specs)
		if (s->own() && !s->gone) {
			own.push_back(s.get());
			width = std::max(width, s->name.size());
		}
	std::ranges::sort(own, {}, [](const spec* s) { return std::string_view{s->name}; });
	for (const spec* const s : own) {
		out.append("  ").append(s->name);
		out.append(width - s->name.size() + 2, ' ');
		const std::string_view state = kStates[s->failed ? 3 : static_cast<std::size_t>(s->at)];
		out.append(state);
		out.append(8 - state.size(), ' ');
		out.append(s->when).push_back('\n');
	}
}

bool lazy::describe_plugin(std::string_view name, tl::small_string& out) const {
	for (const tl::unique<spec>& s : _specs) {
		if (!s->own() || s->gone || s->name != name)
			continue;
		out.append(kStates[s->failed ? 3 : static_cast<std::size_t>(s->at)]).append(": ").append(s->when);
		out.append("\nnamed at ").append(s->file).append(":").append(tl::decimal{s->line}.view());
		tl::small_string path = _owner.where().config + "/lua/plugins/" + s->name;
		tl::small_string file = path + ".lua";
		if (::access(file.c_str(), R_OK) != 0 && ::access((path + "/init.lua").c_str(), R_OK) == 0)
			file = path + "/init.lua";
		out.append("\nfile     ").append(file);
		if (::access(file.c_str(), R_OK) != 0)
			out.append(errno == ENOENT || errno == ENOTDIR ? " (it is not there)" : " (it cannot be read)");
		out.push_back('\n');
		return true;
	}
	return false;
}

void lazy::plugin_names(tl::vector<tl::small_string>& names,
                        tl::vector<tl::small_string>& details) const {
	for (const tl::unique<spec>& s : _specs)
		if (s->own() && !s->gone) {
			names.push_back(s->name);
			details.push_back(s->when);
		}
}

// A KEY WITHOUT WHICH THE USER IS LOCKED OUT of his prompt while the file is broken:
// Enter, Ctrl-J, Ctrl-C, Ctrl-D, Backspace, Ctrl-H and whatever types a character. As the first
// of several keys it is none, for then it does nothing alone either.
bool lazy::locks_out(const key_trigger& k) const {
	if (k.codes.size() != 1)
		return false;
	const std::uint32_t code = k.codes[0];
	const std::uint32_t value = code & LESH_KEY_VALUE_MASK;
	if ((code & (LESH_KEY_ALT | LESH_KEY_SUPER)) != 0)
		return false;
	if ((code & LESH_KEY_CTRL) != 0)
		return value == 'c' || value == 'd' || value == 'h' || value == 'j' || value == 'm';
	return (value >= ' ' && value < LESH_KEY_NAMED_BASE) || value >= LESH_KEY_CLASS_BASE || code == key_named("enter")
	       || code == key_named("backspace") || code == key_named("bs_key");
}

std::int32_t lazy::on_key(lesh_editor* editor, const lesh_invocation* how, void* trigger) {
	auto& k = *static_cast<key_trigger*>(trigger);
	spec& s = *k.owner;
	lazy& self = *s.self;
	lesh_registry* const registry = self._tasks.registry();
	self.load(s);
	if (registry == nullptr)
		return LESH_OK;
	if (s.at == spec::phase::waiting) {
		if (!self.locks_out(k))
			return LESH_OK;
		// A character that no keymap binds is typed.
		tl::small_string before = k.previous;
		for (const std::string_view map : {"emacs", "vi_insert"}) {
			std::uint32_t id = 0;
			if (before.empty() && how != nullptr && how->keys_length != 0
			    && static_cast<unsigned char>(how->keys[0]) >= ' '
			    && lesh_keymap_id(registry, map.data(), map.size(), &id) == LESH_OK && id == k.map)
				before = "self_insert";
		}
		return before.empty() ? LESH_OK : lesh_action_invoke(editor, before.c_str(), how);
	}
	// THE KEY RUNS: what the module bound it to, or what it ran before.
	const tl::small_string target = bound_to(registry, k.map, k.codes);
	if (target.empty() || target == k.placeholder)
		return LESH_OK;
	if (k.restored && s.at == spec::phase::loaded) {
		if (s.own()) {
			self.say(s, "did not bind the key " + k.label + " that it waits for");
		} else {
			const tl::small_string text = "lazy module '" + s.module + "' (" + s.file + ":"
			                              + tl::decimal{s.line}.view() + ") did not bind the key it waited for";
			report(self._owner, self._tasks, text);
		}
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
	if (s.at == spec::phase::waiting)
		return 1;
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
	if (event == nullptr || s.at != spec::phase::waiting || s.gone)
		return;
	const std::size_t mark = self._callbacks.hook_mark();
	self.load(s);
	if (s.at == spec::phase::waiting) {
		unsubscribe(shell_handle(self._owner), e);
		return;
	}
	// THE EVENT THAT LOADED IT reaches the handlers the module subscribed.
	self._callbacks.deliver_since(mark, *event);
}

} // namespace lesh::lua
