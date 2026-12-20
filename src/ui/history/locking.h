#pragma once

// LOCKING AND FILE IDENTITY for the two-tier history (#195, ADR-0010
// §Locking and staleness).
//
// Three questions, one file, because all three are answers to the same one:
// TWO SHELLS SHARE THESE FILES AND NEITHER KNOWS THE OTHER EXISTS.
//
//   Is anybody else writing right now?   `lock_exclusive` / `lock_shared`.
//   Is this still the file I opened?     `file_id_t` and its two constructors.
//   Is locking even legal here?          `is_remote`.
//
// A LOCK THAT CANNOT BE TAKEN IS ONE OF TWO THINGS, and the caller is told
// which (`lock_result`). A filesystem that refuses `flock` outright, or a data
// directory that is remote, is a lock we do without - fish's posture: the risk
// is interleaved items, bounded to ordering by the single-`writev` frame in
// `log.h`. A lock a SIBLING HOLDS past the wait budget is different: the
// sibling may be compacting, and a write made now could land in the file it is
// about to rename away. That answer is `busy`, and a writer keeps its frames
// for a later try instead of writing them (#366).
//
// NO PROCESS-WIDE GIVE-UP (#366). This file used to carry fish's latch: one
// `flock` slower than a quarter second switched locking off for the rest of the
// process. Under load the latch was reachable, and every append after it was
// unlocked - a sibling's compaction could then replace the log between the
// writer's identity check and its write, and the frame went into the unlinked
// inode. Every lock is now bounded per call (`LOCK_NB` polled with backoff up
// to the caller's budget), so a slow home directory costs one deferred write,
// never the locking of every later one.
//
// WHY A `size` IN THE FILE ID. `dev` and `ino` alone say "the same inode"; the
// history's question is "the same CONTENTS I mapped", and an appended-to file
// has the same inode and different contents. ADR-0010 spells the triple out for
// that reason. It is not a hash and it is not a guarantee - a rewrite to the
// same length through the same inode would fool it - but nothing in this design
// writes that way: a vacuum renames a fresh inode over the old one, and a log
// only grows.
//
// NO HISTORY TYPE APPEARS HERE. This file knows descriptors, paths and
// `struct statfs`, and it is deliberately free of `history.data`, of the log and
// of the vacuum, so that #194's rewrite and #195's append path share one
// implementation of the identity check rather than each carrying a copy.
//
// THREADS: `file_id_*`, `lock_*` and `unlock` are called from the one thread
// (ADR-0011) and hold no state between calls; the remote flag is atomic.
// Nothing here allocates.

#include <climits>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::ui::history {

// A PATH AS THE KERNEL WANTS IT: the bytes of a `string_view` copied onto the
// stack with a NUL after them (#350 stage 5). The history's paths are views now
// - of a `tl::string`, of a caller's `std::string` - and a view carries no NUL.
// A path of `PATH_MAX` bytes or more is refused here, which is what the kernel
// would have answered (ENAMETOOLONG); `c_str()` is then "" and every syscall on
// it fails the way a missing file does.
class c_path {
public:
	explicit c_path(std::string_view path) noexcept {
		if (path.size() >= sizeof(_bytes))
			return;
		std::memcpy(_bytes, path.data(), path.size());
		_bytes[path.size()] = '\0';
		_fits = true;
	}
	c_path(const c_path&) = delete;
	c_path& operator=(const c_path&) = delete;

	[[nodiscard]] const char* c_str() const noexcept { return _bytes; }
	[[nodiscard]] bool fits() const noexcept { return _fits; }

private:
	char _bytes[PATH_MAX] = {};
	bool _fits = false;
};

// ---------------------------------------------------------------------------
// File identity
// ---------------------------------------------------------------------------

// `{dev, inode, size}` - ADR-0010's triple, and fish's `file_id_t` minus the
// timestamps it carries for `path_get_config`'s benefit and history never reads.
struct file_id_t {
	std::uint64_t device = 0;
	std::uint64_t inode = 0;
	std::uint64_t size = 0;

	friend bool operator==(const file_id_t&, const file_id_t&) noexcept = default;
};

// What a failed `stat` answers.
//
// ALL-ONES AND NOT ALL-ZEROS, because zero is a plausible `st_size` and a
// plausible `st_dev`: an id that compared equal to a real empty file's would
// make "the file went away" and "the file is empty" the same answer, and the
// append path distinguishes them (a missing `history.data` is a first run, a
// vanished one is a vacuum that just happened).
inline constexpr file_id_t k_invalid_file_id{
	.device = UINT64_MAX,
	.inode = UINT64_MAX,
	.size = UINT64_MAX,
};

// `fstat`, as an id. `k_invalid_file_id` when the descriptor is closed or the
// call failed.
[[nodiscard]] file_id_t file_id_of_fd(int fd) noexcept;

// `stat`, as an id. `k_invalid_file_id` when the path does not exist, which is
// how the TOCTOU check below reads "somebody unlinked it out from under us".
[[nodiscard]] file_id_t file_id_of_path(std::string_view path) noexcept;

// The comparison, spelled out.
//
// A FREE FUNCTION AND NOT JUST `operator==`, because it has a rule attached that
// the operator cannot carry: TWO INVALID IDS ARE NOT EQUAL. `stat` failing twice
// is not evidence that the same file is at both ends - it is the absence of
// evidence - and a TOCTOU loop that accepted it would treat "I could not look"
// as "it matched".
[[nodiscard]] bool file_id_equal(const file_id_t& left, const file_id_t& right) noexcept;

// ---------------------------------------------------------------------------
// Remoteness
// ---------------------------------------------------------------------------

