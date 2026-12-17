#pragma once

// Lua actions and Lua-bound keys (#259, ADR-0013): the trampoline that runs a
// Lua function as an editor action, the borrowed buffer view it hands Lua, the
// coroutine each binding runs on, and the suspension `lesh.run` makes of it.
//
// A LUA ACTION IS AN ORDINARY ACTION. `lesh.action{}` and a function bound to a
// key both register through `lesh_action_register` - one namespace with the
// built-ins, the `.name` original minted the same way - with `run_action` as
// the function and the action's record as the userdata. Only a key bound to one
// of these enters Lua; a key bound to a named action never does.
//
// EVERY CALL IS A COROUTINE ON THE HOST STACK. A slot holds one Lua thread, one
// buffer view and one request; a call takes an idle slot (warm: no allocation),
// resumes its thread with `(buf, inv)`, and either the function returns - its
// staged edits are committed by the loop as one undo step - or it yields inside
// `lesh.run`. Then the slot WAITS: the action returns, the host takes the
// request (`take_request`), runs the program while the loop goes on reading
// keys, and hands the outcome back (`complete`). The resume is an action too -
// `lua_resume`, dispatched by the host - so the resumed binding has a live
// editor handle, a fresh view and its own undo step.
//
// THE DURATION WARNING. Every resume is timed (two clock reads). A slice that
// held the line past `$LESH_KEY_BLOCK_WARN_MS` (default 100, 0 = off) prints one
// line, once per action per session. A suspended binding is not blocking, so a
// yield ends the slice.

#include "lua/run.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct lua_State;
typedef struct lesh_editor lesh_editor;
typedef struct lesh_registry lesh_registry;
typedef struct lesh_invocation lesh_invocation;

namespace lesh::runtime {
class shell_state;
}

namespace lesh::lua {

// The name of the shell variable the duration warning reads.
// #262 names the settings; this is the one it should adopt or alias.
inline constexpr std::string_view kBlockWarnVariable = "LESH_KEY_BLOCK_WARN_MS";
inline constexpr std::uint64_t kDefaultBlockWarnMs = 100;

// The internal action the host dispatches to resume a binding whose request
// it completed.
inline constexpr std::string_view kResumeAction = "lua_resume";

// What the host needs from the editor side it runs on.
class binding_host {
public:
	virtual ~binding_host() = default;
	// Whether the terminal reported the kitty keyboard protocol.
	[[nodiscard]] virtual bool kitty_keyboard() const noexcept = 0;
	// A binding suspended: a request is waiting in `take_request`. Called from
	// inside the action, so the host only notes it.
	virtual void binding_suspended() noexcept = 0;
};

class key_bindings {
public:
	key_bindings(lua_State* L, ::lesh::runtime::shell_state& shell, lesh_registry* registry) noexcept;
	~key_bindings();

	key_bindings(const key_bindings&) = delete;
	key_bindings& operator=(const key_bindings&) = delete;

	void set_host(binding_host* host) noexcept { _host = host; }
	[[nodiscard]] binding_host* host() const noexcept { return _host; }
	[[nodiscard]] lesh_registry* registry() const noexcept { return _registry; }
	void set_registry(lesh_registry* registry) noexcept { _registry = registry; }
	[[nodiscard]] ::lesh::runtime::shell_state& shell() noexcept { return _shell; }

	// `lesh.api.action_register(name, fn, desc, file, line, label)`: the
	// function at `fn_index` becomes action `name`. LESH_OK or the registry's
	// status.
	std::int32_t register_action(lua_State* L, std::string_view name, int fn_index,
	                             std::string_view file, std::uint32_t line, std::string_view label);

	// --- the host's side of a suspension -----------------------------------

	// The oldest request a suspended binding made that the host has not taken.
	// `generation` is the buffer's generation now, once the action that
	// yielded has committed - what `buf:changed()` compares with on resume.
	[[nodiscard]] bool take_request(std::uint32_t& slot, const run_spec*& spec,
	                                std::uint64_t generation);
	// The host finished the request: `outcome` is moved into the slot, which is
	// now ready, and the host dispatches `lua_resume` once for it.
	void complete(std::uint32_t slot, run_outcome& outcome);
	// The host cancelled the request (Ctrl-C): the binding is dropped without
	// being resumed, its thread replaced, the slot idle again.
	void abandon(std::uint32_t slot);
	// The outcome storage for `slot`, for a host that fills it in place.
	[[nodiscard]] run_outcome& outcome_of(std::uint32_t slot);
	[[nodiscard]] std::size_t waiting() const noexcept { return _waiting; }

	// --- called from Lua ----------------------------------------------------

	// `lesh.api.run`: when `L` is a binding's coroutine and a host is attached,
	// stores the spec and answers true - the caller then yields. Else false, and
	// the caller runs it blocking.
	bool suspend(lua_State* L, run_spec*& spec);
	// The view method table's implementations reach the slot through this.
	struct slot;
	struct view;

	// How many times a warning was printed, for tests.
	[[nodiscard]] std::size_t warnings() const noexcept { return _warnings; }

	// The process-wide count of Lua allocations, for the allocation tests:
	// every allocation the Lua heap made, so "lesh's side" is the rest.
	static std::uint64_t lua_allocations() noexcept;
	static void count_lua_allocations(lua_State* L);

private:
	struct action_record;

	static std::int32_t run_action(lesh_editor* editor, const lesh_invocation* how, void* record);
	static std::int32_t resume_action(lesh_editor* editor, const lesh_invocation* how, void* self);

	slot& idle_slot();
	std::int32_t drive(slot& s, lesh_editor* editor, int nargs);
	void push_view(slot& s);
	void report(action_record& action, std::string_view message);
	void time_slice(action_record& action, std::chrono::steady_clock::duration took);

	lua_State* _L;
	::lesh::runtime::shell_state& _shell;
	lesh_registry* _registry;
	binding_host* _host = nullptr;
	std::vector<std::unique_ptr<action_record>> _actions;
	std::vector<std::unique_ptr<slot>> _slots;
	std::size_t _waiting = 0;
	std::size_t _warnings = 0;
	std::uint64_t _resume_order = 0;
	bool _resume_registered = false;
};

} // namespace lesh::lua
