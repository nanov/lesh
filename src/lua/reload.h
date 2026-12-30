#pragma once

// A config reload's journal (#277, ADR-0013 "Reload keeps the last good
// config"): `lesh.reload()` and `leshper lua reload`.
//
// THE NEW FILE RUNS LIVE, AND EVERY WRITE IT MAKES IS JOURNALLED FIRST. Each
// setter, while a journal is attached to the key bindings, records how to put
// back what it is about to replace - an option's old value, a key's old action
// and origin, the action a name was registered to, a prompt surface's compiled
// program - before it writes. A file that runs to its end COMMITS: the
// journal's `done` steps run (the old values it kept are released, the hooks
// and timers the new file replaces go). A file that raises ROLLS BACK: the
// `undo` steps run newest first, and every table is as it was before the
// reload began.
//
// WHY UNDO AND NOT A SHADOW TABLE. Running live is what makes a reload see its
// own writes (`lesh.opt.x = true` then `if lesh.opt.x`), and what lets
// `lesh.cmd` run as it does at startup - it reads the shell the file has built
// so far. And keying each entry by what the Lua verb wrote, rather than copying
// whole tables, is what leaves `lesh.cmd`'s own effects alone: a rollback puts
// back the names the file set through `lesh.*`, never a variable, alias or
// binding that only shell code changed (owner, #277: `lesh.cmd` is not rolled
// back). `lesh.run` and `lesh.job` reach outside the process and are not either.
//
// OVERLAY (owner, #277). A commit does not remove what the old config set and
// the new one does not; that stays until a restart, as when Neovim re-sources
// its init.lua. Three kinds are matched across loads so a reload does not
// double them (the orchestrator's rules, #277): a hook is replaced by one from
// the same file:line and event; a reactor or an action by its name; and a
// timer the previous load started outside any task is stopped when the new
// load started one from the same file - init.lua's always, since it ran again
// (#315, timers.h). Jobs are left alone (#261: a config-time job belongs to
// the session).
//
// THE LOAD OF ONE PLUGIN HAS ONE TOO (#540). `lesh.lazy` and `lesh.plugins` load a
// file when it is first needed, long after init.lua, and a file that raises half way
// must leave nothing behind: its writes go through the same journal, of the kind
// `plain()`. Three things differ from a reload's.
//
//   ONLY ITS OWN WRITES. A load can run shell code with `lesh.cmd`, and through that
//     another plugin's load or the user's hook, which write on their own account.
//     `key_bindings::reload_journal` therefore answers a load's journal only to the
//     load itself.
//   ONLY WHAT IS STILL ITS OWN. Each step of its rollback compares first, and leaves
//     alone what somebody else has written over since. A reload puts back the whole
//     table, whoever wrote.
//   INSIDE A RELOAD it is part of that: committed, its steps go to the reload, which
//     may still undo them; and so does a step the comparison left alone.
//
// Config time only. Undo and done steps are called from C and never raise.

#include "leshtl/function.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

typedef struct lesh_registry lesh_registry;
typedef struct lesh_shell lesh_shell;

namespace lesh::lua {

class key_bindings;

class journal {
public:
	// Of a reload. `generation` is the load this reload attempt would become: the tag
	// on the timers it starts outside a task.
	explicit journal(std::uint32_t generation) noexcept : _generation(generation) {}
	// Of one plugin's load, begun while `outer`, which may be null, was attached.
	explicit journal(journal* outer) noexcept : _outer(outer), _plain(true) {}
	~journal() = default;

	journal(const journal&) = delete;
	journal& operator=(const journal&) = delete;

	// Puts a value back. With `guarded` only if it is still the one the load wrote;
	// answers false when it left it.
	using step = tl::function<bool(bool guarded)>;

	// `undo` is for a rollback and `done`, which may be empty, lets go what it kept.
	// Exactly one of the two takes effect.
	void add(step undo, tl::function<void()> done = {}) {
		_entries.push_back({++_serial, std::move(undo), std::move(done)});
	}
	// One that nobody else can have written over.
	void undo(tl::function<void()> put_back) {
		add([put_back = std::move(put_back)](bool) mutable {
			put_back();
			return true;
		});
	}
	void done(tl::function<void()> let_go) { add({}, std::move(let_go)); }

	// Each runs its steps once and clears the list.
	void commit();
	void rollback();

	[[nodiscard]] std::uint32_t generation() const noexcept { return _generation; }
	[[nodiscard]] bool plain() const noexcept { return _plain; }
	[[nodiscard]] journal* outer() const noexcept { return _outer; }
	// The reload a load runs in, or null.
	[[nodiscard]] journal* reload() noexcept;

	// Warnings the reload printed (`lesh.api.report`): `leshper lua reload`'s
	// exit status 1.
	std::size_t warnings = 0;

private:
	struct entry {
		std::uint64_t at;
		step undo;
		tl::function<void()> done;
	};
	void take(entry one);

	// Of every step there is, so that those a load hands to its reload keep their place.
	static inline std::uint64_t _serial = 0;
	std::uint32_t _generation = 0;
	journal* _outer = nullptr;
	bool _plain = false;
	tl::vector<entry> _entries;
};

// The journal entries for the editor's and the shell's tables, recorded BEFORE
// the write they undo. Each reads the current value through the ABI and
// records the verb that writes it back. Those that take what is about to be written
// compare with it when they are guarded.

// What `codes` run in keymap `map`, and with which origin; the undo unbinds
// them and binds that back. `written` is the action's id, 0 for none.
void remember_key(journal& j, lesh_registry* registry, std::uint32_t map,
                  const std::uint32_t* codes, std::size_t n, std::uint32_t written);
// What action `name` is registered to, or that none is; the undo registers it
// back or unregisters the name. `written` is the new one's userdata, null for none.
void remember_action(journal& j, lesh_registry* registry, std::string_view name,
                     const void* written);
// Keymap `name` as it is (copied aside under a hidden name), or that there is
// none; the undo copies it back or deletes it.
void remember_keymap(journal& j, key_bindings& tasks, std::string_view name);
// The builtin row `name` holds, or that none does; the undo puts it back or
// unregisters the name.
void remember_builtin(journal& j, lesh_shell* shell, std::string_view name, const void* written);
[[nodiscard]] journal::step builtin_row(lesh_shell* shell, std::string_view name, const void* written);
// What reactor `name` is registered to, or that none is.
[[nodiscard]] journal::step reactor_row(lesh_registry* registry, std::string_view name);

} // namespace lesh::lua
