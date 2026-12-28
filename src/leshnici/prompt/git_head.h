#pragma once

// THE BUDGETED GIT HEAD READER (#157, spec §6.10): what branch is this, in a
// bounded number of syscalls, with `git` itself as the correctness fallback.
//
// §6.10 puts two rules on the prompt's floor and this file is where they meet.
// **Built-in modules never `exec`** - starship's 10-50 ms is `node --version`
// -class spawns, and a prompt that pays a process per draw has no floor at all -
// so the branch is read the way git wrote it: `.git/HEAD` is a file, a ref is a
// file, and the answer is three `open`s deep. And **anything touching the
// filesystem is budgeted**, because those three files may live on an NFS mount
// or `/mnt/c`, where an `open` is not a memory access and the prompt would
// otherwise wait for it. The budget converts a slow mount into an omitted
// segment rather than a stalled prompt: v1 has no patch-in (that is #156's), so
// a probe that runs out of time answers "no repo here" and the group holding the
// module renders as nothing.
//
// WHY THE FALLBACK EXISTS, AND WHY IT IS AN EXEC. Hand-rolling a ref lookup
// buys the floor and costs the guarantee that we understand every layout git
// can write. Reftable is already real; a future `.git` shape is certain. The
// resolution is not to guess: an unrecognized layout is answered by spawning
// `git branch --show-current`, which is by construction the right answer,
// slowly. **Wrong must be impossible; slow may be rare.** So every step below
// that cannot be read with confidence exits to the fallback rather than
// producing a plausible branch name - a prompt that says `main` when HEAD is
// somewhere else is worse than a prompt that says nothing, and much worse than
// one that took 8 ms once.
//
// That is also why the fallback is not "the same reader, more permissive". It
// is a different implementation - git's own - reached by a route that shares no
// code with the fast path, so a defect in the parsing here cannot also be a
// defect in its own fallback.
//
// WHAT THIS FILE IS NOT. It is not a module, and it holds no prompt machinery:
// no element, no status, no arena, no registry. §6.10's `git` module is a
// function of state into a sink and it will CALL this; keeping the two apart is
// what lets the reader be tested against real directories on disk while the
// composer is tested against fake modules. It also reaches for nothing above
// the substrate - no `shell_knowledge`, no runtime header - because the one
// shell fact it needs is a directory, which the module passes in.
//
// PURE, in the sense that matters for a thing running on the loop thread at
// prompt frequency: no global state, no `chdir`, no environment read, no cached
// answer between calls, and no exception out (an I/O error is an answer here,
// not a throw). Two threads may call it at once on different directories.
// `git_head_cache` below is the stateful layer over it (#247), and the module
// reads through that.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "substrate/file_watch.h"
#include "ui/local_paths.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshnici::prompt {

// What HEAD says, in the vocabulary a prompt segment renders.
//
// `found` is the group's vote and the only field a caller must consult first:
// false means "render nothing", whatever the reason - not a repo, an
// unrecognized layout with the fallback declined or failed, or the budget spent.
// Only the first of those is told apart, as `nowhere`: git's marks go with the
// repository they were about (#520), and stay where the look merely failed.
//
// The three states a `found` answer can be in are readable without a flag for
// each: a branch (`branch` set), a detached HEAD (`detached`, `short_sha` set),
// and an unborn branch (`branch` set, `short_sha` empty - a fresh `git init`
// before its first commit, which is a repo and does have a branch).
struct git_head {
	bool found = false;      // inside a git repo, and the head was read
	bool nowhere = false;    // no `.git` up to the root
	bool detached = false;
	tl::small_string branch;      // symbolic HEAD: name after refs/heads/, or the full refname when it is not under refs/heads/; empty when detached
	tl::small_string short_sha;   // detached: always (first 7 hex); symbolic: when the ref resolves (loose or packed); empty for an unborn branch
};

// The knobs, all three of which exist for a reason a test can name.
struct git_probe_options {
	std::uint32_t budget_ms = 50;   // the whole probe's deadline, spawn included
	bool allow_spawn = true;        // false: unrecognized layout answers not-found instead of exec'ing
	const char* git_command = "git";  // what the fallback execs; a test points it at a stub
};

// Reads the head of the repository containing `directory`.
//
// `directory` is used two ways and they are not the same path: the walk for
// `.git` starts there, and the fallback execs `git -C <directory>`. Passing the
// shell's `$PWD` is the intended call. An ABSOLUTE path is expected - the walk
// climbs by trimming components off the string, so a relative path is searched
// only within itself and never above the process's working directory, because
// resolving it would mean reading `getcwd()` and this function reads no process
// state at all.
//
// Never throws. Never blocks longer than `options.budget_ms`, counted from
// entry across every `stat`, every read and both possible spawns. A
// `budget_ms` of 0 is a deadline already past: the answer is not-found and the
// filesystem is not touched.
[[nodiscard]] git_head read_git_head(std::string_view directory, const git_probe_options& options = {});

