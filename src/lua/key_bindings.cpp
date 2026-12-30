#include "lua/key_bindings.h"
#include "lua/protected.h"
#include "leshtl/clock.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"

#include "lua/api.h"
#include "lua/jobs.h"
#include "lua/reactors.h"

#include "leshper/abi.h"
#include "lua/reload.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>

// See key_bindings.h. Every `luaL_error` here is raised with no C++ object
// that has a destructor live in the raising frame, as bindings.cpp does.

namespace lesh::lua {

namespace {

constexpr const char* kViewMeta = "lesh.buffer_view";

std::atomic<std::uint64_t> g_lua_allocations{0};
lua_Alloc g_original_alloc = nullptr;

void* counting_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
	if (nsize != 0)
		g_lua_allocations.fetch_add(1, std::memory_order_relaxed);
	return g_original_alloc(ud, ptr, osize, nsize);
}

} // namespace

// --- the records ---------------------------------------------------------------

struct key_bindings::action_record : task_origin {
	key_bindings* owner = nullptr;
	int fn_ref = LUA_NOREF;
	tl::small_string name;
	// No name and no function: free for the next registration once no task
	// it started is alive (#315).
	bool retired = false;
	// The reload that registered it, or 0 (#277's `prior_function_action`).
	std::uint32_t registered_in = 0;
	// Of this registration, for the undo of a load (#540).
	std::uint64_t serial = 0;
};

struct key_bindings::slot {
	enum class phase : std::uint8_t { idle, running, requested, waiting, ready, sleeping, joining };
	// What a `ready` slot is resumed with: `lesh.run`'s answer, nothing, or a
	// job's (`job:wait`).
	enum class answer : std::uint8_t { run, none, job, status, sourced };
	phase at = phase::idle;
	answer owed = answer::run;
	std::uint32_t index = 0;
	lua_State* thread = nullptr;
	int thread_ref = LUA_NOREF;
	int view_ref = LUA_NOREF;
	int inv_ref = LUA_NOREF;
	task_origin* origin = nullptr;
	// Which task this is, for the jobs it starts (#261); a slot's next task
	// gets the next serial.
	std::uint64_t serial = 0;
	// When a sleeping task wakes, or a joining one gives up.
	key_bindings::clock::time_point due{};
	// `job:wait`: the job, the generation it was at, a reference to its handle
	// (where the result is left), whether `due` applies, and how it ended.
	const job_record* joined = nullptr;
	std::uint32_t joined_generation = 0;
	int handle_ref = LUA_NOREF;
	bool has_due = false;
	bool timed_out = false;
	lesh_editor* editor = nullptr;
	// The buffer, copied out once per slice on the first read that needs bytes,
	// and kept: its capacity is what makes a warm read free.
	tl::small_string scratch;
	bool filled = false;
	bool suspended = false;
	std::uint64_t generation = 0;
	std::uint64_t order = 0;
	run_spec spec;
	run_outcome outcome;
};

struct key_bindings::view {
	slot* s = nullptr;
};

std::uint64_t key_bindings::lua_allocations() noexcept {
	return g_lua_allocations.load(std::memory_order_relaxed);
}

void key_bindings::count_lua_allocations(lua_State* L) {
	void* ud = nullptr;
	const lua_Alloc current = lua_getallocf(L, &ud);
	if (current == &counting_alloc)
		return;
	g_original_alloc = current;
	lua_setallocf(L, &counting_alloc, ud);
}

// --- the buffer view -------------------------------------------------------------

