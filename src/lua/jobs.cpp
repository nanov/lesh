#include "lua/jobs.h"
#include "lua/context.h"
#include "leshtl/small_string.h"

#include "lua/api.h"
#include "lua/protected.h"
#include "substrate/abi_status.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <algorithm>
#include <csignal>
#include <cstring>
#include <string_view>

// See jobs.h. Every `luaL_error` here is raised with no C++ object that has a
// destructor live in the raising frame, as bindings.cpp does.

namespace lesh::lua {

namespace {

constexpr const char* kHandleMeta = "lesh.job";

struct job_handle {
	jobs* owner = nullptr;
	job_record* record = nullptr;
	std::uint32_t generation = 0;
	int pid = -1;
};

job_handle& handle_at(lua_State* L) {
	return *static_cast<job_handle*>(luaL_checkudata(L, 1, kHandleMeta));
}

bool live(const job_handle& h) noexcept {
	return h.record->in_use && h.record->generation == h.generation && !h.record->settled;
}

struct signal_row {
	const char* name;
	int number;
};

constexpr signal_row kSignals[] = {
	{"HUP", SIGHUP},   {"INT", SIGINT},   {"QUIT", SIGQUIT}, {"KILL", SIGKILL},
	{"TERM", SIGTERM}, {"USR1", SIGUSR1}, {"USR2", SIGUSR2}, {"STOP", SIGSTOP},
	{"CONT", SIGCONT}, {"ALRM", SIGALRM}, {"PIPE", SIGPIPE}, {"WINCH", SIGWINCH},
};

int signal_number(std::string_view name) {
	if (name.starts_with("SIG"))
		name.remove_prefix(3);
	for (const signal_row& row : kSignals)
		if (name == row.name)
			return row.number;
	return 0;
}

// The `lesh.api` table's tasks, for `wait`: upvalue 1 of every method.
jobs& jobs_of(lua_State* L) { return *static_cast<jobs*>(lua_touserdata(L, lua_upvalueindex(1))); }

int handle_wait(lua_State* L);
int handle_write(lua_State* L);
int handle_close_stdin(lua_State* L);
int handle_kill(lua_State* L);
int handle_alive(lua_State* L);
int handle_close(lua_State* L);

int handle_index(lua_State* L) {
	const job_handle& h = handle_at(L);
	size_t n = 0;
	const char* const key = lua_tolstring(L, 2, &n);
	if (key != nullptr && std::string_view{key, n} == "pid") {
		lua_pushinteger(L, h.pid);
		return 1;
	}
	lua_pushvalue(L, 2);
	lua_rawget(L, lua_upvalueindex(2));
	return 1;
}

} // namespace

// --- the records ------------------------------------------------------------------

jobs::jobs(lua_State* L, ::lesh::runtime::shell_state& shell, key_bindings& tasks) noexcept
	: _L(L), _shell(shell), _tasks(tasks) {}

// `child_run`'s destructor kills and reaps what is left: nothing outlives the
// shell. The Lua references go with the state.
jobs::~jobs() = default;

std::int32_t jobs::start(lua_State* L, job_record*& made) noexcept {
	const no_raise phase_two;
	made = nullptr;
	if (_in_use >= kMaxJobs)
		return LESH_ERR_REFUSED;
	job_record* free = nullptr;
	for (job_record& each : _records)
		if (!each.in_use) {
			free = &each;
			break;
		}
	job_record& job = *free;
	const bool has_opts = lua_type(L, 2) == LUA_TTABLE;
	// EVERY OPTION IS READ RAW (#361): `lesh.api.job` takes any table, and a
	// metamethod that raised after the child started left it running with a
	// record and no handle. The prelude checked the raw fields; those are the
	// options.
	bool detach = false;
	bool lines = false;
	{
		_spec.clear();
		read_run_spec(L, _spec);
		if (has_opts) {
			raw_get_field(L, 2, "stdin");
			_spec.stdin_open = lua_type(L, -1) == LUA_TBOOLEAN && lua_toboolean(L, -1) != 0;
			lua_pop(L, 1);
			raw_get_field(L, 2, "detach");
			detach = lua_toboolean(L, -1) != 0;
			lua_pop(L, 1);
			raw_get_field(L, 2, "lines");
			lines = lua_toboolean(L, -1) != 0;
			lua_pop(L, 1);
		}
		if (!job.child.start(_spec, _shell, job.outcome)) {
			made = &job;   // not in use: `outcome.error` says why
			return LESH_ERR_NOTFOUND;
		}
	}
	job.in_use = true;
	job.from = job_source::job;
	job.cancelled = false;
	job.over = job.settled = false;
	job.writable = _spec.stdin_open;
	job.lines = lines;
	job.out_at = job.err_at = stream_cursor{};
	job.max_bytes = _spec.max_bytes;
	job.callback = nullptr;
	job.owner = detach ? 0 : _tasks.current().scope;
	++_in_use;
	++_active;
	size_t n = 0;
	const char* const file = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &n) : "";
	job.origin.file.assign(file, n);
	job.origin.line = static_cast<std::uint32_t>(lua_tointeger(L, 4));
	job.origin.label = "job";
	job.origin.warned_slow = job.origin.reported_error = false;
	job.origin.live = 0;
	const auto take_fn = [&](const char* field) {
		int ref = LUA_NOREF;
		if (has_opts) {
			raw_get_field(L, 2, field);
			if (lua_type(L, -1) == LUA_TFUNCTION)
				ref = luaL_ref(L, LUA_REGISTRYINDEX);
			else
				lua_pop(L, 1);
		}
		return ref;
	};
	job.out_fn = take_fn("stdout");
	job.err_fn = take_fn("stderr");
	job.exit_fn = take_fn("on_exit");
	made = &job;
	return LESH_OK;
}