// THE CACHE OVER IT (#247): the same answer, read again only when the disk says
// it may have changed.
//
// A miss resolves as `read_git_head` does and, from the second read of a
// directory on (#354: the first prompt does not wait for it), when the answer came from the
// fast path (a branch, a detached head, an unborn branch, or no repository at
// all), puts a `file_watch` on every directory that answer depends on: each
// directory the discovery walk looked for `.git` in, the gitdir, the common dir
// and the loose ref's directory. They are DIRECTORIES because git writes HEAD,
// refs and `packed-refs` by renaming a lock file over them, and a watch on the
// old file would never hear it. A hit is then one non-blocking `drain` - a
// zero-timeout `kevent` on macOS, a `read` that answers EAGAIN on Linux - with no
// path built, no file opened and no allocation.
//
// THE DRAIN IS HERE, AT THE READ, and not on the loop's `watch` topic. A `git
// checkout` typed in this shell queues its event before the command exits, and
// the prompt drawn after it can come before any poll of the loop (in
// `LESH_EXECUTION=inline` there is no poll during the command at all), so the
// read has to ask the kernel itself either way. Joining the topic as well would
// add a loop wakeup for every `git status` an editor runs in the background and
// buy nothing, unless the prompt is to be repainted while the user waits at it.
// It is not repainted: zsh and fish redraw the prompt only when a command ends.
//
// WHAT IS NOT CACHED: an answer that needed the `git` fallback (an unrecognized
// layout, reftable), and one cut short by the budget. Both are read per call, as
// before. A place where the watch cannot be established (a network filesystem,
// no kernel instance left) is read per call until the directory changes.
//
// ONE THREAD. Unlike `read_git_head`, this holds state and is not to be shared
// between threads; the prompt renders on the loop thread.
// What a cached answer was read from: the directories whose entries it depends
// on and the files whose bytes it does. `git_head.cpp`'s walk fills it.
struct git_watch_targets {
	tl::vector<tl::small_string> dirs;
	tl::vector<tl::small_string> files;

	bool operator==(const git_watch_targets&) const = default;
};

class git_head_cache {
public:
	git_head_cache() = default;
	~git_head_cache();
	git_head_cache(const git_head_cache&) = delete;
	git_head_cache& operator=(const git_head_cache&) = delete;

	// The answer for `directory`, valid until the next call.
	[[nodiscard]] const git_head& read(std::string_view directory,
	                                   const git_probe_options& options = {});

	// Test seam: false is a cache that never establishes a watch, so every read
	// takes the per-call path - what a network filesystem gets.
	void allow_watch(bool allowed) noexcept {
		_watch_allowed = allowed;
		if (!allowed) {
			unwatch();
			_valid = false;
		}
	}

	// What may be read here, and what only git is sent for (#474).
	[[nodiscard]] ui::local_paths& paths() noexcept { return _paths; }

	// What a test and the measurement read: reads answered from the cache, layout
	// walks run, and watches opened.
	[[nodiscard]] std::size_t hits() const noexcept { return _hits; }
	[[nodiscard]] std::size_t resolves() const noexcept { return _resolves; }
	[[nodiscard]] std::size_t watches_opened() const noexcept { return _watches_opened; }
	[[nodiscard]] bool watching() const noexcept { return _watch.is_open(); }
	// The watch's pollable descriptor, -1 when there is none. BORROWED. What a
	// poller would wait on to learn of a change without reading; the latency
	// measurement does, and a live prompt repaint would.
	[[nodiscard]] int watch_fd() const noexcept { return _watch.fd(); }

private:
	[[nodiscard]] bool watch(const git_watch_targets& targets);
	void unwatch() noexcept;

	file_watch _watch;
	// The files' descriptors, held because on macOS a file's registration lives
	// exactly as long as the descriptor it was made with. ADR-0007: closed by
	// `unwatch`, which the destructor calls.
	tl::vector<int> _held;
	tl::small_string _directory;
	// What `_watch` covers, and the same from the second resolve, compared
	// against it.
	git_watch_targets _targets;
	git_watch_targets _scratch;
	// The last directory a watch could not be established for.
	tl::small_string _unwatchable;
	ui::local_paths _paths;
	// The directory git took too long about, and until when it is left alone.
	tl::small_string _silent;
	tl::steady_clock::time_point _rests_until{};
	git_head _head;
	bool _valid = false;
	bool _watch_allowed = true;
	std::size_t _hits = 0;
	std::size_t _resolves = 0;
	std::size_t _watches_opened = 0;
};

// The cache the `git` prompt module reads through: one per process. The answer
// is a function of the disk and the directory, not of the session, and every
// cached answer is guarded by its own watch, so a second engine reading through
// it cannot be handed a stale one.
[[nodiscard]] git_head_cache& prompt_git_cache() noexcept;

} // namespace lesh::leshnici::prompt
