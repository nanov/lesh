#pragma once

// THE CURRENT LUA CONTEXT (#316, ADR-0024): one value that says what kind of
// call the shell made into Lua, set at the entry and put back when it returns.
//
// WHY ONE VALUE. Four predicates used to answer "where is this Lua running":
// a prompt module's bool, a scan of the reactors' threads, a scan of the task
// slots and a config depth. The two scans asked which THREAD was running, and a
// coroutine the user made is another thread: `coroutine.wrap(function()
// lesh.cmd('ls') end)()` inside a reactor ran the executor on the reactor's
// fiber, and a job started from such a coroutine inside a task belonged to no
// task. A context set at the entry is the same for every coroutine the entry
// runs, so a check reads the entry, not the thread.
//
// WHAT IT CARRIES:
//
//   `kind`     which entry: config, a hook, a builtin, a prompt module, a task
//              (key binding, timer, job callback, `lesh.async`, and #381's
//              panel callbacks), a reactor. What may run there is one table,
//              `refusal` below.
//   `loading`  a config load (init.lua, a reload, a lazy module) is on the
//              stack below this entry. Inherited by every entry nested in it,
//              so `lesh.reload` from a builtin `lesh.cmd` ran during init.lua is
//              still refused.
//   `scope`    who owns a job started here (Rex's rule, ADR-0013): the task's
//              serial, a hook's or a builtin's call, or 0 - the session -
//              for config time.
//
// A WAIT IS NOT A CONTEXT QUESTION. `lesh.sleep`, `lesh.run` and `job:wait`
// yield the task's own coroutine, so they still ask whether THIS thread is the
// task's (`key_bindings::running_slot`): in a coroutine of the user's inside a
// task, the yield would go to the user's resume, not to the loop.
//
// REACTORS SWAP NOTHING. A reactor runs on its own fiber and parks inside its
// pcall (`req:superseded()`), so a value set at its entry would be wrong for
// the host while it is parked. The runaway guard already keeps the pointer to
// the reactor whose Lua is running, set at entry and cleared at every park
// (reactors.cpp); `current` reads it first. So the reactor's entry costs no
// more than it did, and the host's value is never disturbed by a park.

#include <cstdint>
#include <string_view>

struct lua_State;

namespace lesh::lua {

enum class entry : std::uint8_t {
	none,           // outside every entry: a test calling a verb directly
	config,         // init.lua, a file the runtime runs, a reload, a lazy module
	hook,           // `lesh.on`
	builtin,        // `lesh.builtin`
	prompt_module,  // `lesh.prompt.module`, inside a render
	task,           // a coroutine the loop drives
	reactor,        // `lesh.reactor`, on the reactor's fiber
	// #381's panels (ADR-0023 section 5), reserved here so its Lua door is a
	// pure addition: `view`, `init`, `update` and a Lua formatter run as one
	// protected call inside the keystroke and may neither fork nor wait (E2:
	// `update` does not yield - a wait is an effect that answers by message);
	// an async provider runs on its reactor fiber under the reactor's guard and
	// budget, and is refused what a reactor is.
	panel,
	provider,
};

struct context {
	entry kind = entry::none;
	bool loading = false;
	std::uint64_t scope = 0;
};

// What a verb may not do, per entry. One table instead of a check per verb.
enum class needs : std::uint8_t {
	fork,     // `lesh.run`, `lesh.job`, `lesh.cmd`: start or run a process
	wait,     // `lesh.sleep`, `lesh.async`: suspend or start a task
	replace,  // `lesh.prompt.set`: replace the prompt being rendered
	reload,   // `lesh.reload`
};

// Null when `verb` may run in `at`; else the reason, a sentence without the
// verb's name, e.g. "not available in a reactor: it must not fork or wait".
[[nodiscard]] const char* refusal(const context& at, needs what) noexcept;

// Raises "<verb> is <reason>" at the user's file:line: the first frame above
// the C function that is not the prelude's (`=lesh`), so a refusal names the
// config's line whether the verb was called directly or through `lesh.*`.
// Nothing with a destructor may be live in the caller's frame.
[[noreturn]] void raise_at_user(lua_State* L, const char* message);
// Pushes the message as `raise_at_user` would raise it.
const char* push_at_user(lua_State* L, const char* message);
// The same, formatted as `lua_pushfstring` formats: a verb a user calls
// directly - `job:write`, `lesh.sleep` - names the user's line, not none.
[[noreturn]] void raise_at_userf(lua_State* L, const char* format, ...);

// Raises "<verb> is <reason>" at the user's line when `refusal` has one.
void refuse_unless_allowed(lua_State* L, const context& at, needs what, const char* verb);

} // namespace lesh::lua
