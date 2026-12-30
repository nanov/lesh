#pragma once

// Hooks, Lua builtins and prompt modules (#260, ADR-0013): the Lua functions
// the SHELL calls - at an event site, from the command search, from a prompt
// render - as opposed to the ones a key calls (key_bindings.h).
//
// THROUGH THE ABI, LIKE EVERYTHING ELSE. A hook is a `lesh_hook_add`
// subscription, a builtin a `lesh_builtin_register` row, a module a
// `lesh_prompt_module_register` module; each carries a record of this class's
// as its userdata, and the record holds the Lua function's registry reference
// and its provenance (file:line). The shell decides when to call; this class
// only turns the call into a Lua one.
//
// ONE LUA THREAD, THE COMMAND LANE'S. Every call here runs on `_lane`, a thread
// made once from the main state: a hook and a builtin run where commands run -
// the execution fiber in fiber mode, the host's stack inline, before the loop
// and after it - and a module runs where the prompt renders, which is the same
// lane. A call nested inside another (a builtin run by `lesh.cmd` inside a
// hook) stacks on the same thread above it, as any Lua call does; nothing here
// clears the thread's stack, only what it pushed.
//
// WARM, NOTHING IS ALLOCATED ON LESH'S SIDE. Each hook owns one event table,
// made at subscription with every field it will carry and refreshed in place
// before each call; each module owns one context table the same way; a
// builtin's argv table is one per nesting depth, reused. What the Lua function
// itself allocates is the user's.
//
// ERRORS. A hook's or a module's error is printed once, as `lesh: <message>`,
// then counted; the hook stays subscribed and the module renders empty. A
// builtin's error is printed every time - the user ran it - and its status is 1.

#include "ui/prompt/abi.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <string_view>

struct lua_State;
typedef struct lesh_shell lesh_shell;
typedef struct lesh_hook_event lesh_hook_event;
typedef struct lesh_builtin_context lesh_builtin_context;

namespace lesh::lua {

class jobs;
class key_bindings;
class journal;
class completion_providers;

// The prompt verbs this binding calls, handed in by the host that links them
// (`lesh_lua` sits below `lesh_ui`, which defines them). Null until a host with
// a prompt engine attaches one; every prompt function then answers "notfound".
struct prompt_abi {
	decltype(&lesh_prompt_module_register) module_register;
	decltype(&lesh_prompt_write) write;
	decltype(&lesh_prompt_arg) arg;
	decltype(&lesh_prompt_last_status) last_status;
	decltype(&lesh_prompt_set_surfaces) set_surfaces;
	// A reload's undo (#277). Null in a host that does not reload - every
	// unit test that does not ask - and then a reload cannot put a prompt back.
	decltype(&lesh_prompt_save_surface) save_surface = nullptr;
	decltype(&lesh_prompt_save_module) save_module = nullptr;
	decltype(&lesh_prompt_restore) restore = nullptr;
	decltype(&lesh_prompt_discard) discard = nullptr;
	// For a did-you-mean (#449). Null: none is given.
	decltype(&lesh_prompt_module_name) module_name = nullptr;
	// `lesh.prompt.preset`'s (#514); null means no theme is shipped.
	decltype(&lesh_prompt_theme) theme = nullptr;
	decltype(&lesh_prompt_note_theme) note_theme = nullptr;
};

class callbacks {
public:
	callbacks(lua_State* L, lesh_shell* shell, key_bindings& tasks) noexcept;
	~callbacks();

	callbacks(const callbacks&) = delete;
	callbacks& operator=(const callbacks&) = delete;

	void set_prompt(const prompt_abi* verbs, lesh_registry* registry) noexcept {
		_prompt = verbs;
		_registry = registry;
	}
	[[nodiscard]] const prompt_abi* prompt() const noexcept { return _prompt; }
	[[nodiscard]] lesh_registry* registry() const noexcept { return _registry; }
	// The jobs a hook or a builtin starts are scoped to its call (#261).
	void set_jobs(jobs* owner) noexcept { _jobs = owner; }
	// `lesh.complete.provider`'s records (#308), reached by the api verbs
	// through here. Borrowed; the runtime owns them.
	void set_providers(completion_providers* owner) noexcept { _providers = owner; }
	[[nodiscard]] completion_providers* providers() const noexcept { return _providers; }