namespace {

key_bindings::slot& live_slot(lua_State* L) {
	auto* const v = static_cast<key_bindings::view*>(luaL_checkudata(L, 1, kViewMeta));
	if (v->s == nullptr || v->s->editor == nullptr)
		luaL_error(L, "buffer view used after its callback returned");
	return *v->s;
}

const tl::small_string& filled(key_bindings::slot& s) {
	if (!s.filled) {
		size_t length = 0;
		(void)lesh_buffer_get(s.editor, nullptr, 0, &length);
		s.scratch.resize(length);
		(void)lesh_buffer_get(s.editor, s.scratch.data(), s.scratch.size(), &length);
		s.filled = true;
	}
	return s.scratch;
}

lua_Integer check_index(lua_State* L, int at) {
	if (lua_type(L, at) != LUA_TNUMBER)
		luaL_error(L, "bad argument #%d: an integer index expected, got %s", at - 1,
		           luaL_typename(L, at));
	return lua_tointeger(L, at);
}

std::string_view check_text(lua_State* L, int at) {
	if (lua_type(L, at) != LUA_TSTRING)
		luaL_error(L, "bad argument #%d: a string expected, got %s", at - 1, luaL_typename(L, at));
	size_t n = 0;
	const char* s = lua_tolstring(L, at, &n);
	return {s, n};
}

// A 1-based Lua position to a 0-based byte offset, clamped.
size_t offset_of(lua_Integer i, size_t length) {
	if (i < 1)
		return 0;
	const auto at = static_cast<size_t>(i - 1);
	return at > length ? length : at;
}

int view_len(lua_State* L) {
	auto& s = live_slot(L);
	size_t n = 0;
	(void)lesh_buffer_length(s.editor, &n);
	lua_pushinteger(L, static_cast<lua_Integer>(n));
	return 1;
}

int view_cursor(lua_State* L) {
	auto& s = live_slot(L);
	size_t at = 0;
	(void)lesh_cursor_get(s.editor, &at);
	lua_pushinteger(L, static_cast<lua_Integer>(at + 1));
	return 1;
}

int view_byte(lua_State* L) {
	auto& s = live_slot(L);
	const lua_Integer i = check_index(L, 2);
	const tl::small_string& text = filled(s);
	if (i < 1 || static_cast<size_t>(i) > text.size()) {
		lua_pushnil(L);
		return 1;
	}
	lua_pushinteger(L, static_cast<unsigned char>(text[static_cast<size_t>(i - 1)]));
	return 1;
}

int view_has_prefix(lua_State* L) {
	auto& s = live_slot(L);
	const std::string_view prefix = check_text(L, 2);
	lua_pushboolean(L, std::string_view{filled(s)}.starts_with(prefix));
	return 1;
}

int view_text(lua_State* L) {
	auto& s = live_slot(L);
	const tl::small_string& text = filled(s);
	lua_pushlstring(L, text.data(), text.size());
	return 1;
}

int view_sub(lua_State* L) {
	auto& s = live_slot(L);
	const tl::small_string& text = filled(s);
	const auto n = static_cast<lua_Integer>(text.size());
	lua_Integer i = check_index(L, 2);
	lua_Integer j = lua_isnoneornil(L, 3) ? -1 : check_index(L, 3);
	// string.sub's rules: negative counts from the end, then clamp.
	if (i < 0)
		i = n + i + 1;
	if (j < 0)
		j = n + j + 1;
	if (i < 1)
		i = 1;
	if (j > n)
		j = n;
	if (i > j) {
		lua_pushliteral(L, "");
		return 1;
	}
	lua_pushlstring(L, text.data() + (i - 1), static_cast<size_t>(j - i + 1));
	return 1;
}

int view_insert(lua_State* L) {
	auto& s = live_slot(L);
	const std::string_view text = check_text(L, 2);
	size_t at = 0;
	(void)lesh_cursor_get(s.editor, &at);
	(void)lesh_buffer_replace(s.editor, at, at, text.data(), text.size());
	s.filled = false;
	return 0;
}

int view_replace(lua_State* L) {
	auto& s = live_slot(L);
	const lua_Integer i = check_index(L, 2);
	const lua_Integer j = check_index(L, 3);
	const std::string_view text = check_text(L, 4);
	size_t length = 0;
	(void)lesh_buffer_length(s.editor, &length);
	const size_t from = offset_of(i, length);
	const size_t to = j < i ? from : offset_of(j + 1, length);
	(void)lesh_buffer_replace(s.editor, from, to, text.data(), text.size());
	s.filled = false;
	return 0;
}

int view_set(lua_State* L) {
	auto& s = live_slot(L);
	const std::string_view text = check_text(L, 2);
	(void)lesh_buffer_set(s.editor, text.data(), text.size());
	s.filled = false;
	return 0;
}

int view_set_cursor(lua_State* L) {
	auto& s = live_slot(L);
	const lua_Integer i = check_index(L, 2);
	size_t length = 0;
	(void)lesh_buffer_length(s.editor, &length);
	(void)lesh_cursor_set(s.editor, offset_of(i, length));
	return 0;
}

int view_changed(lua_State* L) {
	auto& s = live_slot(L);
	std::uint64_t now = 0;
	(void)lesh_generation(s.editor, &now);
	lua_pushboolean(L, s.suspended && now != s.generation);
	return 1;
}

constexpr luaL_Reg kViewMethods[] = {
	{"len", view_len},       {"cursor", view_cursor},   {"byte", view_byte},
	{"has_prefix", view_has_prefix}, {"text", view_text},     {"sub", view_sub},
	{"insert", view_insert}, {"replace", view_replace}, {"set", view_set},
	{"set_cursor", view_set_cursor}, {"changed", view_changed},
};

// The last key of the invocation, as a code - which digit an `any_digit`
// binding was pressed with. Nil when the action did not come from a key.
void push_key(lua_State* L, const lesh_invocation* how) {
	if (how != nullptr && how->key != 0)
		lua_pushinteger(L, static_cast<lua_Integer>(how->key));
	else
		lua_pushnil(L);
}

void push_result(lua_State* L, const run_outcome& outcome) {
	lua_createtable(L, 0, 7);
	lua_pushinteger(L, outcome.code);
	lua_setfield(L, -2, "code");
	if (outcome.signal != 0) {
		{
			// Gone before the store, which can raise (#361).
			const tl::small_string name = signal_name(outcome.signal);
			lua_pushlstring(L, name.data(), name.size());
		}
		lua_setfield(L, -2, "signal");
	}
	lua_pushlstring(L, outcome.out.data(), outcome.out.size());
	lua_setfield(L, -2, "stdout");
	lua_pushlstring(L, outcome.err.data(), outcome.err.size());
	lua_setfield(L, -2, "stderr");
	lua_pushboolean(L, outcome.timed_out);
	lua_setfield(L, -2, "timed_out");
	lua_pushboolean(L, outcome.truncated);
	lua_setfield(L, -2, "truncated");
	lua_pushboolean(L, outcome.code == 0 && !outcome.timed_out);
	lua_setfield(L, -2, "ok");
}

} // namespace

