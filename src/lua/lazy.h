#pragma once

// `lesh.lazy{ module, keys, commands, events }` (#277, ADR-0013 "Nothing
// subscribed costs nothing"): a module `require`d on its first trigger rather
// than at config time - lazy.nvim's idea. Until a trigger fires, the module
// costs a placeholder per trigger and no Lua.
//
// A PLACEHOLDER PER TRIGGER, each the shell's own kind of thing, so a trigger
// costs what any other binding of its kind costs and runs no Lua until it fires:
//
//   a key       an action, `lazy_key_<n>`, bound where the key was asked for;
//   a command   an extension builtin (`lesh_builtin_register`) of that name;
//   an event    a hook subscription (`lesh_hook_add`).
//
// THE FIRST TRIGGER LOADS, THEN RUNS - IT DOES NOT MISS. `load` requires the
// module as config code (`lesh.lazy` and the other config-time rules apply
// inside it), and then the trigger is handed on to what the module set up:
//
//   a key       is looked up again in its keymap and the action the module
//               bound to it is invoked with the same invocation, inside the
//               same dispatch (`lesh_action_invoke`: one undo step, the same
//               numeric argument). A module that did not bind the key gets
//               the binding the placeholder replaced back, and that runs.
//   a command   is run again, by its argv, once the placeholder is gone: the
//               module's `lesh.builtin`, a function it defined, or whatever
//               the command search finds.
//   an event    is delivered to the handlers the module subscribed while it
//               loaded, which the shell's dispatch would otherwise start
//               calling only from the next event.
//
// After a load every placeholder of the spec is settled at once, whichever
// trigger fired: hooks removed, a key the module did not bind given its old
// binding back, a command the module did not register unregistered.
//
// A MODULE THAT RAISES WHILE IT LOADS LEAVES NOTHING (#540). Its writes went through a
// journal (reload.h), which is rolled back, `package.loaded` forgets it and what it
// required, and every placeholder waits again: the file can be corrected and the next
// use loads it. The error is one line. What the trigger does then:
//
//   a key       nothing; the line stays as it is. Only a key without which there is no
//               using the prompt (`locks_out`) runs what it ran before.
//   a command   status 1. No program of the name runs in its place.
//   an event    that event waits no more until a reload, or every prompt would say it.
//
// What is not undone: `lesh.cmd`, `lesh.source` and `lesh.run`, jobs and tasks, and
// Lua's own globals.
//
// A PLUGIN OF THE USER'S OWN (#540) is a module below `lua/plugins`, named in
// `lesh.plugins`: `mything = { keys = { "ctrl+t" }, opts = { ... } }`. It differs from
// a `lesh.lazy` in two ways. It may load at startup (`start = true`), and a reload
// starts it afresh: `take_back` removes the hooks, timers, keys, commands, reactors,
// completions and actions that came from its file, and its file is read again.
//
// ON ITS OWN LUA THREAD, made once: a trigger fires from the editor's dispatch
// or the command lane, and `callbacks`' lane may be mid-call under it.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdint>
#include <string_view>
#include "leshtl/heap.h"

struct lua_State;
typedef struct lesh_editor lesh_editor;
typedef struct lesh_invocation lesh_invocation;
typedef struct lesh_shell lesh_shell;
typedef struct lesh_hook_event lesh_hook_event;
typedef struct lesh_builtin_context lesh_builtin_context;

namespace lesh::lua {

class runtime;
class key_bindings;
class callbacks;
class journal;

class lazy {
public:
	lazy(lua_State* L, runtime& owner, key_bindings& tasks, callbacks& shell_callbacks) noexcept;
	~lazy();

	lazy(const lazy&) = delete;
	lazy& operator=(const lazy&) = delete;

