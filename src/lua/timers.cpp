#include "lua/timers.h"

#include "leshper/abi.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <string>

// See timers.h.

namespace lesh::lua {

struct timers::record : task_origin {
	timers* owner = nullptr;
	std::uint32_t index = 0;
	std::string action;          // `lua_timer_<index>`, registered once
	bool registered = false;
	bool armed = false;
	std::uint64_t timer_id = 0;  // the ABI's
	std::uint64_t interval_ms = 0;
	int fn_ref = LUA_NOREF;
	int event_ref = LUA_NOREF;
	key_bindings::clock::time_point last{};
	std::uint64_t pending_missed = 0;
};

timers::timers(lua_State* L, key_bindings& tasks) noexcept : _L(L), _tasks(tasks) {}

// NOTHING TO DISARM. The registry the timers are armed in is the editor's,
// and every owner of both - the session, the tests - destroys the editor first.
timers::~timers() = default;

std::uint32_t timers::start(lua_State* L, std::uint64_t interval_ms, int fn_index,
                            std::string_view file, std::uint32_t line, const char*& why) {
	lesh_registry* const registry = _tasks.registry();
	if (registry == nullptr) {
		why = "no line editor";
		return 0;
	}
	if (_live >= kMaxTimers) {
		why = "timer limit (256) reached";
		return 0;
	}
	std::size_t at = 0;
	while (at < kMaxTimers && _records[at] != nullptr && _records[at]->armed)
		++at;
	if (_records[at] == nullptr) {
		_records[at] = std::make_unique<record>();
		_records[at]->owner = this;
		_records[at]->index = static_cast<std::uint32_t>(at);
		_records[at]->action = "lua_timer_" + std::to_string(at);
	}
	record& r = *_records[at];
	// A CHECK ARMS NOTHING (#277): the handle is real, so `:stop` works, and the
	// registry never hears of it.
	const bool dry = _tasks.check() != nullptr;
	if (!r.registered && !dry) {
		if (lesh_action_register(registry, r.action.c_str(), &fire, &r) != LESH_OK) {
			why = "cannot register the timer's action";
			return 0;
		}
		r.registered = true;
	}
	r.timer_id = 0;
	if (!dry && lesh_timer_start(registry, interval_ms, r.action.c_str(), &r.timer_id) != LESH_OK) {
		why = "cannot arm the timer";
		return 0;
	}
	r.armed = true;
	r.interval_ms = interval_ms;
	r.file.assign(file);
	r.line = line;
	r.label = "timer";
	r.warned_slow = r.reported_error = false;
	r.pending_missed = 0;
	r.last = key_bindings::clock::now();
	lua_pushvalue(L, fn_index);
	r.fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	if (r.event_ref == LUA_NOREF) {
		lua_createtable(L, 0, 1);
		lua_pushinteger(L, 0);
		lua_setfield(L, -2, "missed");
		r.event_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	++_live;
	return r.index + 1;
}

bool timers::stop(std::uint32_t id) {
	if (id == 0 || id > kMaxTimers || _records[id - 1] == nullptr || !_records[id - 1]->armed)
		return false;
	record& r = *_records[id - 1];
	r.armed = false;
	if (lesh_registry* const registry = _tasks.registry(); registry != nullptr && r.timer_id != 0)
		(void)lesh_timer_stop(registry, r.timer_id);
	// A callback of this timer that is waiting keeps its own reference to the
	// function on its thread; the registry's goes now.
	luaL_unref(_L, LUA_REGISTRYINDEX, r.fn_ref);
	r.fn_ref = LUA_NOREF;
	--_live;
	return true;
}

std::int32_t timers::fire(lesh_editor* editor, const lesh_invocation* how, void* record_) {
	(void)how;
	auto& r = *static_cast<record*>(record_);
	if (!r.armed)
		return LESH_OK;
	timers& self = *r.owner;
	const auto now = key_bindings::clock::now();
	// The intervals that passed since the last call, less the one firing now.
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - r.last).count();
	const std::uint64_t due = r.interval_ms == 0 || elapsed <= 0
	                          ? 1 : static_cast<std::uint64_t>(elapsed) / r.interval_ms;
	r.last = now;
	r.pending_missed += due > 0 ? due - 1 : 0;
	if (r.live != 0) {
		// The last callback is still waiting: this tick is missed, not queued.
		++r.pending_missed;
		return LESH_OK;
	}
	std::uint32_t slot = 0;
	lua_State* const co = self._tasks.begin(r, r.fn_ref, slot);
	lua_rawgeti(co, LUA_REGISTRYINDEX, r.event_ref);
	lua_pushnumber(co, static_cast<lua_Number>(r.pending_missed));
	lua_setfield(co, -2, "missed");
	r.pending_missed = 0;
	self._tasks.launch(slot, editor, 1);
	return LESH_OK;
}

} // namespace lesh::lua