// Pushes `lesh.run`'s answer: the result table, or `nil, err` when the program
// never started. Answers the number of values pushed.
int push_run_answer(lua_State* L, const run_outcome& outcome) {
	if (!outcome.started) {
		lua_pushnil(L);
		lua_pushlstring(L, outcome.error.data(), outcome.error.size());
		return 2;
	}
	push_result(L, outcome);
	return 1;
}

// --- the bindings -----------------------------------------------------------------

key_bindings::key_bindings(lua_State* L, ::lesh::runtime::shell_state& shell,
                           lesh_registry* registry) noexcept
	: _L(L), _shell(shell), _registry(registry) {}

key_bindings::~key_bindings() = default;  // the state owns every Lua object

std::int32_t key_bindings::register_action(lua_State* L, std::string_view name, int fn_index,
                                           std::string_view file, std::uint32_t line,
                                           std::string_view label) noexcept {
	const no_raise phase_two;
	if (_registry == nullptr)
		return LESH_ERR_NOTFOUND;
	if (!ensure_resume())
		return LESH_ERR_INVAL;
	// WHAT THE NAME RAN BEFORE, when it was one of these records (#315): it is
	// retired once this registration holds - its function let go, the record
	// kept for the next registration to reuse - so re-registering a name, as
	// every reload does, grows nothing. Not the record the registry's `.name`
	// original runs: that one is reachable for as long as the registry is.
	action_record* replaced = registered_record(name);
	if (replaced != nullptr) {
		// Scoped: gone before `luaL_ref` below, which can raise (#361).
		const tl::small_string original = "." + tl::small_string{name};
		if (registered_record(original) == replaced)
			replaced = nullptr;
	}
	action_record* recycled = nullptr;
	for (const tl::unique<action_record>& each : _actions)
		if (each->retired && each->live == 0) {
			recycled = each.get();
			break;
		}
	action_record& record = recycled != nullptr ? *recycled
	                                            : *_actions.emplace_back(tl::make_unique<action_record>());
	record.owner = this;
	record.retired = false;
	record.name.assign(name);
	record.label.assign(label.empty() ? name : label);
	record.file.assign(file);
	record.line = line;
	record.warned_slow = record.reported_error = false;
	record.registered_in = _reload_serial;
	record.serial = ++_next_touch;
	// A RELOAD (#277) puts back what the name ran before, and retires this
	// record: kept, since a key may be mid-dispatch through it, but nameless,
	// so `action_origin` finds the one that is registered again.
	journal* const j = reload_journal();
	if (j != nullptr)
		remember_action(*j, _registry, record.name, &record);
	const std::int32_t rc = lesh_action_register(_registry, record.name.c_str(), &run_action, &record);
	if (rc != LESH_OK) {
		retire(record);
		if (recycled == nullptr)
			_actions.pop_back();
		return rc;
	}
	lua_pushvalue(L, fn_index);
	record.fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	if (j != nullptr) {
		// Not when the name was registered again since: that retired this record.
		j->add(
			[this, at = &record, serial = record.serial](bool) {
				if (at->serial == serial && !at->retired)
					retire(*at);
				return true;
			});
		if (replaced != nullptr)
			j->done([this, replaced] { retire(*replaced); });
	} else if (replaced != nullptr) {
		retire(*replaced);
	}
	return LESH_OK;
}