// What `statfs` said about the filesystem under a path.
enum class remoteness : std::uint8_t {
	// Not on a network filesystem we recognise. Locking and `mmap` are on.
	local,
	// NFS, SMB/CIFS, or one of their friends. NEVER lock (fish's users have
	// watched `flock` block for minutes on lockless NFS) and NEVER `mmap` (fish
	// PR #5097: a mapping over NFS can fault on pages the server has since
	// dropped, and a shell that SIGBUSes because somebody vacuumed on another
	// host is a shell with a bug). Tier 1 is read into a heap buffer instead.
	remote,
	// `statfs` failed, or the platform has no way to ask. TREATED AS LOCAL,
	// which is fish's choice too: the cost of being wrong here is a slow lock,
	// and the per-call wait budget below bounds that.
	unknown,
};

// The CLASSIFICATION, split from the syscall so a test can exercise the whole
// table without a network mount (the issue's "injectable for tests").
//
// `type_name` is macOS's `f_fstypename` and `type_magic` is Linux's `f_type`;
// each platform passes the one it has and a placeholder for the other. ADR-0010
// names both, and this is where the two lists live side by side.
//
// LINUX GETS A MAGIC LIST AND MACOS GETS A NAME LIST because that is what each
// kernel offers. macOS also has `MNT_LOCAL` in `f_flags`, which is strictly more
// general than any name list; ADR-0010 chose the name, and the reason to keep
// its choice is that a name is what a test can inject and what a log line can
// print, where a flag is neither. The cost of a name this list has not heard of
// is that lesh locks and maps on it, which is exactly what every shell before
// fish PR #5097 did.
[[nodiscard]] remoteness classify_filesystem(const char* type_name,
                                             std::uint64_t type_magic) noexcept;

// `statfs(path)`, classified. `unknown` when the call failed.
[[nodiscard]] remoteness remoteness_of(std::string_view path) noexcept;

// `remoteness_of(path) == remoteness::remote`. The one-line question the data
// directory is asked at `open`.
[[nodiscard]] bool is_remote(std::string_view path) noexcept;

// ---------------------------------------------------------------------------
// The locks
// ---------------------------------------------------------------------------

// What a `lock_*` call did.
enum class lock_result : std::uint8_t {
	// The lock is held; `unlock` releases it.
	held,
	// Not taken, and there is nothing to wait for: the data directory is
	// remote, or `flock` itself refused (a lockless filesystem answers
	// `ENOTSUP`/`ENOLCK`). The caller proceeds unlocked - nobody else can lock
	// there either, and the identity checks are what remain.
	unlocked,
	// A sibling held the lock for the whole wait budget. NOT A LICENCE TO WRITE
	// UNLOCKED: the sibling may be renaming a compacted file over the one this
	// descriptor names. A writer keeps its frames and tries again later; a
	// reader that only wants a consistent size may proceed.
	busy,
};

// The wait budget of a commit-path lock: the append after a command, the
// directory store's visit, a vacuum. fish's quarter second, which used to be
// the threshold of its give-up latch and is now how long ONE call may poll a
// contended lock before answering `busy`. The keystroke path passes 0 - one
// non-blocking try - and never waits.
inline constexpr double k_lock_wait_seconds = 0.25;

// `flock(fd, LOCK_EX)` / `flock(fd, LOCK_SH)`, never waiting longer than
// `wait_seconds`: `LOCK_NB`, then a poll with backoff from half a millisecond
// to sixteen while a sibling holds it, then `busy`. A budget of 0 is one try.
//
// LOCK_EX for an append, a compaction or a vacuum; LOCK_SH for the moment a
// reader spends reading a consistent size out of `history.data` before it maps
// it (ADR-0010: "mapping Tier 1 takes `LOCK_SH` only long enough to get a
// consistent size").
[[nodiscard]] lock_result lock_exclusive(int fd, double wait_seconds) noexcept;
[[nodiscard]] lock_result lock_shared(int fd, double wait_seconds) noexcept;

// `flock(fd, LOCK_UN)`. Safe on a descriptor that was never locked, which is
// the reason this takes no "was it locked" flag from the caller.
void unlock(int fd) noexcept;

// Records that the history's data directory is on a remote filesystem, for
// every subsequent `lock_*` in this process (fish asks
// `path_get_data_remoteness()` from inside `maybe_lock_file`, and the reason
// the answer is cached rather than re-derived is that it is one `statfs` per
// lock otherwise, on the per-command append path).
//
// PROCESS-WIDE because one shell has one data directory, and a second
// `history` object in the process (a test's) is over the same one or over a
// temp dir the test also controls.
void set_data_directory_remote(bool remote) noexcept;

// ---------------------------------------------------------------------------
// The test seam
// ---------------------------------------------------------------------------

// NOTHING IN THE SHIPPED BINARY CALLS ANY OF THIS. It exists because "a
// remote directory is never locked or mapped" cannot be provoked by a unit
// test otherwise: it needs an NFS mount. A contended lock needs no seam - a
// second `open` of the same file is a second lock owner, in-process.
namespace test_hooks {

// Makes `remoteness_of` answer this without calling `statfs`. Passing
// `remoteness::unknown` after a `local`/`remote` override does NOT turn the
// override off - `clear_remoteness_override` does, because `unknown` is a real
// answer a test wants to be able to inject.
void set_remoteness_override(remoteness answer) noexcept;
void clear_remoteness_override() noexcept;

// `lock_*` calls that reached `flock`, process-wide - one per call however many
// times it polled. The instrument that says "a remote directory is never
// locked" is a fact and not a comment.
[[nodiscard]] std::uint64_t lock_attempts() noexcept;

// Puts the remote flag, the override and the counter back. A test
// fixture's `SetUp`, because every one of them is process-wide by design.
void reset_locking_state() noexcept;

} // namespace test_hooks

} // namespace lesh::ui::history
