#pragma once

// `lesh.timer(ms, fn)` (#261, ADR-0013): a repeating timer whose callback runs
// as a task (key_bindings.h).
//
// OVER `lesh_timer_start`, AND NOTHING ELSE. Each live timer is an armed ABI
// timer dispatching an action of its own, `lua_timer_<n>`, whose userdata is
// the timer's record. So a Lua timer is the loop's timer topic exactly as the
// prompt's tick is: no clock of its own, out of the poll set while a command
// runs (ADR-0011), and rearmed from the moment it fires, which is what
// coalesces missed ticks. The `n` is a record's index; records and their
// action registrations are reused, so a restarted timer registers nothing new.
//
// MISSED TICKS. The callback's event table is `{ missed = n }`: the intervals
// that went by unfired since the last call, worked out from the monotonic
// clock. A tick that comes due while the timer's previous callback is still
// waiting (in `lesh.sleep`, `lesh.run`, `job:wait`) starts nothing and is
// counted as missed too, so a slow callback never piles up behind itself.
//
// AT MOST 256 LIVE. Past the cap `start` answers "timer limit (256) reached"
// and arms nothing. The cap bounds the worst tick to 256 callbacks.
//
// WARM, NOTHING IS ALLOCATED ON LESH'S SIDE per tick: the event table is
// owned by the record and refreshed in place, the task slot is pooled.

#include "lua/key_bindings.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <string_view>

struct lua_State;
typedef struct lesh_editor lesh_editor;
typedef struct lesh_invocation lesh_invocation;

namespace lesh::lua {

class timers {
public:
	static constexpr std::size_t kMaxTimers = 256;

	timers(lua_State* L, key_bindings& tasks) noexcept;
	~timers();

	timers(const timers&) = delete;
	timers& operator=(const timers&) = delete;

	// `lesh.api.timer_start(ms, fn, file, line)`: arms a timer for the function
	// at `fn_index`. The timer's id or 0 with `why` set: no line editor, or the
	// cap. An id is the record's index in its low 8 bits and the record's
	// generation above them, as a job handle names its record and generation
	// (#315): once the timer is stopped, its id names nothing, whatever the
	// record arms next.
	std::uint32_t start(lua_State* L, std::uint64_t interval_ms, int fn_index,
	                    std::string_view file, std::uint32_t line, const char*& why) noexcept;
	// `handle:close()`. False when it is not live - closing twice is a no-op.
	bool stop(std::uint32_t id);
	// Stops those that `file` or a file below `folder` started (#540).
	void stop_from(std::string_view file, std::string_view folder);
	// `handle:alive()` (#316): armed, and `id` is still its generation.
	[[nodiscard]] bool live(std::uint32_t id) const noexcept { return live_record(id) != nullptr; }

	[[nodiscard]] std::size_t live() const noexcept { return _live; }

	// A SUCCESSFUL RELOAD (#277) stops the timers an earlier config load
	// started outside any task that the new load started again - and leaves
	// the rest: a timer a task, a hook or a key started, and the ones the load
	// tagged `keep` started. "Started again" is matched by the file the timer
	// was started from (#315): every timer from `chunk`, init.lua's own, which
	// the reload ran again; a timer from any other file only when the new load
	// started one from that file too. A module `require` caches runs once, so
	// its timers stay. Answers how many it stopped.
	std::size_t stop_config_timers(std::uint32_t keep, std::string_view chunk);

	struct record;

private:
	static std::uint32_t id_of(const record& r) noexcept;
	// The armed record `id` names, or null: stopped, or a stale generation.
	[[nodiscard]] record* live_record(std::uint32_t id) const noexcept;
	static std::int32_t fire(lesh_editor* editor, const lesh_invocation* how, void* record);

	lua_State* _L;
	key_bindings& _tasks;
	std::array<tl::unique<record>, kMaxTimers> _records;
	std::size_t _live = 0;
};

} // namespace lesh::lua
