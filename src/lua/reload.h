#pragma once

#include "leshtl/function.h"
#include "leshtl/vector.h"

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
// Config time only. Undo and done steps are called from C and never raise.

#include <cstddef>
#include <cstdint>
#include <string_view>

typedef struct lesh_registry lesh_registry;
typedef struct lesh_shell lesh_shell;

namespace lesh::lua {

class journal {
public:
	// `generation` is the load this reload attempt would become: the tag on
	// the timers it starts outside a task.
	explicit journal(std::uint32_t generation) noexcept : _generation(generation) {}
	~journal() = default;

	journal(const journal&) = delete;
	journal& operator=(const journal&) = delete;

	void undo(tl::function<void()> step) { _undo.push_back(std::move(step)); }
	void done(tl::function<void()> step) { _done.push_back(std::move(step)); }

	// Each runs its steps once and clears both lists.
	void commit();
	void rollback();

	[[nodiscard]] std::uint32_t generation() const noexcept { return _generation; }

	// Warnings the reload printed (`lesh.api.report`): `leshper lua reload`'s
	// exit status 1.
	std::size_t warnings = 0;

private:
	std::uint32_t _generation;
	tl::vector<tl::function<void()>> _undo;
	tl::vector<tl::function<void()>> _done;
};

// The journal entries for the editor's and the shell's tables, recorded BEFORE
// the write they undo. Each reads the current value through the ABI and
// records the verb that writes it back.

// What `codes` run in keymap `map`, and with which origin; the undo unbinds
// them and binds that back.
void remember_key(journal& j, lesh_registry* registry, std::uint32_t map,
                  const std::uint32_t* codes, std::size_t n);
// What action `name` is registered to, or that none is; the undo registers it
// back or unregisters the name.
void remember_action(journal& j, lesh_registry* registry, std::string_view name);
// Keymap `name` as it is (copied aside under a hidden name), or that there is
// none; the undo copies it back or deletes it.
void remember_keymap(journal& j, lesh_registry* registry, std::string_view name);
// The builtin row `name` holds, or that none does; the undo puts it back or
// unregisters the name.
void remember_builtin(journal& j, lesh_shell* shell, std::string_view name);
// What reactor `name` is registered to, or that none is.
void remember_reactor(journal& j, lesh_registry* registry, std::string_view name);

} // namespace lesh::lua