std::int32_t jobs::start_run(const run_spec& spec, std::uint64_t owner, std::uint32_t waiter,
                             job_record*& made) noexcept {
	made = nullptr;
	if (_in_use >= kMaxJobs)
		return LESH_ERR_REFUSED;
	job_record* free = nullptr;
	for (job_record& each : _records)
		if (!each.in_use) {
			free = &each;
			break;
		}
	job_record& job = *free;
	made = &job;
	job.outcome.clear();
	if (!job.child.start(spec, _shell, job.outcome))
		return LESH_ERR_NOTFOUND;   // not in use: `outcome.error` says why
	job.in_use = true;
	job.from = job_source::run;
	job.waiter = waiter;
	job.cancelled = false;
	job.over = job.settled = false;
	job.writable = false;
	job.lines = false;
	job.out_at = job.err_at = stream_cursor{};
	job.max_bytes = spec.max_bytes;
	job.callback = nullptr;
	job.owner = owner;
	job.origin.file.clear();
	job.origin.line = 0;
	job.origin.label = "lesh.run";
	job.origin.warned_slow = job.origin.reported_error = false;
	job.origin.live = 0;
	job.out_fn = job.err_fn = job.exit_fn = job.handle_ref = LUA_NOREF;
	++_in_use;
	++_active;
	return LESH_OK;
}

bool jobs::interrupt_runs() noexcept {
	bool any = false;
	if (_active == 0)
		return false;
	for (job_record& each : _records)
		if (each.in_use && each.from == job_source::run && !each.over && !each.cancelled) {
			each.cancelled = true;
			each.child.interrupt(each.outcome);
			any = true;
		}
	return any;
}

int jobs::push_handle(lua_State* L, job_record& job) {
	auto* h = static_cast<job_handle*>(lua_newuserdata(L, sizeof(job_handle)));
	*h = job_handle{this, &job, job.generation, static_cast<int>(job.child.pid())};
	if (luaL_newmetatable(L, kHandleMeta) != 0) {
		constexpr luaL_Reg kMethods[] = {
			{"wait", handle_wait},   {"write", handle_write}, {"close_stdin", handle_close_stdin},
			{"kill", handle_kill},   {"alive", handle_alive}, {"close", handle_close},
		};
		lua_pushlightuserdata(L, this);
		lua_createtable(L, 0, static_cast<int>(sizeof kMethods / sizeof kMethods[0]));
		for (const luaL_Reg& m : kMethods) {
			lua_pushlightuserdata(L, this);
			lua_pushcclosure(L, m.func, 1);
			lua_setfield(L, -2, m.name);
		}
		lua_pushcclosure(L, handle_index, 2);
		lua_setfield(L, -2, "__index");
	}
	lua_setmetatable(L, -2);
	// Where the result is left when the job is over, for a handle kept longer
	// than the record.
	lua_createtable(L, 0, 1);
	lua_setfenv(L, -2);
	lua_pushvalue(L, -1);
	job.handle_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	return 1;
}

std::optional<key_bindings::clock::time_point> jobs::deadline() const noexcept {
	std::optional<key_bindings::clock::time_point> soonest;
	if (_active == 0)
		return soonest;
	for (const job_record& each : _records)
		if (each.in_use && !each.over)
			if (const auto due = each.child.deadline(); due && (!soonest || *due < *soonest))
				soonest = due;
	return soonest;
}

void jobs::service() {
	if (_active == 0)
		return;
	for (job_record& each : _records)
		if (each.in_use && !each.over && each.child.service(each.outcome)) {
			each.over = true;
			--_active;
		}
}