	// Where a spec's parts are on the stack: `keys` the flat list
	// `{ map, n, code1..coden, ... }`, `commands` names, `events` event numbers, and
	// `opts` the user's table or nothing.
	struct parts {
		int keys = 0;
		int commands = 0;
		int events = 0;
		int opts = 0;
		// For a plugin of the user's own: what the user wrote for each key, and its name.
		int labels = 0;
		std::string_view name;
		std::string_view file;
		std::uint32_t line = 0;
	};
	// `lesh.api.lazy_register(module, keys, commands, events, file, line, opts)`: all
	// checked by the prelude, and `module` and the key list by the binding
	// (`keys_well_formed`). Phase 2 of the binding (#361): raises nothing. 0, or the
	// 1-based place in `commands` of the first name that is a core builtin's, in which
	// case nothing was registered.
	int add(lua_State* L, std::string_view module, const parts& in) noexcept;

	// `lesh.api.plugins_register(list, file, line)`: the user's own plugins of one
	// `lesh.plugins`, by name, each `{ name, keys, commands, events, opts, start, when,
	// labels }`. All of them, or none and `why` says what is wrong.
	bool add_plugins(lua_State* L, int list, std::string_view file, std::uint32_t line,
	                 tl::small_string& why) noexcept;
	// Loads those that said `start = true` and have not been loaded.
	void start_plugins() noexcept;
	// A reload begins: what the plugins of the last config made and waited for goes, in
	// `j`, so that a config that raises has them back.
	void take_back(journal& j) noexcept;

	// Whether the list at `index` is `{ map, n, code1..coden, ... }` with every
	// count a whole number the list holds (#313).
	static bool keys_well_formed(lua_State* L, int index) noexcept;

	// Loads every module still waiting, as each would load on its trigger.
	// `leshper lua check` calls it so a module's errors show before its first
	// key does.
	void load_all();

	// After `load_all`: a warning for each key and command that a plugin waited for and
	// did not set up. Not of one with a `lesh.cmd`, which a check does not run.
	void warn_unused();

	// `leshper plugins`: a line for each of the user's own, or all about `name`, false
	// when there is none. Only the second looks at the disk.
	void list_plugins(tl::small_string& out) const;
	bool describe_plugin(std::string_view name, tl::small_string& out) const;
	void plugin_names(tl::vector<tl::small_string>& names, tl::vector<tl::small_string>& details) const;

	// How many specs are registered and how many loaded, for tests.
	[[nodiscard]] std::size_t specs() const noexcept { return _specs.size(); }
	[[nodiscard]] std::size_t loaded() const noexcept;
	// The runtime, which `lesh.api`'s verbs reach through here.
	[[nodiscard]] runtime& owner() noexcept { return _owner; }

	struct spec;
	struct key_trigger;
	struct command_trigger;
	struct event_trigger;

private:
	static std::int32_t on_key(lesh_editor* editor, const lesh_invocation* how, void* trigger);
	static std::int32_t on_command(const lesh_builtin_context* ctx, char** argv, void* trigger);
	static void on_event(lesh_shell* shell, const lesh_hook_event* event, void* trigger);

	void load(spec& s);
	void settle(spec& s, journal& j);
	void say(const spec& s, std::string_view what);
	void erase(const spec* gone);
	void forget_spec(std::string_view command, journal& j);
	static bool wait_for(lesh_shell* shell, event_trigger& e, journal* j);
	static void unsubscribe(lesh_shell* shell, event_trigger& e);
	void forget_modules(const tl::vector<tl::small_string>& names);
	[[nodiscard]] bool locks_out(const key_trigger& k) const;
	static void put_back(lesh_shell* shell, command_trigger& c);

	lua_State* _L;
	lua_State* _lane = nullptr;
	int _lane_ref = -2;  // LUA_NOREF
	runtime& _owner;
	key_bindings& _tasks;
	callbacks& _callbacks;
	tl::vector<tl::unique<spec>> _specs;
	std::uint32_t _next_action = 0;
	// The names in `package.loaded` when each load that is running began, innermost
	// last: tables in the registry.
	tl::vector<int> _loaded_before;
};

} // namespace lesh::lua