void key_bindings::remove_actions_of(journal& j, std::string_view file, std::string_view folder) {
	for (const tl::unique<action_record>& each : _actions) {
		action_record& record = *each;
		if (record.retired || (record.file != file && !std::string_view{record.file}.starts_with(folder))
		    || registered_record(record.name) != &record)
			continue;
		lesh_action_fn fn = nullptr;
		void* userdata = nullptr;
		const tl::small_string original = "." + record.name;
		const bool shipped = lesh_action_lookup(_registry, original.c_str(), &fn, &userdata) == LESH_OK
		                     && userdata != &record;
		remember_action(j, _registry, record.name, shipped ? userdata : nullptr);
		if (shipped)
			(void)lesh_action_register(_registry, record.name.c_str(), fn, userdata);
		else
			(void)lesh_action_unregister(_registry, record.name.c_str());
		j.done([this, at = &record] { retire(*at); });
	}
}

journal* key_bindings::reload_journal() const noexcept {
	journal* at = _journal;
	if (at == nullptr || !at->plain() || current().kind == entry::config)
		return at;
	return at->reload();
}

namespace {

std::uint64_t hash_of(key_bindings::touch::what what, std::string_view name) noexcept {
	std::uint64_t hash = 14695981039346656037ull + what;
	for (const char c : name)
		hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
	return hash;
}

} // namespace

key_bindings::touch key_bindings::touched(touch::what what, std::string_view name) {
	const std::uint64_t hash = hash_of(what, name);
	touch mine{hash, ++_next_touch, 0, reload_journal()};
	for (touch& one : _touched)
		if (one.name == hash) {
			mine.before = one.by;
			one.by = mine.by;
			one.in = mine.in;
			return mine;
		}
	_touched.push_back(mine);
	return mine;
}

void key_bindings::keymap_used(std::string_view name, const journal* j) noexcept {
	const std::uint64_t hash = hash_of(touch::keymap, name);
	for (touch& one : _touched)
		if (one.name == hash && one.in != j) {
			one.by = ++_next_touch;
			one.in = j;
		}
}

bool key_bindings::untouched_since(const touch& mine) noexcept {
	for (touch& one : _touched)
		if (one.name == mine.name) {
			if (one.by != mine.by)
				return false;
			one.by = mine.before;
			return true;
		}
	return false;
}

key_bindings::key_before key_bindings::key_now(std::uint32_t map, const std::uint32_t* codes,
                                               std::size_t n) const {
	key_before now;
	now.map = map;
	now.codes.append(codes, n);
	char buffer[128];
	size_t length = 0;
	const int32_t rc = lesh_keymap_lookup_from(_registry, map, codes, n, buffer, sizeof buffer, &length,
	                                           &now.origin);
	if (rc == LESH_OK) {
		now.action.assign(buffer, length);
	} else if (rc == LESH_ERR_TOOSMALL) {
		now.action.resize(length);
		(void)lesh_keymap_lookup_from(_registry, map, codes, n, now.action.data(), length, &length,
		                              &now.origin);
	}
	return now;
}

void key_bindings::log_key(std::uint32_t map, const std::uint32_t* codes, std::size_t n) {
	if (_key_log != nullptr && _registry != nullptr && current().kind == entry::config)
		_key_log->push_back(key_now(map, codes, n));
}

void key_bindings::retire(action_record& record) {
	record.name.clear();
	luaL_unref(_L, LUA_REGISTRYINDEX, record.fn_ref);
	record.fn_ref = LUA_NOREF;
	record.retired = true;
}

key_bindings::action_record* key_bindings::registered_record(std::string_view name) const {
	lesh_action_fn fn = nullptr;
	void* userdata = nullptr;
	if (_registry == nullptr)
		return nullptr;
	const tl::nul_terminated c_name{name};  // on the stack: a lookup copies nothing to the heap
	if (lesh_action_lookup(_registry, c_name.c_str(), &fn, &userdata) != LESH_OK
	    || fn != &run_action)
		return nullptr;
	auto* const record = static_cast<action_record*>(userdata);
	return record->owner == this ? record : nullptr;
}

bool key_bindings::action_origin(std::string_view name, std::string_view& file,
                                 std::uint32_t& line) const {
	const action_record* const record = registered_record(name);
	if (record == nullptr)
		return false;
	file = record->file;
	line = record->line;
	return true;
}