	// A RELOAD (#277, reload.h). `begin_reload` marks the hooks that predate
	// it: one of them removed while the reload runs is parked rather than
	// removed, so a rollback can put it back with its id. `replace_by_origin`,
	// on a commit, removes each hook from before the mark that has a newer
	// one of the same event and file:line - the same line run again.
	void begin_reload() noexcept { _reload_mark = _next_seq; }
	void replace_by_origin();
	// A LOAD (#540) parks what it takes off as well. Answers the mark to put back.
	[[nodiscard]] std::size_t begin_load() noexcept {
		const std::size_t was = _reload_mark;
		_reload_mark = _next_seq;
		return was;
	}
	void end_load(std::size_t was) noexcept {
		_reload_mark = was;
		compact_hooks();
	}
	// Takes off the hooks and builtins that `file` or a file below `folder` made (#540).
	void remove_from(std::string_view file, std::string_view folder);
	void replace_by_origin_cancel() {
		_reload_mark = 0;
		compact_hooks();
	}

	// `lesh.prompt.set`'s layout block and the char slots' text (#284): reused
	// by every set, grown only past their high-water marks.
	[[nodiscard]] tl::vector<lesh_prompt_segment>& prompt_layout() noexcept { return _layout; }
	[[nodiscard]] tl::small_string& prompt_text() noexcept { return _layout_text; }

	// `lesh.api.hook_add(event, fn, file, line)`: subscribes the function at
	// `fn_index`. LESH_OK with `id_out` set, or the verb's status.
	std::int32_t add_hook(lua_State* L, std::uint32_t event, int fn_index, std::string_view file,
	                      std::uint32_t line, std::uint64_t& id_out) noexcept;
	// `lesh.api.hook_remove(id)`. LESH_ERR_NOTFOUND when it is not subscribed.
	std::int32_t remove_hook(std::uint64_t id);
	// `lesh.api.hook_list()` (#277): pushes `{ { event, file, line, errors }, ...
	// }`, the subscribed hooks in subscription order.
	void push_hook_list(lua_State* L) const;

	// For `lesh.lazy` (#277): a mark in the subscription order, and `event`
	// delivered to the live hooks for it that subscribed after `mark` - the
	// ones a module subscribed while the event that loaded it was being
	// dispatched, which the shell calls only from the next event.
	[[nodiscard]] std::size_t hook_mark() const noexcept { return _next_seq; }
	void deliver_since(std::size_t mark, const lesh_hook_event& event);
	// Whether a Lua builtin of that name is registered.
	[[nodiscard]] bool has_builtin(std::string_view name) const noexcept;
	// The running Lua builtin's context (#433), or null outside one:
	// `lesh.in_subshell()` reads it.
	[[nodiscard]] const lesh_builtin_context* builtin_context() const noexcept { return _context; }

	// `lesh.api.builtin_register(name, fn, file, line, spec, usage, flags)`.
	// `generation` names this registration for the handle (#316): a later one
	// of the name moves it. `spec_index` the builtin's spec table (#422), 0 for
	// none; `usage` and `flags` (`builtin_spec_*`) go with it.
	std::int32_t add_builtin(lua_State* L, std::string_view name, int fn_index,
	                         std::string_view file, std::uint32_t line,
	                         std::uint32_t& generation, int spec_index = 0,
	                         std::string_view usage = {}, std::uint8_t flags = 0) noexcept;