bool jobs::owed() const noexcept {
	if (_in_use == 0)
		return false;
	// Precisely, because the loop's poll does not sleep while this is true.
	// A half line is searched once: `scan` remembers how far there is none.
	const auto deliverable = [](const job_record& job, const tl::small_string& buffer,
	                            const stream_cursor& at, int fn) {
		if (fn == LUA_NOREF || at.at >= buffer.size())
			return false;
		if (!job.lines || job.over)
			return true;
		if (buffer.find('\n', std::max(at.at, at.scan)) != tl::small_string::npos)
			return true;
		at.scan = buffer.size();
		return false;
	};
	for (const job_record& job : _records) {
		if (!job.in_use || job.origin.live != 0)
			continue;
		if (job.settled || deliverable(job, job.outcome.out, job.out_at, job.out_fn)
		    || deliverable(job, job.outcome.err, job.err_at, job.err_fn))
			return true;
		if (job.over)
			return true;
	}
	return false;
}

// True when nothing in `buffer` is owed to `fn` this turn: all of it went, or
// what is left is half a line with more to come.
bool jobs::deliver(job_record& job, stream_cursor& at, tl::small_string& buffer, int fn) {
	if (fn == LUA_NOREF)
		return true;
	bool done = true;
	std::size_t budget = kLinesPerTurn;
	// FROM AN OFFSET (#314): erasing each line as it went moved the rest of the
	// buffer once a line, which made a backlog quadratic.
	while (at.at < buffer.size()) {
		std::size_t take = buffer.size() - at.at;
		std::size_t consumed = take;
		if (job.lines) {
			if (budget == 0) {
				done = false;   // the rest is the next turn's
				break;
			}
			--budget;
			const std::size_t nl = buffer.find('\n', std::max(at.at, at.scan));
			if (nl == tl::small_string::npos) {
				at.scan = buffer.size();
				// Half a line: wait for the rest, unless there is no rest.
				if (!job.over)
					break;
			} else {
				take = nl - at.at;
				consumed = take + 1;
			}
		}
		std::uint32_t slot = 0;
		lua_State* const co = _tasks.begin(job.origin, fn, slot);
		lua_pushlstring(co, buffer.data() + at.at, take);
		at.at += consumed;
		job.callback = co;
		_tasks.launch(slot, nullptr, 1);
		if (job.origin.live != 0) {
			done = false;   // the callback waits; the rest waits behind it
			break;
		}
	}
	// COMPACTED, NOT ERASED PER LINE. In place, so the buffer keeps its
	// capacity for the next read: cleared when all of it went, else moved down
	// once the delivered part is half of it - linear over a backlog - or once
	// the buffer is half the cap, whose count includes the delivered part.
	if (at.at == buffer.size()) {
		buffer.clear();
		at = stream_cursor{};
	} else if (at.at != 0 && (at.at >= buffer.size() - at.at || buffer.size() >= job.max_bytes / 2)) {
		buffer.erase(0, at.at);
		at.scan = at.scan > at.at ? at.scan - at.at : 0;
		at.at = 0;
	}
	return done;
}

void jobs::dispatch() {
	if (_in_use == 0)
		return;
	for (job_record& job : _records) {
		if (!job.in_use || job.origin.live != 0)
			continue;
		// A `lesh.run`: no callbacks and no handle. Over, its result goes to the
		// task waiting on it - which `wake` then finds ready, the record
		// released - or, after a Ctrl-C, the task is dropped.
		if (job.from == job_source::run) {
			if (!job.over)
				continue;
			_tasks.run_over(job.waiter, job);
			release(job);
			continue;
		}
		if (job.settled) {
			// `on_exit` has ended: nothing of the job's is running any more.
			release(job);
			continue;
		}
		// Both streams every turn, so a stdout that always has lines does not
		// hold stderr's back; neither while a callback waits.
		const bool out_done = deliver(job, job.out_at, job.outcome.out, job.out_fn);
		if (job.origin.live != 0)
			continue;
		const bool err_done = deliver(job, job.err_at, job.outcome.err, job.err_fn);
		if (!out_done || !err_done || !job.over)
			continue;
		// THE RESULT, LEFT ON THE HANDLE: what `wait` answers, now or later.
		lua_rawgeti(_L, LUA_REGISTRYINDEX, job.handle_ref);
		lua_getfenv(_L, -1);
		(void)push_run_answer(_L, job.outcome);
		raw_set_field(_L, -2, "result");
		lua_pop(_L, 2);
		job.settled = true;
		if (job.exit_fn != LUA_NOREF) {
			std::uint32_t slot = 0;
			lua_State* const co = _tasks.begin(job.origin, job.exit_fn, slot);
			lua_rawgeti(co, LUA_REGISTRYINDEX, job.handle_ref);
			lua_getfenv(co, -1);
			raw_get_field(co, -1, "result");
			lua_replace(co, -3);
			lua_pop(co, 1);
			_tasks.launch(slot, nullptr, 1);
		}
		if (job.origin.live == 0)
			release(job);
	}
}