std::string_view key_bindings::prior_function_action(std::string_view file, std::uint32_t line,
                                                     std::string_view label) const {
	// Registered by an earlier load: not stamped with this reload's serial.
	for (std::size_t i = _actions.size(); i-- > 0;) {
		const action_record& was = *_actions[i];
		if (was.registered_in == _reload_serial || !was.name.starts_with("lua_key_")
		    || was.line != line || was.file != file || was.label != label)
			continue;
		bool taken = false;
		for (std::size_t k = 0; k < _actions.size() && !taken; ++k)
			taken = _actions[k]->registered_in == _reload_serial && _actions[k]->name == was.name;
		if (!taken)
			return was.name;
	}
	return {};
}

bool key_bindings::ensure_resume() {
	if (_resume_registered)
		return true;
	if (_registry == nullptr)
		return false;
	const tl::small_string resume{kResumeAction};
	if (lesh_action_register(_registry, resume.c_str(), &resume_action, this) != LESH_OK)
		return false;
	_resume_registered = true;
	return true;
}

key_bindings::slot& key_bindings::idle_slot() {
	for (const tl::unique<slot>& each : _slots)
		if (each->at == slot::phase::idle)
			return *each;
	auto made = tl::make_unique<slot>();
	made->index = static_cast<std::uint32_t>(_slots.size());
	slot& s = *made;
	_slots.push_back(std::move(made));
	return s;
}

