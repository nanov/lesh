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
//
// AND EVERY OTHER LUA COROUTINE TOO (#261). A key binding is one kind of TASK:
// a slot's thread resumed with a function and its arguments. A timer's
// callback, a job's callback and `lesh.async`'s body are the others, started
// by `begin` and `launch` with no editor behind them. A task may wait in three
// ways, and each yields the coroutine out of a C function, never a fiber:
//
//   `job:wait`     until a job is over, or until its own timeout (`joining`);
//   `lesh.run`     the host runs the program (`requested`, `waiting`);
//   `lesh.sleep`   until an instant (`sleeping`);
//
// The host learns of the second and third by asking: `next_due` bounds its
// poll and `wake` moves every task whose wait is over to `ready`. Every resume
// is the same `lua_resume` action, so a waiting key binding comes back with a
// live editor and a timer comes back the same way. A task that ends - it
// returned, raised or was abandoned - stops the jobs it started unless they
// were detached (`jobs::end_scope`).

#include "lua/context.h"
#include "lua/run.h"
#include "lua/runaway_guard.h"
#include "lua/stdlib.h"
#include "lua/terminal.h"
#include "leshtl/clock.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <optional>
#include <string_view>
#include <utility>

struct lua_State;
typedef struct lesh_editor lesh_editor;
typedef struct lesh_registry lesh_registry;
typedef struct lesh_invocation lesh_invocation;

namespace lesh::runtime {
class shell_state;
}
namespace lesh::ui {
struct terminal_caps;
}

namespace lesh::lua {

class jobs;
struct job_record;
class reactors;
struct check_counts;
class journal;

// The name of the shell variable the duration warning reads.
// #262 names the settings; this is the one it should adopt or alias.
inline constexpr std::string_view kBlockWarnVariable = "LESH_KEY_BLOCK_WARN_MS";
inline constexpr std::uint64_t kDefaultBlockWarnMs = 100;

// The internal action the host dispatches to resume a binding whose request
// it completed.
inline constexpr std::string_view kResumeAction = "lua_resume";

// What `binding_host::write_clipboard` did (#410): written, or why not.
// `lesh.term.clipboard` returns `false` and a word for each of the last four.
enum class clipboard_outcome : std::uint8_t {
	written,
	no_terminal,   // a script, `lesh -c`, no tty, or the write failed
	too_large,     // over `ui::kClipboardLimit`
	not_supported, // the terminal said no (`ui::clipboard_refused`)
	turned_off,    // `lesh.terminal{ protocols = false }` (#410)
};

// What the host needs from the editor side it runs on.
class binding_host {
public:
	virtual ~binding_host() = default;
	LESH_TL_CLASS_HEAP
	// Whether the terminal reported the kitty keyboard protocol.
	[[nodiscard]] virtual bool kitty_keyboard() const noexcept = 0;
	// Whether the terminal has answered the protocol query at all (#281). Until
	// it has, `kitty_keyboard()`'s false means "not yet", not "no". A host with
	// no terminal to ask has its answer already.
	[[nodiscard]] virtual bool keyboard_answered() const noexcept { return true; }
	// Whether the terminal sends Ctrl-C as a key now, which nobody reads while
	// Lua runs; and to have it sent as SIGINT until the host's next turn (#423).
	[[nodiscard]] virtual bool interrupt_is_a_key() const noexcept { return false; }
	virtual void send_interrupts() noexcept {}
	// A binding suspended: a request is waiting in `take_request`. Called from
	// inside the action, so the host only notes it.
	virtual void binding_suspended() noexcept = 0;

