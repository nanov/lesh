#pragma once

// `lesh.reactor{ name, events, run = function(req) }` (#261): a Lua function
// behind `lesh_reactor_register`, run where every reactor runs - on that
// reactor's own fiber (#202), against a request token it did not mint.
//
// ONE LUA THREAD PER REACTOR, made by `lua_newthread` at registration and kept,
// because the reactor has one fiber and a fiber runs one compute at a time. The
// compute enters `run` with `lua_pcall` on that thread, ON THE FIBER'S STACK, so
// `req:superseded()` - which is `lesh_request_superseded`, and so a fiber yield
// (#202) - parks the fiber in the middle of the protected call. That is the
// Tarantool model: a Lua thread may sit parked under a pcall while the host
// stack runs other Lua on other threads, because nothing of one thread's C
// frames is on another's stack. An error unwinds to that pcall, on the same
// fiber stack, and is reported once per reactor.
//
// WHAT A REACTOR MAY NOT DO is anything that forks or waits: `lesh.run`,
// `lesh.job`, `lesh.cmd` raise in one (they would block the loop from a
// fiber), and `lesh.sleep` raises because a reactor is not a task. It reads the
// request and emits; the loop drops a superseded batch whatever it emitted.
//
// THE REQUEST VIEW is one userdata per reactor, made at registration and live
// only during a compute: kept and used after `run` returned, it raises.

#include "leshtl/vector.h"

#include <cstdint>
#include <string_view>
#include "leshtl/heap.h"

struct lua_State;
typedef struct lesh_request lesh_request;
typedef struct lesh_registry lesh_registry;

namespace lesh::lua {

class key_bindings;

class reactors {
public:
	struct record;

	explicit reactors(key_bindings& tasks) noexcept;
	~reactors();

	reactors(const reactors&) = delete;
	reactors& operator=(const reactors&) = delete;

	// `lesh.api.reactor_register(name, mask, fn, file, line, parts)`, `name`,
	// `mask` and `fn` checked by the binding. Phase 2 of the binding (#361):
	// raises nothing. LESH_OK, LESH_ERR_NOTFOUND with no line editor, or
	// LESH_ERR_REFUSED when the registry would not take it.
	// `generation` names this registration for the handle (#316).
	// `paint_priority` is `lesh.reactor{ priority = }` (#424), 0 when absent.
	std::int32_t add(lua_State* L, std::string_view name, std::uint32_t mask,
	                 std::int32_t paint_priority, std::uint32_t& generation) noexcept;
	// A reactor handle's `wake` (#424): `lesh_reactor_wake` if `generation` is
	// still `name`'s registration, LESH_ERR_NOTFOUND otherwise.
	std::int32_t wake(std::string_view name, std::uint32_t generation) noexcept;
	// A reactor handle's `close` (#316): unregisters `name` if `generation` is
	// still its registration. LESH_ERR_NOTFOUND otherwise, changing nothing.
	std::int32_t remove(std::string_view name, std::uint32_t generation) noexcept;
	// Takes off what `file` or a file below `folder` made (#540).
	void remove_from(std::string_view file, std::string_view folder);
	// The line being typed makes room for a report (`key_bindings::before_report`).
	void before_report() const;
	// A reactor handle's `alive`.
	[[nodiscard]] bool live(std::string_view name, std::uint32_t generation) const noexcept;

	// Whether a reactor's Lua is running now, on its fiber - not parked in
	// `req:superseded()`. The current context's reactor half (context.h).
	[[nodiscard]] static bool running() noexcept;

	// The style argument at `at` as an interned id: nil and `S.none` are
	// LESH_STYLE_NONE; a name, or a `lesh.styles` number as a literal pen
	// (#310), is interned on its first use and read from a cache after that.
	std::uint32_t style(lua_State* L, int at);

private:
	std::uint32_t literal(lua_State* L, int at, lesh_registry* registry);

	key_bindings& _tasks;
	tl::vector<tl::unique<record>> _records;
	// Name or packed style -> interned id: a table in the Lua registry, for
	// `_styles_for`.
	int _styles_ref = -2;  // LUA_NOREF
	lesh_registry* _styles_for = nullptr;
	// The prelude's `reactor_style_parts`: a packed style to `fg, bg, attrs`.
	int _parts_ref = -2;  // LUA_NOREF
};

} // namespace lesh::lua