void key_bindings::push_view(slot& s) {
	// The thread, the view and the invocation table, made once per slot and
	// anchored in the registry. A slot is reused, so a warm call makes none.
	if (s.thread == nullptr) {
		s.thread = lua_newthread(_L);
		s.thread_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
	if (s.view_ref == LUA_NOREF) {
		auto* v = static_cast<view*>(lua_newuserdata(_L, sizeof(view)));
		v->s = &s;
		if (luaL_newmetatable(_L, kViewMeta) != 0) {
			lua_createtable(_L, 0, static_cast<int>(sizeof kViewMethods / sizeof kViewMethods[0]));
			for (const luaL_Reg& m : kViewMethods) {
				lua_pushcfunction(_L, m.func);
				lua_setfield(_L, -2, m.name);
			}
			lua_setfield(_L, -2, "__index");
		}
		lua_setmetatable(_L, -2);
		s.view_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
		lua_createtable(_L, 0, 2);
		s.inv_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
}

std::int32_t key_bindings::run_action(lesh_editor* editor, const lesh_invocation* how,
                                      void* record) {
	auto& action = *static_cast<action_record*>(record);
	key_bindings& self = *action.owner;
	std::uint32_t index = 0;
	lua_State* const co = self.begin(action, action.fn_ref, index);
	slot& s = *self._slots[index];
	self.push_view(s);
	lua_rawgeti(co, LUA_REGISTRYINDEX, s.view_ref);
	lua_rawgeti(co, LUA_REGISTRYINDEX, s.inv_ref);
	push_key(co, how);
	raw_set_field(co, -2, "key");
	if (how != nullptr && how->has_numeric_argument != 0)
		lua_pushinteger(co, static_cast<lua_Integer>(how->numeric_argument));
	else
		lua_pushnil(co);
	raw_set_field(co, -2, "count");
	return self.drive(s, editor, 2);
}

std::int32_t key_bindings::resume_action(lesh_editor* editor, const lesh_invocation* how,
                                         void* self_) {
	(void)how;
	key_bindings& self = *static_cast<key_bindings*>(self_);
	slot* next = nullptr;
	for (const tl::unique<slot>& each : self._slots)
		if (each->at == slot::phase::ready && (next == nullptr || each->order < next->order))
			next = each.get();
	if (next == nullptr)
		return LESH_OK;
	slot& s = *next;
	int answers = 0;
	if (s.owed == slot::answer::run)
		answers = push_run_answer(s.thread, s.outcome);
	else if (s.owed == slot::answer::status) {
		lua_pushinteger(s.thread, s.outcome.code);
		answers = 1;
	}
	else if (s.owed == slot::answer::sourced) {
		lua_pushboolean(s.thread, static_cast<int>(s.outcome.started));
		answers = 1;
		if (!s.outcome.started) {
			lua_pushlstring(s.thread, s.outcome.error.data(), s.outcome.error.size());
			answers = 2;
		}
	}
	else if (s.owed == slot::answer::job) {
		answers = jobs::push_wait_answer(s.thread, s.handle_ref, s.timed_out);
		luaL_unref(self._L, LUA_REGISTRYINDEX, s.handle_ref);
		s.handle_ref = LUA_NOREF;
	}
	return self.drive(s, editor, answers);
}

std::int32_t key_bindings::drive(slot& s, lesh_editor* editor, int nargs) {
	s.editor = editor;
	s.filled = false;
	s.at = slot::phase::running;
	const auto started = tl::steady_clock::now();
	int status = 0;
	bool cut = false;
	{
		const entered in{*this, entry::task, s.serial};
		status = protected_resume(s.thread, nargs);
		cut = status != 0 && status != LUA_YIELD && lua_running::interrupted();
	}
	// The line being typed stays, as when Ctrl-C ends the program a binding runs.
	if (cut && editor != nullptr)
		_shell.signals().discard_pending(SIGINT);
	time_slice(*s.origin, tl::steady_clock::now() - started);
	s.editor = nullptr;

	if (status == LUA_YIELD && s.at == slot::phase::requested) {
		lua_settop(s.thread, 0);
		++_waiting;
		s.order = ++_resume_order;
		if (_host != nullptr)
			_host->binding_suspended();
		return LESH_OK;
	}
	if (status == LUA_YIELD && (s.at == slot::phase::sleeping || s.at == slot::phase::joining)) {
		lua_settop(s.thread, 0);
		++_dormant;
		return LESH_OK;
	}
	if (status == 0) {
		lua_settop(s.thread, 0);
		end_task(s, false);
		return LESH_OK;
	}
	// AN ERROR, OR A YIELD NOTHING WILL RESUME. Either way the thread is done
	// for: a dead coroutine cannot be resumed, so the slot gets a new one.
	if (status == LUA_YIELD)
		report(*s.origin, "a coroutine yielded outside a lesh wait (lesh.run, lesh.sleep, "
		                  "job:wait); it was abandoned");
	else if (!cut) {
		const char* message = lua_tostring(s.thread, -1);
		report(*s.origin, message != nullptr ? message : "(error object is not a string)");
	}
	end_task(s, true);
	return LESH_OK;
}

void key_bindings::end_task(slot& s, bool replace_thread) {
	if (replace_thread) {
		luaL_unref(_L, LUA_REGISTRYINDEX, s.thread_ref);
		s.thread = lua_newthread(_L);
		s.thread_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
	if (s.origin != nullptr && s.origin->live > 0)
		--s.origin->live;
	s.origin = nullptr;
	s.at = slot::phase::idle;
	// REX'S RULE (#261): what the task started goes with it, unless detached.
	if (_jobs != nullptr)
		_jobs->end_scope(s.serial);
}

// --- tasks (#261) --------------------------------------------------------------

lua_State* key_bindings::begin(task_origin& origin, int fn_ref, std::uint32_t& index) {
	(void)ensure_resume();
	slot& s = idle_slot();
	if (s.thread == nullptr) {
		s.thread = lua_newthread(_L);
		s.thread_ref = luaL_ref(_L, LUA_REGISTRYINDEX);
	}
	// RUNNING FROM HERE, so a nested `begin` before `launch` takes another slot.
	s.at = slot::phase::running;
	s.owed = slot::answer::run;
	s.origin = &origin;
	s.serial = ++_next_serial;
	s.suspended = false;
	++origin.live;
	index = s.index;
	lua_State* const co = s.thread;
	lua_settop(co, 0);
	lua_rawgeti(co, LUA_REGISTRYINDEX, fn_ref);
	return co;
}

void key_bindings::launch(std::uint32_t index, lesh_editor* editor, int nargs) {
	(void)drive(*_slots[index], editor, nargs);
}

key_bindings::slot* key_bindings::running_slot(lua_State* L) const noexcept {
	for (const tl::unique<slot>& each : _slots)
		if (each->thread == L && each->at == slot::phase::running)
			return each.get();
	return nullptr;
}

context key_bindings::current() const noexcept {
	// A REACTOR'S LUA IS RUNNING when the guard names one (context.h): it is
	// set at the compute's entry and cleared at every park, so the host's own
	// value below is never the reactor's.
	if (reactors::running())
		return context{entry::reactor, false, 0};
	return _context;
}

// A WAIT THAT CANNOT YIELD changes nothing (#315). Under a C function that
// calls back into Lua - `table.sort`'s comparator, `string.gsub`'s replacement -
// the caller's `lua_yield` would raise, and a `pcall` around it would leave the
// slot marked as waiting while the task runs on. So the raise comes first, with
// the slot untouched. Nothing with a destructor is live here.
void key_bindings::raise_unless_yieldable(lua_State* L) {
	if (lua_isyieldable(L) == 0)
		luaL_error(L, "attempt to yield across C-call boundary");
}

bool key_bindings::sleep(lua_State* L, double ms) {
	slot* const s = running_slot(L);
	if (s == nullptr)
		return false;
	raise_unless_yieldable(L);
	s->at = slot::phase::sleeping;
	s->owed = slot::answer::none;
	s->due = clock::now()
	         + std::chrono::duration_cast<clock::duration>(
	             std::chrono::duration<double, std::milli>(ms > 0 ? ms : 0));
	return true;
}

void key_bindings::async(lua_State* L, int fn_index) noexcept {
	const no_raise phase_two;
	// THE CALLER'S LINE, read here rather than in Lua: `debug.getinfo` would
	// build a table per call, and a binding may start one per key. Level 1 is
	// the user's code: `lesh.async` is this C function, handed out as it is.
	lua_Debug ar;
	const char* file = "?";
	int line = 0;
	if (lua_getstack(L, 1, &ar) != 0 && lua_getinfo(L, "Sl", &ar) != 0) {
		file = ar.short_src;
		line = ar.currentline;
	}
	task_origin* origin = nullptr;
	for (const tl::unique<task_origin>& each : _async_origins)
		if (each->line == static_cast<std::uint32_t>(line) && each->file == file) {
			origin = each.get();
			break;
		}
	if (origin == nullptr) {
		origin = _async_origins.emplace_back(tl::make_unique<task_origin>()).get();
		origin->file = file;
		origin->line = static_cast<std::uint32_t>(line);
		origin->label = "lesh.async";
	}
	lua_pushvalue(L, fn_index);
	const int fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	std::uint32_t index = 0;
	(void)begin(*origin, fn_ref, index);
	// The thread holds the function now; the registry need not.
	luaL_unref(L, LUA_REGISTRYINDEX, fn_ref);
	launch(index, nullptr, 0);
}

bool key_bindings::join(lua_State* L, const job_record& job, int handle_index, double seconds) {
	slot* const s = running_slot(L);
	if (s == nullptr)
		return false;
	raise_unless_yieldable(L);
	s->at = slot::phase::joining;
	s->owed = slot::answer::job;
	s->joined = &job;
	s->joined_generation = job.generation;
	s->timed_out = false;
	s->has_due = seconds >= 0;
	if (s->has_due)
		s->due = clock::now()
		         + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(seconds));
	lua_pushvalue(L, handle_index);
	s->handle_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	return true;
}

std::optional<key_bindings::clock::time_point> key_bindings::next_due() const noexcept {
	if (_dormant == 0)
		return std::nullopt;
	std::optional<clock::time_point> soonest;
	for (const tl::unique<slot>& each : _slots) {
		const bool timed = each->at == slot::phase::sleeping
		                   || (each->at == slot::phase::joining && each->has_due);
		if (timed && (!soonest || each->due < *soonest))
			soonest = each->due;
	}
	return soonest;
}

void key_bindings::make_ready(slot& s) {
	s.at = slot::phase::ready;
	s.order = ++_resume_order;
}

std::size_t key_bindings::wake(clock::time_point now) {
	if (_dormant == 0)
		return 0;
	std::size_t woken = 0;
	for (const tl::unique<slot>& each : _slots) {
		slot& s = *each;
		bool over = false;
		if (s.at == slot::phase::sleeping)
			over = s.due <= now;
		else if (s.at == slot::phase::joining) {
			if (_jobs != nullptr && _jobs->finished(*s.joined, s.joined_generation))
				over = true;
			else if (s.has_due && s.due <= now)
				over = s.timed_out = true;
		}
		if (!over)
			continue;
		make_ready(s);
		--_dormant;
		++woken;
	}
	return woken;
}

void key_bindings::report(task_origin& action, std::string_view message) {
	// ONCE PER ORIGIN (ADR-0013 "errors"): a key pressed again repeats nothing.
	if (action.reported_error)
		return;
	action.reported_error = true;
	before_report();
	std::fprintf(stderr, "lesh: %.*s\n", static_cast<int>(message.size()), message.data());
	std::fflush(stderr);
}

void key_bindings::defer_keyboard_warning(std::string_view text) {
	// Once per text: a reload before the answer binds the same keys again.
	for (const tl::small_string& held : _keyboard_warnings)
		if (held == text)
			return;
	_keyboard_warnings.emplace_back(text);
}

std::size_t key_bindings::keyboard_answered(bool kitty) {
	std::size_t printed = 0;
	if (!kitty)
		for (const tl::small_string& held : _keyboard_warnings) {
			(void)lesh_report(::lesh::runtime::abi_handle(_shell), held.data(), held.size());
			++printed;
		}
	_keyboard_warnings.clear();
	return printed;
}

void key_bindings::time_slice(task_origin& action, std::chrono::steady_clock::duration took) {
	// UNDER A MILLISECOND - every ordinary binding - this is the whole cost:
	// a subtraction and a compare. The threshold is read only past it.
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(took).count();
	if (ms < 1 || action.warned_slow)
		return;
	std::uint64_t threshold = kDefaultBlockWarnMs;
	std::string_view value;
	if (_shell.lookup(kBlockWarnVariable, value)) {
		std::uint64_t parsed = 0;
		const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
		if (ec == std::errc{} && end == value.data() + value.size())
			threshold = parsed;
	}
	if (threshold == 0 || static_cast<std::uint64_t>(ms) < threshold)
		return;
	action.warned_slow = true;
	++_warnings;
	before_report();
	std::fprintf(stderr, "lesh: %s (%s:%u) blocked the line for %lld ms; use lesh.run (it doesn't block)\n",
	             action.label.c_str(), action.file.c_str(), action.line, static_cast<long long>(ms));
	std::fflush(stderr);
}

const run_outcome& key_bindings::run_now(lua_State* L) noexcept {
	const no_raise phase_two;
	_blocking_spec.clear();
	_blocking_outcome.clear();
	read_run_spec(L, _blocking_spec);
	{
		const lua_waiting wait;
		run_blocking(_blocking_spec, _shell, _blocking_outcome);
	}
	_blocking_spec.clear();
	return _blocking_outcome;
}

bool key_bindings::suspend_command(lua_State* L, std::string_view source, bool is_file) {
	if (_host == nullptr || lua_isyieldable(L) == 0)
		return false;
	slot* const each = running_slot(L);
	if (each == nullptr)
		return false;
	each->at = slot::phase::requested;
	each->owed = is_file ? slot::answer::sourced : slot::answer::status;
	each->spec.clear();
	each->spec.tty = true;
	each->spec.command.emplace(source);
	each->spec.command_is_file = is_file;
	return true;
}

bool key_bindings::suspend(lua_State* L, run_spec*& spec) {
	if (_host == nullptr)
		return false;
	slot* const each = running_slot(L);
	if (each == nullptr)
		return false;
	raise_unless_yieldable(L);
	each->at = slot::phase::requested;
	each->owed = slot::answer::run;
	each->spec.clear();
	spec = &each->spec;
	return true;
}

bool key_bindings::take_request(std::uint32_t& index, const run_spec*& spec,
                                std::uint64_t generation) {
	slot* oldest = nullptr;
	for (const tl::unique<slot>& each : _slots)
		if (each->at == slot::phase::requested && (oldest == nullptr || each->order < oldest->order))
			oldest = each.get();
	if (oldest == nullptr)
		return false;
	oldest->at = slot::phase::waiting;
	oldest->generation = generation;
	oldest->suspended = true;
	oldest->outcome.clear();
	index = oldest->index;
	spec = &oldest->spec;
	return true;
}

run_outcome& key_bindings::outcome_of(std::uint32_t index) { return _slots[index]->outcome; }

bool key_bindings::run_as_job(std::uint32_t index, const run_spec& spec) {
	slot& s = *_slots[index];
	job_record* made = nullptr;
	const std::int32_t rc = _jobs != nullptr ? _jobs->start_run(spec, s.serial, index, made)
	                                         : LESH_ERR_REFUSED;
	if (_waiting > 0)
		--_waiting;
	if (rc == LESH_OK) {
		s.at = slot::phase::joining;
		s.owed = slot::answer::run;
		s.joined = made;
		s.joined_generation = made->generation;
		s.has_due = false;
		s.timed_out = false;
		++_dormant;
		return true;
	}
	s.outcome.clear();
	if (rc == LESH_ERR_NOTFOUND && made != nullptr)
		std::swap(s.outcome, made->outcome);
	else
		s.outcome.error = rc == LESH_ERR_REFUSED && _jobs != nullptr ? "job limit (64) reached"
		                                                             : "no job table";
	make_ready(s);
	return false;
}

void key_bindings::run_over(std::uint32_t index, job_record& job) {
	slot& s = *_slots[index];
	if (s.at != slot::phase::joining || s.owed != slot::answer::run || s.joined != &job
	    || s.joined_generation != job.generation)
		return;
	if (!job.cancelled) {
		std::swap(s.outcome, job.outcome);
		return;
	}
	// A suspended coroutine cannot be unwound from here, and a fresh one is
	// cheaper than reasoning about one that is half-way through a call.
	s.outcome.clear();
	end_task(s, true);
	if (_dormant > 0)
		--_dormant;
}

void key_bindings::complete(std::uint32_t index, run_outcome& outcome) {
	slot& s = *_slots[index];
	if (&outcome != &s.outcome)
		std::swap(s.outcome, outcome);
	make_ready(s);
	if (_waiting > 0)
		--_waiting;
}

} // namespace lesh::lua
