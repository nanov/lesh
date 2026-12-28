#include "substrate/file_watch.h"

#include "substrate/high_fd.h"

#include <cerrno>
#include <iterator>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/inotify.h>
#include <sys/vfs.h>
#else
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/types.h>
#endif

namespace lesh {

namespace {

#if defined(__linux__)

// coreutils' `is_local_fs_type`, cut to the filesystems a shell user meets: the
// network ones, and FUSE, which is how sshfs and most cloud mounts arrive and
// whose events are whatever the daemon chooses to send. Magic numbers from
// <linux/magic.h>, spelled here because that header is not everywhere.
[[nodiscard]] bool remote_type(long type) noexcept {
	switch (static_cast<unsigned long>(type)) {
		case 0x6969:       // NFS
		case 0xFF534D42:   // CIFS
		case 0xFE534D42:   // SMB2
		case 0x517B:       // SMB
		case 0x5346414F:   // AFS
		case 0x00C36400:   // CEPH
		case 0x73757245:   // CODA
		case 0x65735546:   // FUSE
		case 0x01021997:   // 9P (V9FS)
		case 0x0BD00BD0:   // Lustre
		case 0x01161970:   // GFS2
		case 0x7461636F:   // OCFS2
			return true;
		default:
			return false;
	}
}

[[nodiscard]] bool remote(int fd, const char* path) noexcept {
	struct statfs fs {};
	const int got = fd >= 0 ? ::fstatfs(fd, &fs) : ::statfs(path, &fs);
	// A filesystem that will not say what it is is not refused here: the add
	// that follows has the right answer for it.
	return got == 0 && remote_type(static_cast<long>(fs.f_type));
}

#else

// `MNT_LOCAL` is the kernel's own word for "only this host writes it"; NFS, SMB,
// AFP and WebDAV mounts all lack it.
[[nodiscard]] bool remote(int fd) noexcept {
	struct statfs fs {};
	return ::fstatfs(fd, &fs) == 0 && (fs.f_flags & MNT_LOCAL) == 0;
}

// Which kind of entry a kevent is about, carried in its `udata`.
enum class entry_kind : std::uintptr_t { file = 0, directory = 1 };

#endif

} // namespace

file_watch::~file_watch() { close(); }

void file_watch::keep_from_children() noexcept {
	for (; _alone < _held.size(); ++_alone)
		lesh::keep_from_children(_held[_alone]);
}

file_watch::file_watch(file_watch&& other) noexcept
	: _fd(std::exchange(other._fd, -1)),
	  _error(std::exchange(other._error, 0)),
	  _held(std::move(other._held)),
	  _alone(std::exchange(other._alone, 0)) {
	other._held.clear();
}

file_watch& file_watch::operator=(file_watch&& other) noexcept {
	if (this != &other) {
		close();
		_fd = std::exchange(other._fd, -1);
		_error = std::exchange(other._error, 0);
		_held = std::move(other._held);
		_alone = std::exchange(other._alone, 0);
		other._held.clear();
	}
	return *this;
}

void file_watch::close() noexcept {
	if (_fd >= 0) {
		::close(_fd);
		_fd = -1;
	}
	for (const int held : _held)
		::close(held);
	_held.clear();
	_alone = 0;
}

#if defined(__linux__)

bool file_watch::open() noexcept {
	close();
	_error = 0;
	// NONBLOCK because `drain` reads to empty and needs EAGAIN to know when it
	// is; CLOEXEC because this is a shell and every command line forks.
	_fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	_fd = move_high(_fd);
	return _fd >= 0 || refuse(errno);
}

bool file_watch::add_file(int fd, const char* path) noexcept {
	if (_fd < 0)
		return refuse(EBADF);
	// inotify watches what a NAME resolves to, so a descriptor with no name -
	// standard input - is not something it can be asked about.
	if (path == nullptr)
		return refuse(EINVAL);
	if (remote(fd, path))
		return refuse(ENOTSUP);
	// IN_ATTRIB IS HOW AN UNLINK OF AN OPEN FILE IS SEEN. IN_DELETE_SELF waits
	// for the last reference to go, and the follower holding the file open is
	// one; the link count dropping is an attribute change (coreutils' reason).
	constexpr std::uint32_t kFile = IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
	return ::inotify_add_watch(_fd, path, kFile) >= 0 || refuse(errno);
}

bool file_watch::add_directory(const char* path) noexcept {
	if (_fd < 0)
		return refuse(EBADF);
	if (remote(-1, path))
		return refuse(ENOTSUP);
	// NOT IN_MODIFY: on a directory it reports every write to every file IN it,
	// and a sibling shell appending to its history log would wake every watcher
	// once per command (#195's reason, kept).
	constexpr std::uint32_t kDirectory = IN_CREATE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE |
	                                     IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;
	return ::inotify_add_watch(_fd, path, kDirectory) >= 0 || refuse(errno);
}

unsigned file_watch::drain() noexcept {
	if (_fd < 0)
		return 0;
	// One `inotify_event` plus the longest name the kernel hands back, which is
	// what the manual page's own example sizes its buffer to. On the stack: a
	// drain runs inside a poll loop and must not allocate.
	alignas(struct inotify_event) char buffer[4096];
	unsigned fired = 0;
	for (;;) {
		const ::ssize_t got = ::read(_fd, buffer, sizeof(buffer));
		if (got < 0 && errno == EINTR)
			continue;
		// EAGAIN is drained. Any other error is a watch that can no longer say
		// what happened, and "nothing" would be a claim (#247: a cache trusting
		// it would never re-read), so it is everything.
		if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
			fired |= watch_everything;
		if (got <= 0)
			break;
		for (::ssize_t at = 0; at + static_cast<::ssize_t>(sizeof(inotify_event)) <= got;) {
			const auto& event = *reinterpret_cast<const struct inotify_event*>(buffer + at);
			const std::uint32_t mask = event.mask;
			if ((mask & IN_Q_OVERFLOW) != 0)
				fired |= watch_everything;
			if ((mask & IN_MODIFY) != 0)
				fired |= watch_content;
			if ((mask & (IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED | IN_UNMOUNT)) != 0)
				fired |= watch_identity;
			if ((mask & (IN_CREATE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE)) != 0)
				fired |= watch_entries;
			at += static_cast<::ssize_t>(sizeof(struct inotify_event) + event.len);
		}
	}
	return fired;
}

#else

bool file_watch::open() noexcept {
	close();
	_error = 0;
	_fd = ::kqueue();
	if (_fd < 0)
		return refuse(errno);
	// A kqueue is not inherited across `fork` on Darwin, so it needs no CLOEXEC
	// of its own - but it is on some BSDs, and this shell forks to run shell
	// code. One `fcntl` is cheaper than the platform footnote.
	(void)::fcntl(_fd, F_SETFD, FD_CLOEXEC);
	_fd = move_high(_fd);
	return true;
}

bool file_watch::add_file(int fd, const char*) noexcept {
	if (_fd < 0)
		return refuse(EBADF);
	if (fd < 0)
		return refuse(EBADF);
	if (remote(fd))
		return refuse(ENOTSUP);
	struct ::kevent64_s change {};
	// NOTE_DELETE fires at the unlink even while the file is held open, which is
	// the case a follower is always in; NOTE_LINK is the link count moving the
	// other way. A pipe or a socket is refused here with EINVAL: kqueue has no
	// vnode for either.
	EV_SET64(&change, static_cast<std::uint64_t>(fd), EVFILT_VNODE, EV_ADD | EV_CLEAR,
	         NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_DELETE | NOTE_RENAME |
	             NOTE_REVOKE,
	         0, static_cast<std::uint64_t>(entry_kind::file), 0, 0);
	return ::kevent64(_fd, &change, 1, nullptr, 0, 0, nullptr) == 0 || refuse(errno);
}

bool file_watch::add_directory(const char* path) noexcept {
	if (_fd < 0)
		return refuse(EBADF);
	// O_EVTONLY (Darwin): "this descriptor is for notifications" - it does not
	// count as a reference that would stop the volume being unmounted. Held for
	// the watch's life, so above the descriptors a script names (high_fd.h).
	const int held = move_high(::open(path, O_RDONLY | O_CLOEXEC | O_EVTONLY | O_DIRECTORY));
	if (held < 0)
		return refuse(errno);
	if (remote(held)) {
		::close(held);
		return refuse(ENOTSUP);
	}
	struct ::kevent64_s change {};
	// A directory's NOTE_WRITE is its entries changing - the only thing a
	// directory's vnode reports a write for - and NOTE_LINK a subdirectory
	// coming or going; NOTE_DELETE and NOTE_RENAME are the directory itself.
	EV_SET64(&change, static_cast<std::uint64_t>(held), EVFILT_VNODE, EV_ADD | EV_CLEAR,
	         NOTE_WRITE | NOTE_EXTEND | NOTE_LINK | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0,
	         static_cast<std::uint64_t>(entry_kind::directory), 0, 0);
	if (::kevent64(_fd, &change, 1, nullptr, 0, 0, nullptr) != 0) {
		const int errnum = errno;
		::close(held);
		return refuse(errnum);
	}
	_held.push_back(held);
	return true;
}

unsigned file_watch::drain() noexcept {
	if (_fd < 0)
		return 0;
	// `kevent64` WITH `KEVENT_FLAG_IMMEDIATE`, NOT `kevent` WITH A ZERO TIMEOUT
	// (#247). Both return at once; measured on macOS, an empty drain costs about
	// 11 us with the zero `timespec` and about 0.3 us with the flag. A drain is
	// what the git prompt's cache pays on every prompt, so that difference is the
	// whole of its hit cost.
	//
	// EVERY CALL ON THIS QUEUE IS `kevent64`, the registrations in `add_*`
	// included. XNU fixes a kqueue's flavour at its first use and refuses the
	// other with EINVAL, so one `kevent` registration followed by `kevent64`
	// drains would read as an empty queue forever.
	struct ::kevent64_s events[16];
	unsigned fired = 0;
	for (;;) {
		const int got = ::kevent64(_fd, nullptr, 0, events, static_cast<int>(std::size(events)),
		                           KEVENT_FLAG_IMMEDIATE, nullptr);
		if (got < 0 && errno == EINTR)
			continue;
		// An error is a watch that can no longer say what happened, and
		// "nothing" would be a claim (#247: a cache trusting it would never
		// re-read), so it is everything.
		if (got < 0)
			fired |= watch_everything;
		if (got <= 0)
			break;
		for (int i = 0; i < got; ++i) {
			const struct ::kevent64_s& event = events[i];
			const unsigned flags = event.fflags;
			const bool directory =
				event.udata == static_cast<std::uint64_t>(entry_kind::directory);
			if ((flags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) != 0)
				fired |= watch_identity;
			if (directory) {
				if ((flags & (NOTE_WRITE | NOTE_EXTEND | NOTE_LINK)) != 0)
					fired |= watch_entries;
			} else {
				if ((flags & (NOTE_WRITE | NOTE_EXTEND)) != 0)
					fired |= watch_content;
				if ((flags & (NOTE_ATTRIB | NOTE_LINK)) != 0)
					fired |= watch_identity;
			}
			// EV_ERROR on a drained event is a registration the kernel dropped;
			// the caller cannot act on which, so it is reported as everything.
			if ((event.flags & EV_ERROR) != 0)
				fired |= watch_everything;
		}
		// A short batch is the queue emptied.
		if (got < static_cast<int>(std::size(events)))
			break;
	}
	return fired;
}

#endif

} // namespace lesh
