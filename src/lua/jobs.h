#pragma once

// `lesh.job(argv, opts) -> h | nil, err` (#261): a program that runs while the
// line stays live, with a handle. The shape is Rex's `rex.exec.start`, as
// `lesh.run` is `rex.exec`: the same options and the same result, plus
// `stdin = true` (kept open for `h:write`), `stdout`/`stderr` as a function
// called per chunk, `lines = true` for whole lines, `on_exit(result)` and
// `detach`.
//
// THE PROCESS IS A `child_run`, exactly `lesh.run`'s, held in a record here
// instead of in a loop slot, so a job outlives the call that started it. The
// loop polls a live job's pipes in every phase and reads what is there
// (`service`); the callbacks run only at the prompt (`dispatch`), as tasks
// (key_bindings.h), so a callback may `lesh.sleep`, `lesh.run` or wait for
// another job. A job's callbacks run one at a time and in order: while one is
// waiting, the job's output stays buffered (up to `max_bytes`) behind it. With
// `lines = true` a stream hands over at most `kLinesPerTurn` lines a turn, so a
// backlog drains over turns that the editor answers keys between (#314).
//
// THE HANDLE is a userdata naming a record and its generation, so a handle
// kept after the record was reused finds the job over, not somebody else's.
// It is the only thing Lua holds; `lesh.cmd.start` (#280) will hand out the
// same handle over a record started another way.
//
// WHO OWNS A JOB. The code that started it, unless `detach = true` (Rex's
// rule): a job started by a task (a key binding, a timer or job callback,
// `lesh.async`) is stopped when that task ends, one started by a hook or a Lua
// builtin when that call returns. A job started at config time - init.lua and
// its modules, outside any of those - belongs to the session, as a detached one
// does. "Stopped" is SIGTERM to the job's process group and SIGKILL two seconds
// later; its `on_exit` still runs. Whatever is left when the shell exits is
// killed and reaped (ADR-0007).
//
// AT MOST `kMaxJobs` LIVE, because each is up to three descriptors in the
// loop's fixed poll set; past it `start` answers "job limit (64) reached".
//
// WARM, A CALLBACK'S DISPATCH ALLOCATES NOTHING ON LESH'S SIDE: output is read
// into the record's buffer, which keeps its capacity, and the task slot is
// pooled. The chunk handed to Lua is a Lua string, which is Lua's.

#include "lua/key_bindings.h"
#include "leshtl/small_string.h"
#include "lua/run.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

struct lua_State;

namespace lesh::lua {

// Where a callback stream's delivery stands in its buffer (#314): the bytes
// before `at` went to the callback and wait to be compacted away; no newline
// lies before `scan`, so a half line is not searched again every turn.
struct stream_cursor {
	std::size_t at = 0;
	mutable std::size_t scan = 0;
};

// WHERE A JOB CAME FROM (#316): the one child-process path. `lesh.job` hands
// out a handle over it; `lesh.run` from a key binding is a job its task waits
// on, with no handle, whose result goes to the task and which a Ctrl-C at the
// prompt interrupts; #280's `lesh.cmd.start` is the third source, over the
// same record and the same handle.
enum class job_source : std::uint8_t { job, run };

struct job_record {
	child_run child;
	job_source from = job_source::job;
	// A `run`: the task slot waiting on it, and whether a Ctrl-C reached it -
	// then the task is abandoned rather than resumed.
	std::uint32_t waiter = 0;
	bool cancelled = false;
	run_outcome outcome;
	stream_cursor out_at;
	stream_cursor err_at;
	std::size_t max_bytes = 0;
	// The thread the job's running output callback is on, for `wait`'s
	// self-check; meaningful only while `origin.live` is not zero.
	const lua_State* callback = nullptr;
	task_origin origin;
	int out_fn = -2;    // LUA_NOREF
	int err_fn = -2;
	int exit_fn = -2;
	// The handle, held while the job lives so the result can be left on it.
	int handle_ref = -2;
	std::uint64_t owner = 0;    // a task's or a call's scope; 0 is the session
	std::uint32_t generation = 0;
	bool in_use = false;
	bool lines = false;
	bool over = false;          // reaped, and every byte read
	bool settled = false;       // the result is on the handle; `on_exit` started
	bool writable = false;      // started with `stdin = true`
};

class jobs {
public:
	static constexpr std::size_t kMaxJobs = 64;
	// With `lines = true`, the most lines one stream hands its callback in a
	// turn (#314). A turn at the prompt is what a typed key waits behind, and
	// each line is a task. Measured on release, a line whose callback counts it
	// costs about 80 ns, so 256 are 20 us; a callback a hundred times heavier
	// still keeps the turn near 2 ms, and one at 50 us a line inside a 60 Hz
	// frame. Smaller buys nothing a key can feel: a 400k-line backlog already
	// drains in about 1,600 turns.
	static constexpr std::size_t kLinesPerTurn = 256;

