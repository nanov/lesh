#include "ui/history/vacuum.h"

#include "ui/history/locking.h"
#include "ui/history/log.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <ctime>
#include <string_view>
#include <utility>

#include "leshtl/hash.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <fcntl.h>
#include <stdlib.h> // mkstemp
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui::history {

namespace {

[[nodiscard]] std::string_view as_text(std::span<const std::byte> bytes) noexcept {
	return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// ---------------------------------------------------------------------------
// Bytes in and out of descriptors
// ---------------------------------------------------------------------------

// Reads `fd` whole into `out`, from wherever it is. False when it could not -
// `errno` says why - and then `out` holds what did arrive.
//
// EIGHT-ALIGNED BY CONSTRUCTION, which `read_records` requires: the vector's
// storage comes from plain `operator new`, aligned for every fundamental type.
[[nodiscard]] bool read_all(int fd, tl::vector<std::byte>& out) {
	out.clear();
	if (fd < 0)
		return false;

	struct ::stat info {};
	if (::fstat(fd, &info) != 0)
		return false;
	if (!S_ISREG(info.st_mode)) {
		errno = EINVAL;
		return false;
	}

	out.resize(static_cast<std::size_t>(info.st_size));
	std::size_t filled = 0;
	bool complete = true;
	while (filled < out.size()) {
		const ::ssize_t got = ::read(fd, out.data() + filled, out.size() - filled);
		if (got < 0) {
			if (errno == EINTR)
				continue;
			complete = false;
			break;
		}
		if (got == 0)
			break;
		filled += static_cast<std::size_t>(got);
	}
	// A file that shrank under us: keep what arrived. The blob Verifier or the
	// log's torn-tail rule takes it from here, and both already have to.
	out.resize(filled);
	return complete;
}

[[nodiscard]] tl::vector<std::byte> read_whole_path(std::string_view path) {
	const c_path terminated{path};
	tl::vector<std::byte> out;
	const int fd = ::open(terminated.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return out;
	(void)read_all(fd, out);
	::close(fd);
	return out;
}

// Writes every byte, or returns the errno that stopped it.
[[nodiscard]] int write_all(int fd, std::span<const std::byte> bytes) {
	std::size_t sent = 0;
	while (sent < bytes.size()) {
		const ::ssize_t wrote = ::write(fd, bytes.data() + sent, bytes.size() - sent);
		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (wrote == 0)
			return ENOSPC;
		sent += static_cast<std::size_t>(wrote);
	}
	return 0;
}

// THE TWO SYNCS OF THE SUBSYSTEM are a vacuum's (ADR-0010 §Vacuum): the new file
// before the `rename`, and the directory after it. The file's comes first for the
// reason every temp-and-rename protocol has it there: the rename is atomic with respect to the directory, but it
// makes no promise that the FILE's data reached the platter first. Without this
// a power cut moments after a vacuum can leave `history.data` pointing at an
// inode full of zeroes - a file that exists, is named right, and has no
// history in it. The directory's (#476) is what the log's truncation waits for: a
// power cut that undid the rename and kept the truncation would lose every command
// the log held. Appends are not fsync'd, deliberately: a lost tail frame is
// one command line and the cost of syncing per keystroke is not one command
// line.
//
// `F_FULLFSYNC` ON macOS BECAUSE `fsync` THERE IS A LIE - it returns once the
// bytes are in the drive's write cache, which a power cut empties. The fcntl is
// the one that flushes the cache, and it is unsupported on some filesystems
// (notably some network mounts), where it answers `ENOTSUP` and the plain
// `fsync` below is the best available.
[[nodiscard]] bool sync_to_disk(int fd) noexcept {
#if defined(F_FULLFSYNC)
	if (::fcntl(fd, F_FULLFSYNC, 0) == 0)
		return true;
#endif
	while (::fsync(fd) != 0) {
		if (errno == EINTR)
			continue;
		return false;
	}
	return true;
}

[[nodiscard]] bool sync_directory_of(std::string_view path) {
	const std::size_t slash = path.rfind('/');
	const std::string_view parent = slash == std::string_view::npos ? std::string_view{"."}
	                                                                 : path.substr(0, slash + 1);
	const int fd = ::open(c_path{parent}.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return false;
	const bool synced = sync_to_disk(fd) || directory_sync_unsupported(errno);
	::close(fd);
	return synced;
}

// ---------------------------------------------------------------------------
// The merge (fish `history_lru_cache_t`)
// ---------------------------------------------------------------------------

// The status of a command that was not found.
constexpr std::int32_t k_not_found = 127;

// Every record the new blob might hold, keyed on its command bytes.
//
// FISH'S LRU, WITH ITS TWO JOBS SEPARATED. fish's `history_lru_cache_t` does
// dedup and capping in one structure because it evicts as it inserts; this one
// records a sequence number per entry and evicts once, at the end. The result
// is the same whenever nothing evicted is later re-inserted, and STRICTLY
// BETTER when something is: fish would have dropped a command line and then
// re-added it as new, forgetting the older timestamp it had already merged in.
// Deferred eviction costs memory bounded by the inputs, and the inputs are
// bounded - the old blob is itself capped at `k_history_save_max`, the log
// holds ~`k_vacuum_frequency` frames and so does the session.
//
// NOTHING IS COPIED. Every span in here points into the caller's three buffers
// - the bytes read off the target fd, the bytes read off the log, and the
// session's own items - all of which outlive the vacuum. At the cap that is the
// difference between a rewrite that touches ~25 MB and one that also allocates
// it.
class merge_set {
public:
	// Records `one` as MORE RECENTLY SEEN than everything before it, so the
	// caller inserts oldest source first. A repeat of a command line already in
	// here does not add a second entry: it promotes the one that is there and
	// takes the later timestamp.
	//
	// THE RUNS ARE ADDED UP (#473), and the three sources overlap, so each says
	// what is already counted:
	//
	//   - `blob`: the count the old file has.
	//   - `fresh`, a log frame or an item of this session: its runs, unless they
	//     are no newer than the old file's record of that command. Those are in
	//     its count: a crash, a busy lock or a sibling's append can leave a merged
	//     log in place, and the next vacuum reads it again. A run that started
	//     before the one the file knows and ended after that vacuum is missed;
	//     nothing is ever counted twice.
	//   - `imported`, another shell's history (#251): all the runs it knows, on
	//     every import again, so the larger of the two counts and not their sum.
	//
	// "Not found" (127) is not a run (#461). Counts saturate.
	enum class source : std::uint8_t { blob, fresh, imported };

	void add(const record& one, source from) {
		// fish skips empty items, and so does the schema - `cmd` is
		// `(required)`, so a record without one could not be written back.
		if (one.cmd.empty())
			return;

		const std::string_view key = as_text(one.cmd);
		std::uint32_t& slot = slot_for(key);
		if (slot == 0) {
			_entries.push_back(entry{one, ++_seq, from == source::imported});
			slot = static_cast<std::uint32_t>(_entries.size());
			_entries.back().what.runs = 0;
			count(_entries.back(), one, from);
			if (_entries.size() * 2 > _slots.size())
				rehash();
			return;
		}

		entry& stored = _entries[slot - 1];
		// PROMOTED WHETHER OR NOT IT WINS THE TIMESTAMP. "Most recently seen"
		// is what the cap evicts on, and a command line that turns up again in
		// a newer source is one the user is still using, whatever clock skew
		// says about its `when`.
		stored.seq = ++_seq;
		count(stored, one, from);
		// An imported run of the same second is the same run, or as good: lesh's
		// record stays.
		if (one.when < stored.what.when
		    || (from == source::imported && one.when == stored.what.when))
			return;
		// THE WHOLE RECORD AND NOT JUST THE TIMESTAMP, which is where this
		// departs from fish ("What to do about paths here? Let's just ignore
		// them"). Keeping the max `when` beside an older run's cwd and exit
		// code would produce a record that never happened; every field belongs
		// to one run of the command, and the newest run is the one to keep.
		const std::uint32_t runs = stored.what.runs;
		stored.what = one;
		stored.what.runs = runs;
		stored.imported = from == source::imported;
	}

	// The survivors, newest first, with the cap applied. `imported_kept` is how
	// many of them carry an imported record.
	[[nodiscard]] tl::vector<record> finish(std::size_t cap, std::size_t& evicted,
	                                         std::size_t& imported_kept) {
		evicted = 0;
		imported_kept = 0;
		if (_entries.size() > cap) {
			// THE CAP EVICTS THE OLDEST, where "oldest" is least recently seen
			// and not smallest timestamp - fish's rule, and the right one: a
			// machine whose clock jumped backwards would otherwise throw away
			// the commands typed since.
			std::nth_element(_entries.begin(), _entries.begin() + static_cast<std::ptrdiff_t>(cap),
			                 _entries.end(),
			                 [](const entry& left, const entry& right) {
				                 return left.seq > right.seq;
			                 });
			evicted = _entries.size() - cap;
			_entries.resize(cap);
		}

		// NEWEST FIRST IS THE FORMAT (ADR-0010 §Tier 1), and the tie-break is
		// insertion order reversed, so that when two command lines share a
		// timestamp - which one second of resolution makes ordinary - the one
		// seen later comes first. That agrees with the merge walk, where the
		// session's items are yielded ahead of the log's and the log's ahead of
		// the mapping's, and where the sources are fed to `add` in exactly the
		// opposite order.
		std::sort(_entries.begin(), _entries.end(),
		          [](const entry& left, const entry& right) {
			          if (left.what.when != right.what.when)
				          return left.what.when > right.what.when;
			          return left.seq > right.seq;
		          });

		tl::vector<record> out;
		out.reserve(_entries.size());
		for (const entry& one : _entries) {
			out.push_back(one.what);
			// An item whose frame should have been in the log, and was not, says
			// zero; it did run.
			const std::uint32_t runs = std::max(one.what.runs, one.imported_runs);
			out.back().runs = runs == 0 && one.what.exit_code != k_not_found ? 1 : runs;
			imported_kept += one.imported ? 1 : 0;
		}
		return out;
	}

private:
	struct entry {
		// The newest run, whole; its `runs` are what `count` adds up.
		record what;
		std::uint64_t seq = 0;
		// `what` came from `vacuum_request::imported`.
		bool imported = false;
		// The old file has this command, up to `counted_to`.
		bool in_blob = false;
		std::uint32_t imported_runs = 0;
		std::uint64_t counted_to = 0;
	};

	static void count(entry& into, const record& one, source from) noexcept {
		switch (from) {
		case source::blob:
			into.in_blob = true;
			into.counted_to = std::max(into.counted_to, one.when);
			break;
		case source::fresh:
			if (one.exit_code == k_not_found || (into.in_blob && one.when <= into.counted_to))
				return;
			break;
		case source::imported:
			into.imported_runs = std::max(into.imported_runs, one.runs);
			return;
		}
		into.what.runs += std::min(one.runs, UINT32_MAX - into.what.runs);
	}

	// THE INDEX: open addressing over the entries, each slot an entry's index
	// plus one (zero is empty), linear probing at no more than half load. The
	// key is the entry's own command bytes - equal to the first insertion's,
	// whichever record now holds them - so nothing is copied (#350 stage 6c; a
	// `std::unordered_map` of views before). Valid until `finish` reorders the
	// entries, after which nothing adds.
	[[nodiscard]] std::uint32_t& slot_for(std::string_view key) {
		if (_slots.empty())
			_slots.assign(1024, 0u);
		const std::size_t mask = _slots.size() - 1;
		for (std::size_t at = static_cast<std::size_t>(tl::hash_bytes(key)) & mask;;
		     at = (at + 1) & mask) {
			std::uint32_t& slot = _slots[at];
			if (slot == 0 || as_text(_entries[slot - 1].what.cmd) == key)
				return slot;
		}
	}
	void rehash() {
		tl::vector<std::uint32_t> old;
		old.swap(_slots);
		_slots.assign(old.size() * 2, 0u);
		const std::size_t mask = _slots.size() - 1;
		for (const std::uint32_t one : old) {
			if (one == 0)
				continue;
			std::size_t at = static_cast<std::size_t>(tl::hash_bytes(as_text(_entries[one - 1].what.cmd))) & mask;
			while (_slots[at] != 0)
				at = (at + 1) & mask;
			_slots[at] = one;
		}
	}

	tl::vector<std::uint32_t> _slots;
	tl::vector<entry> _entries;
	std::uint64_t _seq = 0;
};

// ---------------------------------------------------------------------------
// The temp file
// ---------------------------------------------------------------------------

// `mkstemp` beside the target.
//
// THE SAME DIRECTORY IS NOT A PREFERENCE. `rename` across filesystems is
// `EXDEV`, and `$TMPDIR` is a different volume from `$HOME` on more machines
// than not - on macOS it is a per-user directory under `/var/folders`. A temp
// anywhere else turns the atomic slide into a copy, and a copy is the in-place
// modification ADR-0010 forbids.
class temp_file {
public:
	explicit temp_file(std::string_view beside) : _path(tl::concat(beside, ".XXXXXX")) {
		_fd = ::mkstemp(_path.data());
		if (_fd < 0) {
			_error = errno;
			_path.clear();
			return;
		}
		// `mkstemp` does not set it and this is a shell: every command line
		// forks, and a descriptor onto a half-written copy of the user's whole
		// history is not a thing to hand a child.
		(void)::fcntl(_fd, F_SETFD, FD_CLOEXEC);
	}

	// STEP 6. Idempotent, so that the explicit call the function below makes
	// before it fires `temp_unlinked` and the destructor's safety net cannot
	// double-close. `unlink` after a successful `rename` never happens - the
	// rename clears the path - and the destructor is what covers the exits
	// nobody thought of.
	void discard() noexcept {
		if (_fd >= 0) {
			::close(_fd);
			_fd = -1;
		}
		if (!_path.empty()) {
			::unlink(_path.c_str());
			_path.clear();
		}
	}

	~temp_file() { discard(); }

	temp_file(const temp_file&) = delete;
	temp_file& operator=(const temp_file&) = delete;

	[[nodiscard]] bool valid() const noexcept { return _fd >= 0; }
	[[nodiscard]] int fd() const noexcept { return _fd; }
	[[nodiscard]] const tl::string& path() const noexcept { return _path; }
	[[nodiscard]] int error() const noexcept { return _error; }

	// Back to empty, for the next speculative build (ADR-0010 step 3).
	[[nodiscard]] bool reset() noexcept {
		return ::ftruncate(_fd, 0) == 0 && ::lseek(_fd, 0, SEEK_SET) == 0;
	}

	// The rename succeeded, so the name is the target's now and must not be
	// unlinked.
	void released() noexcept { _path.clear(); }

private:
	tl::string _path;
	int _fd = -1;
	int _error = 0;
};

// A descriptor holding `LOCK_EX`, released when it goes out of scope.
//
// FOUR WAYS OUT OF THE ATTEMPT BELOW - a lost race, a failed aside-rename, a
// failed rename, and success - and each one has to release the lock and the
// descriptor. Written by hand that is four copies of the same two lines and one
// of them is eventually forgotten; a shell that leaked one would hold every
// sibling's vacuum for the rest of the session. `close` alone releases the
// lock, which is `flock`'s own rule; the explicit `unlock` says so out loud.
class locked_target {
public:
	explicit locked_target(std::string_view path)
		: _fd(::open(c_path{path}.c_str(), O_RDONLY | O_CLOEXEC)) {
		// A REFUSED LOCK IS NOT A REFUSED VACUUM: `locking.h` says why (a
		// lockless filesystem answers `ENOTSUP` and fish proceeds anyway), and
		// the `file_id` check is what actually keeps two vacuums from
		// overwriting each other's work. A BUSY one is (#366): the holder is a
		// sibling's vacuum between its own check and its rename, and an id
		// check now would pass and then lose to that rename.
		if (_fd >= 0)
			_busy = lock_exclusive(_fd, k_lock_wait_seconds) == lock_result::busy;
	}

	~locked_target() {
		if (_fd < 0)
			return;
		unlock(_fd);
		::close(_fd);
	}

	locked_target(const locked_target&) = delete;
	locked_target& operator=(const locked_target&) = delete;

	[[nodiscard]] int fd() const noexcept { return _fd; }
	[[nodiscard]] bool busy() const noexcept { return _busy; }

private:
	int _fd = -1;
	bool _busy = false;
};

// `<data path>.corrupt-<unix seconds>`.
[[nodiscard]] tl::string aside_path(std::string_view data_path) {
	char seconds[24];
	const auto written =
		std::to_chars(seconds, seconds + sizeof(seconds), static_cast<long long>(std::time(nullptr)));
	tl::string out = tl::concat(data_path, ".corrupt-");
	out.append(std::string_view{seconds, static_cast<std::size_t>(written.ptr - seconds)});
	return out;
}

} // namespace

bool file_holds(std::string_view path, std::span<const std::byte> bytes) {
	const tl::vector<std::byte> now = read_whole_path(path);
	return std::equal(now.begin(), now.end(), bytes.begin(), bytes.end());
}

// ---------------------------------------------------------------------------
// The vacuum
// ---------------------------------------------------------------------------

vacuum_result vacuum(const vacuum_request& request) {
	vacuum_result out;

	const auto fire = [&request](vacuum_step step) {
		if (request.on_step)
			request.on_step(step);
	};

	if (request.policy != tier1_policy::rewritable) {
		out.status = vacuum_status::refused;
		fire(vacuum_step::temp_unlinked);
		return out;
	}

	temp_file temp{request.data_path};
	if (!temp.valid()) {
		out.error = temp.error();
		fire(vacuum_step::temp_unlinked);
		return out;
	}

	// THE LOG IS READ ONCE, OUTSIDE THE RETRY LOOP, and that is a correctness
	// choice rather than a saving. `history` truncates the log after a
	// successful rename, and it may only truncate frames this vacuum actually
	// put in the blob; re-reading per attempt would make the set of frames in
	// the blob depend on which attempt won, and a sibling's append landing
	// between two attempts would then be truncated away without ever having
	// been merged. Read once, and the two sides describe the same bytes.
	//
	// A sibling appending AFTER this read is still a live race, and `history`
	// closes it on the other side: it truncates only if the log still holds
	// exactly these bytes, and otherwise leaves it alone and lets the next
	// vacuum collapse the duplicates.
	out.log_merged = read_whole_path(request.log_path);
	const tl::vector<std::byte>& log_bytes = out.log_merged;

	bool done = false;
	for (int attempt = 0; attempt < request.max_tries && !done; ++attempt) {
		if (attempt > 0 && !temp.reset()) {
			out.error = errno;
			break;
		}

		// --- Step 1: open the target and snapshot its identity ---------------
		//
		// `O_CREAT` so that a first vacuum has something to compare against:
		// without it, `before` is invalid on a fresh machine and the check in
		// step 3 could not tell "nobody has written one yet" from "somebody
		// deleted it while I worked".
		const int target_before =
			::open(c_path{request.data_path}.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
		const file_id_t before = file_id_of_fd(target_before);
		fire(vacuum_step::target_opened);

		// --- Step 2: build the whole thing into the temp ---------------------
		//
		// RE-READ FROM THE FD AND NOT FROM THE CACHED MAPPING (ADR-0010, and
		// fish says why: "which may have changed out from underneath us, so
		// don't trust our old file contents"). The stronger reason is the
		// protocol: `before` is this descriptor's identity, so the bytes merged
		// below have to be this descriptor's bytes or step 3 guards nothing.
		//
		// NOT READABLE IS NOT EMPTY. The rename below needs no permission on the
		// file, only on the directory, so a `history.data` this user cannot open -
		// root's, after a `sudo -E`; or no descriptor left - would be replaced by
		// one without its commands. Nothing is written then, and the log keeps
		// this session's.
		tl::vector<std::byte> old_bytes;
		const bool readable = read_all(target_before, old_bytes);
		const int read_error = errno;
		if (target_before >= 0)
			::close(target_before);
		if (!readable) {
			out.error = read_error;
			break;
		}

		// THE OLD BLOB IS NEWEST-FIRST AND `merge_set` WANTS OLDEST FIRST, so
		// it is collected and then walked backwards. Feeding it in file order
		// would make the blob's most recent records its least recently seen,
		// and the cap would then evict exactly the ones it exists to keep.
		tl::vector<record> old_records;
		merge_set merged;
		const blob_status old_status = read_records(
			std::span<const std::byte>{old_bytes.data(), old_bytes.size()},
			[&old_records](const record& one) { old_records.push_back(one); });

		// NOT OURS - and re-derived here rather than trusted from `open`,
		// because the file may have BECOME somebody else's since. ADR-0010's
		// rule is unconditional: the session simply runs without Tier 1.
		if (old_status == blob_status::unknown_identifier) {
			out.status = vacuum_status::refused;
			break;
		}
		// Ours, and unreadable. `vacuum.h` argues the policy: rebuild, but move
		// the broken file aside first, under the lock in step 3. It contributes
		// no records - there is no safe way to read them - so `merged` holds
		// only the log and the session, which are exactly what is not lost.
		const bool corrupt = old_status == blob_status::corrupt;

		// OLDEST SOURCE FIRST AND OLDEST RECORD FIRST WITHIN IT, so that
		// `merge_set`'s promotion and its tie-break both mean what the merge
		// walk means by "newer": the blob, then the log (which is already in
		// append order), then this session.
		//
		// AN IMPORT IS INTERLEAVED BY ITS OWN TIMESTAMPS (#251): before each of
		// lesh's records goes in, every imported record no newer than it does,
		// so an imported run ranks where its time puts it among lesh's - and a
		// tie goes to lesh's, which is added after. Whatever is newer than all
		// of lesh's history goes in last. Clock skew in lesh's own sources makes
		// this a merge by position rather than a sort, which is the point: it
		// never reorders lesh's history, only places the import inside it.
		std::size_t next_import = 0;
		using source = merge_set::source;
		const auto add_lesh = [&](const record& one, source from) {
			while (next_import < request.imported.size()
			       && request.imported[next_import].when <= one.when)
				merged.add(request.imported[next_import++], source::imported);
			merged.add(one, from);
		};
		for (std::size_t at = old_records.size(); at-- > 0;)
			add_lesh(old_records[at], source::blob);
		out.foreign_frames.clear();
		(void)for_each(std::span<const std::byte>{log_bytes.data(), log_bytes.size()},
		               [&](const record& one) { add_lesh(one, source::fresh); },
		               &out.foreign_frames);
		for (const record& one : request.session)
			add_lesh(one, source::fresh);
		while (next_import < request.imported.size())
			merged.add(request.imported[next_import++], source::imported);

		const tl::vector<record> keeping =
			merged.finish(request.cap, out.evicted, out.imported_kept);

		blob_writer writer;
		if (const int failed = write_all(temp.fd(), writer.build(std::span<const record>{keeping.data(), keeping.size()})); failed != 0) {
			out.error = failed;
			break;
		}
		if (!sync_to_disk(temp.fd())) {
			out.error = errno;
			break;
		}
		fire(vacuum_step::temp_built);

		// --- Step 3: lock, and see whether the target moved ------------------
		//
		// THE LOCK COMES BEFORE THE CHECK AND IS HELD PAST THE RENAME, which is
		// the only ordering that works: checking first would leave a window in
		// which a sibling renames between our check and our own rename, and
		// dropping the lock before renaming would leave the same window at the
		// other end. And the check is on the PATH, not on the descriptor - the
		// descriptor still names the old inode however many times it has been
		// renamed over.
		const locked_target target_after{request.data_path};
		if (target_after.busy()) {
			// Another shell is vacuuming now. The caller's give-up path
			// appends instead, and the next period rewrites.
			out.error = EWOULDBLOCK;
			break;
		}
		const file_id_t after = file_id_of_path(request.data_path);
		if (target_after.fd() < 0 && after != k_invalid_file_id) {
			// There, and not openable now: not a file to rename over.
			out.error = EACCES;
			break;
		}

		// fish's condition, and the second half of it matters: a target that is
		// GONE is not a target somebody is defending. Nothing there is nothing
		// to lose by renaming ours into place.
		//
		// THE SECOND HALF IS ALSO WHAT CARRIES "nothing there before, nothing
		// there now" (#195). `file_id_equal` refuses to call two failed `stat`s
		// a match - the absence of evidence is not evidence - so the "gone"
		// disjunct, and not the comparison, is what lets a first vacuum on a
		// fresh machine proceed. The outcome is the one the stub gave.
		if (!(file_id_equal(after, before) || after == k_invalid_file_id)) {
			++out.retries;
			continue;
		}
		fire(vacuum_step::target_locked);

		if (corrupt) {
			// UNDER THE LOCK, and before the rename that would otherwise
			// destroy it. A failure here is not fatal to the vacuum - the file
			// is unreadable either way - but it does cancel the rebuild, on
			// the principle that we only overwrite what we could preserve.
			out.corrupt_path = aside_path(request.data_path);
			if (::rename(c_path{request.data_path}.c_str(), out.corrupt_path.c_str()) != 0) {
				out.error = errno;
				out.corrupt_path.clear();
				break;
			}
			out.corrupt_moved_aside = true;
		}

		// --- Step 4: the original's ownership and mode (fish #2355) ----------
		//
		// Somebody's first command in a session may have been `sudo -E`, which
		// leaves a root-owned `history.data` in the user's directory; a rewrite
		// that quietly reset it to the current process's uid and umask would be
		// a permissions change the user never asked for. A failed `stat` is the
		// case fish names too, and the answer is the same: hope the defaults
		// are right, because there is nothing better to copy from.
		struct ::stat original {};
		if (target_after.fd() >= 0 && ::fstat(target_after.fd(), &original) == 0) {
			(void)::fchown(temp.fd(), original.st_uid, original.st_gid);
			// The permission bits only: `fchmod` is specified on those, and
			// handing it `S_IFREG` back is a portability bet with nothing to
			// win.
			(void)::fchmod(temp.fd(), original.st_mode & 07777);
		}
		fire(vacuum_step::ownership_copied);

		// --- Step 5: slide it into place -------------------------------------
		if (::rename(temp.path().c_str(), c_path{request.data_path}.c_str()) != 0) {
			out.error = errno;
			break;
		}
		temp.released();
		out.status = vacuum_status::renamed;
		out.records_written = keeping.size();
		done = true;
		// STILL UNDER THE LOCK, which `~locked_target` drops at the end of this
		// iteration - the whole point of holding it past the rename.
		fire(vacuum_step::renamed);
	}

	if (done) {
		// The lock is let go: a sibling need not wait for the disk.
		out.directory_synced = sync_directory_of(request.data_path);
		fire(vacuum_step::directory_synced);
	}

	// --- Step 6 --------------------------------------------------------------
	temp.discard();
	fire(vacuum_step::temp_unlinked);
	return out;
}

} // namespace lesh::ui::history
