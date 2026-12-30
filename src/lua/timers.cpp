#include "lua/timers.h"
#include "lua/protected.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"

#include "leshper/abi.h"
#include "lua/reload.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}


// See timers.h.

namespace lesh::lua {

struct timers::record : task_origin {
	timers* owner = nullptr;
	std::uint32_t index = 0;
	tl::small_string action;          // `lua_timer_<index>`, registered once
	bool registered = false;
	bool armed = false;
	std::uint64_t timer_id = 0;  // the ABI's
	std::uint64_t interval_ms = 0;
	int fn_ref = LUA_NOREF;
	int event_ref = LUA_NOREF;
	key_bindings::clock::time_point last{};
	std::uint64_t pending_missed = 0;
	// The config load that started it outside a task (#277), or 0.
	std::uint32_t load = 0;
	// The id's high bits (#315), new at every start, so a handle whose timer
	// was stopped never names the next one armed in this record. `issued` is
	// the last one handed out: a rollback re-arming an older timer under its
	// old generation does not hand a rolled-back one's id out again.
	std::uint32_t generation = 0;
	std::uint32_t issued = 0;
};

namespace {

constexpr std::uint32_t kIndexBits = 8;
static_assert(timers::kMaxTimers == std::size_t{1} << kIndexBits);
constexpr std::uint32_t kGenerations = 1u << (32 - kIndexBits);

} // namespace

std::uint32_t timers::id_of(const record& r) noexcept { return (r.generation << kIndexBits) | r.index; }

timers::record* timers::live_record(std::uint32_t id) const noexcept {
	record* const r = _records[id & (kMaxTimers - 1)].get();
	if (r == nullptr || !r->armed || r->generation != id >> kIndexBits)
		return nullptr;
	return r;
}

timers::timers(lua_State* L, key_bindings& tasks) noexcept : _L(L), _tasks(tasks) {}

// NOTHING TO DISARM. The registry the timers are armed in is the editor's,
// and every owner of both - the session, the tests - destroys the editor first.
timers::~timers() = default;

std::uint32_t timers::start(lua_State* L, std::uint64_t interval_ms, int fn_index,
                            std::string_view file, std::uint32_t line, const char*& why) noexcept {
	const no_raise phase_two;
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
		_records[at] = tl::make_unique<record>();
		_records[at]->owner = this;
		_records[at]->index = static_cast<std::uint32_t>(at);
		_records[at]->action = "lua_timer_";
		_records[at]->action += tl::decimal{at};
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
	// Never 0, so no id is 0.
	r.issued = r.issued + 1 < kGenerations ? r.issued + 1 : 1;
	r.generation = r.issued;
	r.interval_ms = interval_ms;
	r.file.assign(file);
	r.line = line;
	r.label = "timer";
	r.warned_slow = r.reported_error = false;
	r.pending_missed = 0;
	r.last = key_bindings::clock::now();
	lua_pushvalue(L, fn_index);
	r.fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	// THE LOAD THAT OWNS IT (#277): the config file's run, when this is it and
	// not a task it started.
	r.load = _tasks.current().kind == entry::task ? 0 : _tasks.config_load();
	if (journal* const j = _tasks.reload_journal(); j != nullptr)
		j->undo([this, id = id_of(r)] { (void)stop(id); });
	if (r.event_ref == LUA_NOREF) {
		lua_createtable(L, 0, 1);
		lua_pushinteger(L, 0);
		lua_setfield(L, -2, "missed");
		r.event_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	++_live;
	return id_of(r);
}

bool timers::stop(std::uint32_t id) {
	record* const found = live_record(id);
	if (found == nullptr)
		return false;
	record& r = *found;
	r.armed = false;
	if (lesh_registry* const registry = _tasks.registry(); registry != nullptr && r.timer_id != 0)
		(void)lesh_timer_stop(registry, r.timer_id);
	--_live;
	// A RELOAD THAT STOPS AN OLDER TIMER (#277) keeps its function, so a
	// rollback can arm it again as it was; a commit lets the function go.
	if (journal* const j = _tasks.reload_journal();
	    j != nullptr && (j->plain() || r.load != j->generation())) {
		j->add([this, at = &r, fn_ref = r.fn_ref, interval = r.interval_ms, load = r.load,
		         generation = r.generation, file = r.file, line = r.line](bool) {
			lesh_registry* const registry = _tasks.registry();
			// The slot is free: whatever the reload started in it is stopped
			// by now, its undo being newer than this one.
			if (at->armed || registry == nullptr
			    || lesh_timer_start(registry, interval, at->action.c_str(), &at->timer_id) != LESH_OK) {
				luaL_unref(_L, LUA_REGISTRYINDEX, fn_ref);
				return true;
			}
			if (at->fn_ref != LUA_NOREF)
				luaL_unref(_L, LUA_REGISTRYINDEX, at->fn_ref);
			at->armed = true;
			// The same id: the handle the rollback gives back names it again.
			at->generation = generation;
			at->fn_ref = fn_ref;
			at->interval_ms = interval;
			at->load = load;
			at->file = file;
			at->line = line;
			at->label = "timer";
			at->pending_missed = 0;
			at->last = key_bindings::clock::now();
			++_live;
			return true;
		},
		[this, fn_ref = r.fn_ref] { luaL_unref(_L, LUA_REGISTRYINDEX, fn_ref); });
		r.fn_ref = LUA_NOREF;
		return true;
	}
	// A callback of this timer that is waiting keeps its own reference to the
	// function on its thread; the registry's goes now.
	luaL_unref(_L, LUA_REGISTRYINDEX, r.fn_ref);
	r.fn_ref = LUA_NOREF;
	return true;
}

void timers::stop_from(std::string_view file, std::string_view folder) {
	for (const tl::unique<record>& r : _records)
		if (r != nullptr && r->armed && (r->file == file || std::string_view{r->file}.starts_with(folder)))
			(void)stop(id_of(*r));
}

std::size_t timers::stop_config_timers(std::uint32_t keep, std::string_view chunk) {
	// BY THE FILE THAT STARTED IT (#315): init.lua's own, since the reload ran
	// it again; any other file's only when the new load started a timer from
	// that file too - it ran again, or init.lua called into it again.
	const auto restarted = [&](const record& old) {
		if (old.file == chunk)
			return true;
		for (const tl::unique<record>& r : _records)
			if (r != nullptr && r->armed && r->load == keep && r->file == old.file)
				return true;
		return false;
	};
	std::size_t stopped = 0;
	for (const tl::unique<record>& r : _records)
		if (r != nullptr && r->armed && r->load != 0 && r->load != keep && restarted(*r)
		    && stop(id_of(*r)))
			++stopped;
	return stopped;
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
	raw_set_field(co, -2, "missed");
	r.pending_missed = 0;
	self._tasks.launch(slot, editor, 1);
	return LESH_OK;
}

} // namespace lesh::lua