	// THE TERMINAL (#410), for `lesh.term`. Null caps is a host that probes
	// nothing; the view then reads every field as unknown.
	[[nodiscard]] virtual const ui::terminal_caps* terminal_caps() const noexcept {
		return nullptr;
	}
	// `lesh.term.osc`: `ESC ] n ; text ST` written through the host's own
	// output - with the next frame while the editor is on screen, at once
	// otherwise. False when there is no terminal to write to. `text` is
	// already checked.
	virtual bool write_osc(std::uint32_t n, std::string_view text) {
		(void)n;
		(void)text;
		return false;
	}
	// `lesh.term.clipboard`: OSC 52 with `text` for the system clipboard,
	// where `write_osc` would put it. Anything but `written` wrote nothing.
	virtual clipboard_outcome write_clipboard(std::string_view text) {
		(void)text;
		return clipboard_outcome::no_terminal;
	}
	// `lesh.term.notify` (#409): a desktop notification in the host's form
	// (OSC 99, 777 or 9), where `write_osc` would put it. False with no
	// terminal or one with no known form.
	virtual bool write_notification(std::string_view title, std::string_view body) {
		(void)title;
		(void)body;
		return false;
	}
	// `lesh.term.progress` (#409): OSC 9;4 with `state` (0 remove, 1 value,
	// 2 error, 3 busy, 4 paused) and `percent` (-1 for none). False with no
	// terminal or one not known to read 9;4.
	virtual bool write_progress(std::uint8_t state, int percent) {
		(void)state;
		(void)percent;
		return false;
	}
	// A `lesh.on` subscription was made (`seq` is its place in the order), so
	// the host can deliver what already happened (`term_caps`) or turn on what
	// the event needs (mode 2031 for `color_scheme`).
	virtual void hook_subscribed(std::uint32_t event, std::size_t seq) noexcept {
		(void)event;
		(void)seq;
	}
	// A line for the user is about to go to stderr (#540). At the prompt the frame makes
	// room, and is drawn again below it.
	virtual void before_report() {}
};

// WHERE A TASK CAME FROM: what a report and the duration warning name, and how
// many of its tasks are alive. An action, a timer, a call site of `lesh.async`
// or a job each own one; the task holds a pointer to it.
struct task_origin {
	tl::small_string label;
	tl::small_string file;
	std::uint32_t line = 0;
	bool warned_slow = false;
	bool reported_error = false;
	// Tasks started from here that have not ended - a timer does not start a
	// second one over a first that is still waiting.
	std::uint32_t live = 0;
};

class key_bindings {
public:
	using clock = tl::steady_clock;

	key_bindings(lua_State* L, ::lesh::runtime::shell_state& shell, lesh_registry* registry) noexcept;
	~key_bindings();

	key_bindings(const key_bindings&) = delete;
	key_bindings& operator=(const key_bindings&) = delete;

	void set_host(binding_host* host) noexcept { _host = host; }
	[[nodiscard]] binding_host* host() const noexcept { return _host; }
	// Before anything is written to stderr for the user: the line being typed makes room.
	void before_report() const {
		if (_host != nullptr)
			_host->before_report();
	}
	// The main state, which outlives every thread a reference was taken on.
	[[nodiscard]] lua_State* main_state() const noexcept { return _L; }
	[[nodiscard]] lesh_registry* registry() const noexcept { return _registry; }
	void set_registry(lesh_registry* registry) noexcept {
		if (registry != _registry)
			_resume_registered = false;
		_registry = registry;
	}
	// The terminal integration's settings (#405), or null with no host.
	[[nodiscard]] terminal_settings* terminal() const noexcept { return _terminal; }
	void set_terminal(terminal_settings* settings) noexcept { _terminal = settings; }
	// The `lua_resume` action, registered once per registry. False with none.
	bool ensure_resume();
	[[nodiscard]] ::lesh::runtime::shell_state& shell() noexcept { return _shell; }

	// `lesh.api.action_register(name, fn, desc, file, line, label)`: the
	// function at `fn_index` becomes action `name`. LESH_OK or the registry's
	// status.
	std::int32_t register_action(lua_State* L, std::string_view name, int fn_index,
	                             std::string_view file, std::uint32_t line, std::string_view label) noexcept;

	// The actions that came from `file` or a file below `folder`, unregistered (#540):
	// what the name ran before lesh.action took it is lesh's own of that name, or none.
	void remove_actions_of(journal& j, std::string_view file, std::string_view folder);

	// Where the Lua action registered as `name` most recently came from
	// (#277). False when no Lua action has that name.
	bool action_origin(std::string_view name, std::string_view& file, std::uint32_t& line) const;