	// THE SPEC'S GATE (#422), before a Lua builtin runs - its own trampoline's
	// and a `lesh.lazy` placeholder's, which answers without loading its module:
	// `--help` is written to fd 1 and answers 0, a word the spec refuses is
	// reported on fd 2 and answers 2. -1: run it. A builtin with no spec pays
	// one load.
	std::int32_t spec_gate(const lesh_builtin_context* ctx, char** argv);
	// `help NAME`'s writer for a Lua builtin (`lesh_builtin_set_help`): the
	// spec's help, or LESH_ERR_NOTFOUND for a builtin with none.
	static std::int32_t on_help(const lesh_builtin_context* ctx, const char* name, std::size_t name_len,
	                            void* self);
	// A builtin handle's `close` (#316): unregisters `name` if `generation` is
	// still its registration, so a shipped builtin it replaced comes back.
	// LESH_ERR_NOTFOUND otherwise, having changed nothing.
	std::int32_t remove_builtin(std::string_view name, std::uint32_t generation) noexcept;
	// The handles' `alive` (#316).
	[[nodiscard]] bool builtin_live(std::string_view name, std::uint32_t generation) const noexcept;
	[[nodiscard]] bool hook_live(std::uint64_t id) const noexcept;

	// `lesh.api.prompt_module_register(name, fn, file, line)`.
	std::int32_t add_module(lua_State* L, std::string_view name, int fn_index,
	                        std::string_view file, std::uint32_t line) noexcept;

	// For tests: how many times hook `id` failed, and how many lines were
	// printed for failures of any kind.
	[[nodiscard]] std::uint64_t hook_errors(std::uint64_t id) const noexcept;
	[[nodiscard]] std::uint64_t module_errors(std::string_view name) const noexcept;
	[[nodiscard]] std::size_t reports() const noexcept { return _reports; }
	// The hook records kept, live or not yet compacted away (#315).
	[[nodiscard]] std::size_t hook_records() const noexcept { return _hooks.size(); }

	struct hook_record;
	struct builtin_record;
	struct module_record;

	// The one trampoline of every Lua builtin, by the name in argv[0]. `self` is
	// the callbacks.
	static std::int32_t on_builtin(const lesh_builtin_context* ctx, char** argv, void* self);

private:
	static void on_event(lesh_shell* shell, const lesh_hook_event* event, void* record);
	static std::int32_t on_render(lesh_prompt_context* context, void* record);

	void report(std::string_view message);
	[[nodiscard]] journal* reload_journal() const noexcept;
	void compact_hooks();
	void report_once(bool& reported, std::uint64_t& errors, lua_State* L);
	void push_argv(char** argv);
	// The parsed view a spec'd builtin's `run` gets as its second argument
	// (#422), refilled in place: false when the spec could not be read again.
	bool push_opts(const char* const* argv);

	lua_State* _L;
	lua_State* _lane = nullptr;
	int _lane_ref = -2;  // LUA_NOREF
	// name -> function, for the builtin trampoline's dispatch on argv[0], and
	// the argv tables by nesting depth.
	int _builtins_ref = -2;
	int _argv_tables_ref = -2;
	// The parsed views by nesting depth (#422): `{ path, options, operands }`.
	int _opts_tables_ref = -2;
	tl::vector<std::uint32_t> _argv_lengths;
	std::uint32_t _builtin_depth = 0;
	// The running Lua builtin's context (#433), null outside one.
	const lesh_builtin_context* _context = nullptr;
	lesh_shell* _shell;
	jobs* _jobs = nullptr;
	completion_providers* _providers = nullptr;
	// Where the current context and a reload's journal are (#277, #316).
	key_bindings* _tasks;
	std::size_t _reload_mark = 0;
	// The next hook record's `seq`, and how deep handlers are running: no
	// record is erased while one is (#315).
	std::size_t _next_seq = 0;
	std::uint32_t _dispatching = 0;
	const prompt_abi* _prompt = nullptr;
	lesh_registry* _registry = nullptr;
	tl::vector<tl::unique<hook_record>> _hooks;
	tl::vector<tl::unique<builtin_record>> _builtins;
	tl::vector<tl::unique<module_record>> _modules;
	// A module's placement argument, copied out; capacity kept so a warm read
	// is free.
	tl::small_string _arg_scratch;
	tl::vector<lesh_prompt_segment> _layout;
	tl::small_string _layout_text;
	std::size_t _reports = 0;
};

} // namespace lesh::lua