void jobs::release(job_record& job) {
	for (int* ref : {&job.out_fn, &job.err_fn, &job.exit_fn, &job.handle_ref}) {
		luaL_unref(_L, LUA_REGISTRYINDEX, *ref);
		*ref = LUA_NOREF;
	}
	job.outcome.clear();
	job.in_use = false;
	++job.generation;
	--_in_use;
}

void jobs::end_scope(std::uint64_t owner) noexcept {
	if (_active == 0 || owner == 0)
		return;
	for (job_record& each : _records)
		if (each.in_use && !each.over && each.owner == owner)
			each.child.terminate();
}

int jobs::push_wait_answer(lua_State* co, int handle_ref, bool timed_out) {
	if (timed_out) {
		lua_pushnil(co);
		lua_pushliteral(co, "timeout");
		return 2;
	}
	lua_rawgeti(co, LUA_REGISTRYINDEX, handle_ref);
	lua_getfenv(co, -1);
	raw_get_field(co, -1, "result");
	lua_replace(co, -3);
	lua_pop(co, 1);
	return 1;
}

// --- the handle's methods ----------------------------------------------------------

namespace {

int handle_wait(lua_State* L) {
	job_handle& h = handle_at(L);
	double seconds = -1;
	if (!lua_isnoneornil(L, 2)) {
		if (lua_type(L, 2) != LUA_TNUMBER || lua_tonumber(L, 2) < 0)
			raise_at_userf(L, "job:wait: seconds must be a non-negative number, not %s", luaL_typename(L, 2));
		seconds = lua_tonumber(L, 2);
	}
	jobs& self = jobs_of(L);
	key_bindings& tasks = self.tasks();
	if (!tasks.in_task(L))
		raise_at_userf(L, "job:wait is only inside lesh.async, a key binding, or a timer or job callback");
	if (!live(h)) {
		lua_getfenv(L, 1);
		raw_get_field(L, -1, "result");
		return 1;
	}
	// ITS OWN OUTPUT CALLBACK (#314): the job is not over until every callback
	// has returned, and this one would not return until the job was over.
	if (h.record->origin.live != 0 && h.record->callback == L)
		raise_at_userf(L, "job:wait: a job's stdout or stderr callback cannot wait for that job");
	(void)tasks.join(L, *h.record, 1, seconds);
	return lua_yield(L, 0);
}

int handle_write(lua_State* L) {
	job_handle& h = handle_at(L);
	size_t n = 0;
	const char* const data = lua_type(L, 2) == LUA_TSTRING ? lua_tolstring(L, 2, &n) : nullptr;
	if (data == nullptr)
		raise_at_userf(L, "job:write: data must be a string, not %s", luaL_typename(L, 2));
	if (h.record->generation == h.generation && h.record->in_use && !h.record->writable)
		raise_at_userf(L, "job:write: the job was started without stdin = true");
	if (!live(h) || !h.record->child.write(std::string_view{data, n})) {
		lua_pushnil(L);
		lua_pushliteral(L, "closed");
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

int handle_close_stdin(lua_State* L) {
	job_handle& h = handle_at(L);
	if (live(h))
		h.record->child.close_stdin();
	return 0;
}

int handle_kill(lua_State* L) {
	job_handle& h = handle_at(L);
	int signo = SIGTERM;
	if (lua_type(L, 2) == LUA_TNUMBER) {
		signo = static_cast<int>(lua_tointeger(L, 2));
	} else if (lua_type(L, 2) == LUA_TSTRING) {
		size_t n = 0;
		const char* const name = lua_tolstring(L, 2, &n);
		signo = signal_number(std::string_view{name, n});
		if (signo == 0)
			raise_at_userf(L, "job:kill: unknown signal '%s'", name);
	} else if (!lua_isnoneornil(L, 2)) {
		raise_at_userf(L, "job:kill: a signal is a name or a number, not %s", luaL_typename(L, 2));
	}
	if (!live(h) || h.record->over || !h.record->child.signal(signo)) {
		lua_pushnil(L);
		lua_pushliteral(L, "closed");
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

// THE HANDLE CONVENTION (#316, ADR-0024): `alive` is "not over" and `close`
// ends it as its owner's end would - SIGTERM to the group, SIGKILL after the
// grace - with `on_exit` still to run. Closing one that is over does nothing.
int handle_alive(lua_State* L) {
	const job_handle& h = handle_at(L);
	lua_pushboolean(L, live(h) && !h.record->over);
	return 1;
}

int handle_close(lua_State* L) {
	const job_handle& h = handle_at(L);
	if (live(h) && !h.record->over)
		h.record->child.terminate();
	return 0;
}

} // namespace

} // namespace lesh::lua