	jobs(lua_State* L, ::lesh::runtime::shell_state& shell, key_bindings& tasks) noexcept;
	~jobs();

	jobs(const jobs&) = delete;
	jobs& operator=(const jobs&) = delete;

	// `lesh.api.job(argv, opts, file, line)`, phase 2 of the binding (#361):
	// reads the options raw, starts the child and fills a record, raising
	// nothing. LESH_OK with `made` the record; LESH_ERR_REFUSED at the job limit;
	// LESH_ERR_NOTFOUND when the child did not start, `made->outcome.error`
	// saying why.
	std::int32_t start(lua_State* L, job_record*& made) noexcept;
	// Phase 3: pushes the handle of a record `start` made.
	int push_handle(lua_State* L, job_record& job);
	// `lesh.run` from a task (#316): `spec` as a job owned by `owner`, whose
	// result goes to task slot `waiter`. LESH_OK with `made` the record;
	// LESH_ERR_REFUSED at the job limit; LESH_ERR_NOTFOUND when the child did
	// not start, `made->outcome` saying why.
	std::int32_t start_run(const run_spec& spec, std::uint64_t owner, std::uint32_t waiter,
	                       job_record*& made) noexcept;
	// Ctrl-C at the prompt: SIGINT to every `lesh.run` still running, whose
	// tasks are abandoned once it is reaped. False when there was none.
	bool interrupt_runs() noexcept;

	// --- the loop's side -----------------------------------------------------

	// Jobs whose child is not yet over.
	[[nodiscard]] std::size_t active() const noexcept { return _active; }
	[[nodiscard]] std::span<const job_record> records() const noexcept { return _records; }
	[[nodiscard]] std::optional<key_bindings::clock::time_point> deadline() const noexcept;
	// Reads, writes, deadlines and reaps, in every phase. Never runs Lua.
	void service();
	// The callbacks owed, at the prompt: output, then `on_exit`, then the
	// record is released and anything waiting in `h:wait` may wake.
	void dispatch();
	// Whether `dispatch` has anything to do.
	[[nodiscard]] bool owed() const noexcept;

	// --- ownership -----------------------------------------------------------

	// A job's owner is the current context's scope (context.h): a task's
	// serial, a hook's or a builtin's call, or 0 for config time and
	// `detach = true`. Stops every job `owner` started that was not detached.
	void end_scope(std::uint64_t owner) noexcept;

	// --- for `key_bindings` ------------------------------------------------------

	// Whether the job a `wait` joined (record and generation) is over and
	// released, so its result is on the handle.
	[[nodiscard]] bool finished(const job_record& job, std::uint32_t generation) const noexcept {
		return !job.in_use || job.generation != generation || job.settled;
	}
	[[nodiscard]] key_bindings& tasks() noexcept { return _tasks; }

	// Pushes a `wait`'s answer from the handle at `handle_ref` onto `co`: the
	// result, or `nil, "timeout"`.
	static int push_wait_answer(lua_State* co, int handle_ref, bool timed_out);

private:
	void release(job_record& job);
	bool deliver(job_record& job, stream_cursor& at, tl::small_string& buffer, int fn);

	lua_State* _L;
	::lesh::runtime::shell_state& _shell;
	key_bindings& _tasks;
	std::array<job_record, kMaxJobs> _records;
	std::size_t _active = 0;
	std::size_t _in_use = 0;
	run_spec _spec;   // reused by every start
};

} // namespace lesh::lua