	// THE CURRENT CONTEXT (#316, context.h): what kind of entry the running Lua
	// came in by. A reactor's is read off the runaway guard; every other entry
	// sets it with an `entered` and puts it back on the way out.
	[[nodiscard]] context current() const noexcept;
	// CONFIG TIME (#277): a config load is on the stack. What `lesh.lazy` asks:
	// it is config-only.
	[[nodiscard]] bool in_config() const noexcept { return current().loading; }
	// The context an entry of `kind` sets: `loading` inherited from the one it
	// is entered from, `scope` as given.
	[[nodiscard]] context nested(entry kind, std::uint64_t scope) const noexcept {
		return context{kind, kind == entry::config || _context.loading, scope};
	}

	// A dry run's counts (#277, check.h): non-null while `leshper lua check`
	// runs a config, which is when the verbs count and the ones that reach
	// outside the process are stubbed.
	void set_check(check_counts* counts) noexcept { _check = counts; }
	[[nodiscard]] check_counts* check() const noexcept { return _check; }

	// A RELOAD'S JOURNAL (#277, reload.h): non-null while `lesh.reload` runs a
	// config, which is when every setter records how to undo its write first.
	// A plugin's load attaches one of its own for as long as it runs (#540).
	void set_journal(journal* j) noexcept { _journal = j; }
	// The one a write made now belongs to, or null. That of a load is only the load's
	// own: a hook or a builtin that the load's `lesh.cmd` ran writes for itself.
	[[nodiscard]] journal* reload_journal() const noexcept;
	[[nodiscard]] journal* attached_journal() const noexcept { return _journal; }

	// WHO WROTE LAST, for the tables whose values cannot be compared (#540): a keymap
	// as a whole, a prompt surface or module, a panel. While a journal is attached,
	// each write of one says so with `touched`; the undo of a load asks whether its
	// write is still the last, and then forgets it.
	struct touch {
		enum what : std::uint8_t { keymap, surface, module, panel };
		std::uint64_t name = 0;
		std::uint64_t by = 0;
		std::uint64_t before = 0;
		const journal* in = nullptr; // what recorded it
	};
	touch touched(touch::what what, std::string_view name);
	// A key bound in the keymap `name` under `j`: a write of the keymap when somebody
	// else made it since a load began. That load's undo must not take the map away.
	void keymap_used(std::string_view name, const journal* j) noexcept;
	[[nodiscard]] bool untouched_since(const touch& mine) noexcept;
	void forget_touches() noexcept { _touched.clear(); }
	[[nodiscard]] bool has_touches() const noexcept { return !_touched.empty(); }

	// WHAT EACH KEY RAN before a plugin of the user's own bound it (#540), for the
	// reload that takes the plugin back. Written where such a load set a list.
	struct key_before {
		std::uint32_t map = 0;
		tl::vector<std::uint32_t> codes;
		tl::small_string action;
		std::uint64_t origin = 0;
	};
	[[nodiscard]] key_before key_now(std::uint32_t map, const std::uint32_t* codes, std::size_t n) const;
	// Answers the list that was set.
	tl::vector<key_before>* set_key_log(tl::vector<key_before>* log) noexcept {
		return std::exchange(_key_log, log);
	}
	void log_key(std::uint32_t map, const std::uint32_t* codes, std::size_t n);
	// The actions registered before the reload began (#277), and, among them,
	// the `lua_key_<n>` a function bound at `file:line` for `label` was given
	// that this reload has not registered again: the name the same statement's
	// new function reuses. Empty when there is none.
	void begin_reload() noexcept { ++_reload_serial; }
	[[nodiscard]] std::string_view prior_function_action(std::string_view file, std::uint32_t line,
	                                                     std::string_view label) const;

	// WHICH CONFIG LOAD IS RUNNING (#277): the generation of init.lua's run -
	// the startup one or a reload's - while its file runs, 0 otherwise (a lazy
	// module's load included). A timer started outside a task while it is set
	// belongs to that load, and the next successful reload stops it.
	void set_config_load(std::uint32_t generation) noexcept { _config_load = generation; }
	[[nodiscard]] std::uint32_t config_load() const noexcept { return _config_load; }

	// --- the host's side of a suspension -----------------------------------

