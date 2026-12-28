#pragma once

// THE FILE WATCH (#217): one pollable descriptor that becomes readable when
// something the caller asked about changes on disk. kqueue's `EVFILT_VNODE` on
// macOS, inotify on Linux, and nothing at all to a caller but a descriptor, a
// drain and a few bits.
//
// WHY IT IS IN THE SUBSTRATE. Its first consumer is `tail -f` (leshnici), and
// the ones it is shaped for live in three other places: the prompt's git module
// (`.git/HEAD` and the index), the history's sync between sessions (`ui/history`,
// whose directory watch #195 is the same mechanism and is this class now), and
// the completion caches (`$PATH` directories, the working directory). The one
// layer below all of them is this one, and the class depends on POSIX and
// nothing above itself.
//
// WHAT A WATCH IS: a SET of things watched, one descriptor for all of them, and
// a drain that answers what kind of thing happened - never which entry, never a
// name. Every consumer so far re-looks at what it cares about when woken (tail
// `fstat`s its files, the history compares a file id), so "something of this
// kind changed" is the whole of what it needs; a consumer that needs per-entry
// answers owns one watch per entry, and they are cheap.
//
//   a FILE       its contents (written, extended, truncated) and its identity
//                (deleted, renamed away, attributes changed, revoked). Held by
//                the caller's own descriptor on macOS - a kevent is registered
//                against an open descriptor, and closing that descriptor ends
//                the registration - and by its NAME on Linux, where inotify
//                watches the inode the name resolves to when it is added.
//   a DIRECTORY  its entries: a name created, renamed in or out, or removed.
//                This is how a REPLACEMENT is seen - a `rename` over a file
//                never touches the old inode, so a watch on the file fires
//                exactly never for log rotation or for an atomic save
//                (ADR-0010 §Locking and staleness says this about the history).
//
// EDGE-TRIGGERED, DELIBERATELY. `EV_CLEAR` on macOS and inotify's read-to-empty
// on Linux both mean the descriptor stops being readable once drained. A
// level-triggered watch left undrained would spin every poll it is in.
//
// A WATCH THAT IS ESTABLISHED IS A WATCH THAT WILL FIRE. Both kernels accept a
// registration on a network filesystem and then report only what THIS host did
// to the file - a writer on another machine is never heard. So `add_file` and
// `add_directory` refuse a file on a filesystem other hosts can write, and the
// caller falls back to whatever it did before it had a watch (`tail` polls, as
// coreutils does). A refusal is never an error to report on its own: it is the
// degradation every consumer must already have, because a kernel can run out of
// instances or watches too.
//
// NO THREAD AND NO ALLOCATION ON THE DRAIN. The descriptor goes into whatever
// poll the consumer already has; `drain` reads into a stack buffer.
//
// ADR-0007: the destructor closes every descriptor the watch opened itself - the
// kernel instance, and on macOS the directories it holds open. A file's
// descriptor is the caller's and is never closed here.

#include <cstdint>
#include "leshtl/vector.h"

namespace lesh {

// What a drain reports, OR'ed over everything that fired since the last drain.
// Zero is "nothing happened".
enum watch_event : unsigned {
	// A watched file's bytes: written, extended, truncated.
	watch_content = 1u << 0,
	// A watched file's identity: deleted, renamed away, its attributes or link
	// count changed, revoked or unmounted - "the name may not mean this file any
	// more".
	watch_identity = 1u << 1,
	// A watched directory's entries: a name appeared, was renamed in or out, or
	// was removed.
	watch_entries = 1u << 2,
	// Every bit at once. What an inotify queue OVERFLOW drains as, because the
	// events it dropped could have been any of them.
	watch_everything = watch_content | watch_identity | watch_entries,
};

class file_watch {
public:
	file_watch() = default;
	~file_watch();

	file_watch(const file_watch&) = delete;
	file_watch& operator=(const file_watch&) = delete;
	file_watch(file_watch&& other) noexcept;
	file_watch& operator=(file_watch&& other) noexcept;

	// Creates the kernel instance, closing any previous one and everything it
	// watched. False when the kernel will not give one (no inotify instances
	// left, no descriptors left), with `error()` saying why.
	[[nodiscard]] bool open() noexcept;

	// Closes everything this watch opened. Idempotent.
	void close() noexcept;

	// Watches a file's contents and identity. `fd` is an open descriptor on it
	// and `path` the name it was opened by; macOS needs the first and Linux the
	// second, so a descriptor with no name (standard input) cannot be watched on
	// Linux - which is coreutils' rule too. The descriptor is BORROWED and must
	// stay open for as long as it is watched; closing it ends its watch on macOS.
	//
	// False - with `error()` saying why - when there is no instance, the file is
	// on a filesystem other hosts write (ENOTSUP), or the kernel refuses: kqueue
	// refuses a pipe or a socket (EINVAL), inotify a full watch table (ENOSPC).
	[[nodiscard]] bool add_file(int fd, const char* path) noexcept;

	// Watches a directory's entries. The watch opens what it needs itself (on
	// macOS a descriptor held for the watch's life, `O_EVTONLY` so it does not
	// pin the volume). False as for `add_file`, and ENOENT for a directory that
	// is not there.
	[[nodiscard]] bool add_directory(const char* path) noexcept;

	// No fork or spawn copies the directories watched so far (high_fd.h). A system call
	// for each, so it is for whoever is about to spawn, and the first prompt is not.
	void keep_from_children() noexcept;

	// The descriptor to poll for readability, or -1 when there is no instance.
	// BORROWED: the poller must not close it.
	[[nodiscard]] int fd() const noexcept { return _fd; }
	[[nodiscard]] bool is_open() const noexcept { return _fd >= 0; }

	// Consumes everything pending and answers what kinds of thing happened -
	// zero for nothing. READS TO EMPTY, however many events are queued: three
	// appends are three events and one answer, and a descriptor left readable
	// would wake its poller again for a change already seen.
	[[nodiscard]] unsigned drain() noexcept;

	// The errno from the call that made the last `open`/`add_*` answer false;
	// zero otherwise.
	[[nodiscard]] int error() const noexcept { return _error; }

private:
	[[nodiscard]] bool refuse(int errnum) noexcept {
		_error = errnum;
		return false;
	}

	// The pollable one: the kqueue on macOS, the inotify instance on Linux.
	int _fd = -1;
	int _error = 0;
	// macOS only: the directories `add_directory` opened, held because closing
	// one deletes its registration. Always empty on Linux, where a watch is a
	// small integer inside the inotify instance and owns no descriptor.
	lesh::tl::vector<int> _held;
	std::size_t _alone = 0;  // how many of them no child gets
};

} // namespace lesh
