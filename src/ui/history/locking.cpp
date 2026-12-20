#include "ui/history/locking.h"

#include "substrate/log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>

#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>

#if defined(__linux__)
#include <sys/vfs.h>
#else
#include <sys/mount.h>
#include <sys/param.h>
#endif

namespace lesh::ui::history {

namespace {

// ---------------------------------------------------------------------------
// The process-wide state: one flag and the test seam
// ---------------------------------------------------------------------------

// `relaxed` throughout: nothing is published through these - they guard no
// data - so all they have to be is not a data race.
std::atomic<bool> g_data_dir_remote{false};

// The test seam. Atomics rather than plain bools because a test may set one from
// a thread of its own while the shell reads it, which would otherwise be a race
// TSan is right about even though nothing real depends on the ordering.
std::atomic<int> g_remoteness_override{-1};
std::atomic<std::uint64_t> g_lock_attempts{0};

[[nodiscard]] double monotonic_seconds() noexcept {
	struct ::timespec now {};
	// CLOCK_MONOTONIC and not fish's `timef` (which is `gettimeofday`): this
	// measures a duration, and a duration measured on the wall clock is a
	// duration an NTP step can make negative.
	::clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<double>(now.tv_sec)
	       + static_cast<double>(now.tv_nsec) / 1000000000.0;
}

[[nodiscard]] file_id_t id_from(const struct ::stat& info) noexcept {
	return file_id_t{
		.device = static_cast<std::uint64_t>(info.st_dev),
		.inode = static_cast<std::uint64_t>(info.st_ino),
		.size = static_cast<std::uint64_t>(info.st_size),
	};
}

// The shared body of the two lock verbs. `LOCK_EX` or `LOCK_SH`, never
// `LOCK_UN` - unlocking has its own entry point and does none of this.
//
// NEVER A BLOCKING `flock` (#366). A blocking one waits as long as the holder
// holds, and a sibling stopped with ^Z mid-compaction holds forever. `LOCK_NB`
// polled with a doubling sleep (1 ms to 16) answers within the budget plus one
// millisecond, and the first try costs exactly what a blocking `flock` on
// an uncontended file did: one syscall.
[[nodiscard]] lock_result maybe_lock(int fd, int how, double wait_seconds) noexcept {
	if (fd < 0)
		return lock_result::unlocked;
	// Remote: NEVER lock (fish's users have watched `flock` block for minutes
	// on lockless NFS). A cached flag rather than a `statfs` per lock.
	if (g_data_dir_remote.load(std::memory_order_relaxed))
		return lock_result::unlocked;

	g_lock_attempts.fetch_add(1, std::memory_order_relaxed);

	constexpr int k_last_step_ms = 16;
	double began = -1.0;
	int step_ms = 1;
	for (;;) {
		if (::flock(fd, how | LOCK_NB) == 0)
			return lock_result::held;
		if (errno == EINTR)
			continue;
		// ENOTSUP, ENOLCK, EOPNOTSUPP: the filesystem has no locks to take,
		// and nobody else holds one either. fish proceeds; so do we.
		if (errno != EWOULDBLOCK)
			return lock_result::unlocked;
		const double now = monotonic_seconds();
		if (began < 0.0)
			began = now;
		const double left = wait_seconds - (now - began);
		if (left <= 0.0) {
			LESH_LOG(log::level::info, log::category::history,
			         "history lock held by another shell for %.3f s; this write waits for "
			         "the next one",
			         now - began);
			return lock_result::busy;
		}
		// `poll` with no descriptors as the sleep: already in the binary's
		// import table, where `nanosleep` would be one more (#357). An EINTR
		// just ends the step early; the loop re-reads the clock.
		const int step = std::max(1, std::min(step_ms, static_cast<int>(left * 1000.0) + 1));
		(void)::poll(nullptr, 0, step);
		step_ms = std::min(step_ms * 2, k_last_step_ms);
	}
}

} // namespace

// ---------------------------------------------------------------------------
// File identity
// ---------------------------------------------------------------------------

file_id_t file_id_of_fd(int fd) noexcept {
	if (fd < 0)
		return k_invalid_file_id;
	struct ::stat info {};
	if (::fstat(fd, &info) != 0)
		return k_invalid_file_id;
	return id_from(info);
}

file_id_t file_id_of_path(std::string_view path) noexcept {
	const c_path terminated{path};
	struct ::stat info {};
	if (!terminated.fits() || ::stat(terminated.c_str(), &info) != 0)
		return k_invalid_file_id;
	return id_from(info);
}

bool file_id_equal(const file_id_t& left, const file_id_t& right) noexcept {
	// See the header: two failures are not a match.
	if (left == k_invalid_file_id || right == k_invalid_file_id)
		return false;
	return left == right;
}

// ---------------------------------------------------------------------------
// Remoteness
// ---------------------------------------------------------------------------

remoteness classify_filesystem(const char* type_name, std::uint64_t type_magic) noexcept {
#if defined(__linux__)
	(void)type_name;
	// fish `path_remoteness`, verbatim, including its comment: the kernel has
	// constants for these (NFS_SUPER_MAGIC, SMB_SUPER_MAGIC, CIFS_MAGIC_NUMBER)
	// but they live in headers that come and go, so they are hard-coded. The
	// cast to 32 bits is fish's too - `f_type` is signed and long on some
	// 32-bit ABIs, and CIFS_MAGIC_NUMBER has its top bit set.
	switch (static_cast<unsigned int>(type_magic)) {
		case 0x6969U:      // NFS_SUPER_MAGIC
		case 0x517BU:      // SMB_SUPER_MAGIC
		case 0xFE534D42U:  // SMB2_MAGIC_NUMBER - not in the manpage
		case 0xFF534D42U:  // CIFS_MAGIC_NUMBER
			return remoteness::remote;
		default:
			// Every other filesystem is assumed local, which is fish's default
			// and the safe one: being wrong costs a bounded wait, not
			// correctness.
			return remoteness::local;
	}
#else
	(void)type_magic;
	if (type_name == nullptr || type_name[0] == '\0')
		return remoteness::unknown;
	// macOS `f_fstypename`, per ADR-0010. The five names a `mount` on a Mac can
	// produce for a network volume: `nfs`, `smbfs` (SMB/CIFS, both dialects),
	// `afpfs` (AppleShare), `webdav` (iCloud Drive's transport, and every
	// mounted WebDAV share), `ftp`. `cifs` is here because Linux's name for the
	// same thing shows up on some third-party macOS clients.
	static constexpr const char* k_remote_names[] = {
		"nfs", "smbfs", "cifs", "afpfs", "webdav", "ftp",
	};
	for (const char* one : k_remote_names) {
		if (std::strcmp(type_name, one) == 0)
			return remoteness::remote;
	}
	return remoteness::local;
#endif
}

remoteness remoteness_of(std::string_view path) noexcept {
	if (const int forced = g_remoteness_override.load(std::memory_order_relaxed);
	    forced >= 0)
		return static_cast<remoteness>(forced);

	const c_path terminated{path};
	struct ::statfs info {};
	if (!terminated.fits() || ::statfs(terminated.c_str(), &info) != 0)
		return remoteness::unknown;
#if defined(__linux__)
	return classify_filesystem(nullptr, static_cast<std::uint64_t>(info.f_type));
#else
	return classify_filesystem(info.f_fstypename, 0);
#endif
}

bool is_remote(std::string_view path) noexcept {
	return remoteness_of(path) == remoteness::remote;
}

// ---------------------------------------------------------------------------
// The locks
// ---------------------------------------------------------------------------

lock_result lock_exclusive(int fd, double wait_seconds) noexcept {
	return maybe_lock(fd, LOCK_EX, wait_seconds);
}

lock_result lock_shared(int fd, double wait_seconds) noexcept {
	return maybe_lock(fd, LOCK_SH, wait_seconds);
}

void unlock(int fd) noexcept {
	if (fd >= 0)
		(void)::flock(fd, LOCK_UN);
}

void set_data_directory_remote(bool remote) noexcept {
	g_data_dir_remote.store(remote, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The test seam
// ---------------------------------------------------------------------------

namespace test_hooks {

void set_remoteness_override(remoteness answer) noexcept {
	g_remoteness_override.store(static_cast<int>(answer), std::memory_order_relaxed);
}

void clear_remoteness_override() noexcept {
	g_remoteness_override.store(-1, std::memory_order_relaxed);
}

std::uint64_t lock_attempts() noexcept {
	return g_lock_attempts.load(std::memory_order_relaxed);
}

void reset_locking_state() noexcept {
	g_data_dir_remote.store(false, std::memory_order_relaxed);
	g_remoteness_override.store(-1, std::memory_order_relaxed);
	g_lock_attempts.store(0, std::memory_order_relaxed);
}

} // namespace test_hooks

} // namespace lesh::ui::history