	// The oldest request a suspended binding made that the host has not taken.
	// `generation` is the buffer's generation now, once the action that
	// yielded has committed - what `buf:changed()` compares with on resume.
	[[nodiscard]] bool take_request(std::uint32_t& slot, const run_spec*& spec,
	                                std::uint64_t generation);
	// The host finished the request: `outcome` is moved into the slot, which is
	// now ready, and the host dispatches `lua_resume` once for it.
	void complete(std::uint32_t slot, run_outcome& outcome);
	// The outcome storage for `slot`, for a host that fills it in place.
	[[nodiscard]] run_outcome& outcome_of(std::uint32_t slot);
	// THE ONE CHILD-PROCESS PATH (#316): the request a binding made, run as a
	// job (jobs.h, `job_source::run`) owned by its task, which waits on it as
	// `job:wait` does. True when it started; false when the answer - `nil, err`
	// - is already in the slot, which is ready and owes one `lua_resume`.
	bool run_as_job(std::uint32_t slot, const run_spec& spec);
	// The run `job` that `slot` waits on is over: its outcome is moved into
	// the slot - `wake` finds it ready - or, when a Ctrl-C reached it, the task
	// is dropped. Nothing when the slot no longer waits on that job (its task
	// ended another way and the slot may be someone else's).
	void run_over(std::uint32_t slot, job_record& job);
	[[nodiscard]] std::size_t waiting() const noexcept { return _waiting; }

	// --- called from Lua ----------------------------------------------------

	// `lesh.api.run`: when `L` is a binding's coroutine and a host is attached,
	// stores the spec and answers true - the caller then yields. Else false, and
	// the caller runs it blocking.
	bool suspend(lua_State* L, run_spec*& spec);
	// `lesh.cmd` (#316): the same suspension for shell code, which the host
	// runs on the terminal - the frame erased and the editor parked, as for
	// `bind -x` - and answers with its status. False, and the caller runs it in
	// place, with no host, outside a task, or where the coroutine cannot yield.
	// With `is_file`, `source` is `lesh.source`'s path.
	bool suspend_command(lua_State* L, std::string_view source, bool is_file = false);
	// `lesh.api.run` with no host to suspend to (#361): reads the spec at
	// arguments 1 and 2 and runs it to its end, into a buffer this keeps. Phase
	// 2 of the binding: never raises, and nothing it makes outlives it but the
	// answer, which the binding pushes from here.
	const run_outcome& run_now(lua_State* L) noexcept;
	// The view method table's implementations reach the slot through this.
	struct slot;
	struct view;

	// `lesh.sleep(ms)`: when `L` is a running task, it sleeps until `ms` from
	// now and the caller yields. False outside a task, and the caller raises.
	bool sleep(lua_State* L, double ms);
	// `job:wait([seconds])` (#261): the task waits for `job` - whose handle is
	// at `handle_index` - to be over, or for `seconds` when not negative. False
	// outside a task.
	bool join(lua_State* L, const job_record& job, int handle_index, double seconds);
	// A fresh scope, from the same counter as task serials: a hook's or a
	// builtin's call, for the jobs it starts.
	std::uint64_t new_scope() noexcept { return ++_next_serial; }
	void set_jobs(jobs* owner) noexcept { _jobs = owner; }
	// `lesh.reactor` (#261).
	void set_reactors(reactors* owner) noexcept { _reactors = owner; }
	[[nodiscard]] reactors* lua_reactors() const noexcept { return _reactors; }
	// Whether `L` is a running task's own coroutine: what a wait asks before it
	// yields, since only that coroutine's yield reaches the loop.
	[[nodiscard]] bool in_task(lua_State* L) const noexcept { return running_slot(L) != nullptr; }

	// --- starting a task (#261) ----------------------------------------------

	// An idle slot, its thread cleared and `fn_ref`'s function pushed on it;
	// push the arguments on the answer and `launch`. Nothing allocates warm.
	lua_State* begin(task_origin& origin, int fn_ref, std::uint32_t& slot);
	// Runs it to its end or its first wait. `editor` may be null.
	void launch(std::uint32_t slot, lesh_editor* editor, int nargs);
	// `lesh.async(fn)`: the function at `fn_index` as a task, started now.
	void async(lua_State* L, int fn_index) noexcept;

	// --- the host's side of the waits (#261) ---------------------------------

	// The soonest instant a sleeping or joining task must be looked at again.
	[[nodiscard]] std::optional<clock::time_point> next_due() const noexcept;
	// Every task whose wait is over moves to `ready`; answers how many did,
	// each owing one `lua_resume`.
	std::size_t wake(clock::time_point now);
	// Tasks waiting in `lesh.sleep` or `job:wait`.
	[[nodiscard]] std::size_t dormant() const noexcept { return _dormant; }

	// --- the keyboard protocol's answer (#281) ---------------------------------

	// A Ctrl+Shift+letter binding made before the terminal answered: the
	// warning `text` is held, once per distinct text, until the answer.
	void defer_keyboard_warning(std::string_view text);
	// The terminal answered. Legacy prints every held warning; kitty drops them.
	// Answers how many were printed.
	std::size_t keyboard_answered(bool kitty);
	[[nodiscard]] std::size_t deferred_keyboard_warnings() const noexcept {
		return _keyboard_warnings.size();
	}

	// How many times a warning was printed, for tests.
	[[nodiscard]] std::size_t warnings() const noexcept { return _warnings; }
	// The Lua action records kept (#315), for tests.
	[[nodiscard]] std::size_t action_records() const noexcept { return _actions.size(); }

	// The process-wide count of Lua allocations, for the allocation tests:
	// every allocation the Lua heap made, so "lesh's side" is the rest.
	static std::uint64_t lua_allocations() noexcept;
	static void count_lua_allocations(lua_State* L);

private:
	struct action_record;

	static std::int32_t run_action(lesh_editor* editor, const lesh_invocation* how, void* record);
	static std::int32_t resume_action(lesh_editor* editor, const lesh_invocation* how, void* self);

	static void raise_unless_yieldable(lua_State* L);
	// The record `name` is registered to, when it is one of this object's.
	[[nodiscard]] action_record* registered_record(std::string_view name) const;
	void retire(action_record& record);
	slot& idle_slot();
	std::int32_t drive(slot& s, lesh_editor* editor, int nargs);
	void push_view(slot& s);
	// The task in `s` is over: its origin's count, its jobs, its thread.
	void end_task(slot& s, bool replace_thread);
	slot* running_slot(lua_State* L) const noexcept;
	void make_ready(slot& s);
	void report(task_origin& origin, std::string_view message);
	void time_slice(task_origin& origin, std::chrono::steady_clock::duration took);

	lua_State* _L;
	::lesh::runtime::shell_state& _shell;
	lesh_registry* _registry;
	binding_host* _host = nullptr;
	terminal_settings* _terminal = nullptr;
	tl::vector<tl::unique<action_record>> _actions;
	tl::vector<tl::unique<slot>> _slots;
	// `lesh.async`'s origins, one per call site, found by file and line.
	tl::vector<tl::unique<task_origin>> _async_origins;
	tl::vector<tl::small_string> _keyboard_warnings;
	jobs* _jobs = nullptr;
	reactors* _reactors = nullptr;
	std::uint64_t _next_serial = 0;
	std::size_t _dormant = 0;
	std::size_t _waiting = 0;
	std::size_t _warnings = 0;
	std::uint64_t _resume_order = 0;
	bool _resume_registered = false;
	// `run_now`'s spec and answer, reused.
	run_spec _blocking_spec;
	run_outcome _blocking_outcome;
	context _context;
	friend class entered;
	check_counts* _check = nullptr;
	journal* _journal = nullptr;
	tl::vector<touch> _touched;
	std::uint64_t _next_touch = 0;
	tl::vector<key_before>* _key_log = nullptr;
	std::uint32_t _reload_serial = 0;
	std::uint32_t _config_load = 0;
};

// AN ENTRY INTO LUA (#316): sets the context for as long as it lives and puts
// the outer one back. Every place the shell calls Lua makes one around its
// protected call, except a reactor (context.h). No raise crosses it: it lives
// in the C++ frame around the `lua_pcall` or `lua_resume`.
class entered {
public:
	entered(key_bindings& hub, entry kind, std::uint64_t scope = 0) noexcept
		: _hub(hub), _outer(hub._context), _running(hub._L, hub._host) {
		hub._context = hub.nested(kind, scope);
	}
	~entered() {
		_hub._context = _outer;
		flush_lua_stdout();
	}
	entered(const entered&) = delete;
	entered& operator=(const entered&) = delete;

	[[nodiscard]] std::uint64_t scope() const noexcept { return _hub._context.scope; }

private:
	key_bindings& _hub;
	context _outer;
	lua_running _running;
};

} // namespace lesh::lua
