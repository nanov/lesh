#include "ui/history/directories.h"

#include "ui/history/locking.h"
#include "ui/history/log.h"
#include "substrate/numeric.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/decimal.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui::history {

namespace {

enum class frame_kind : std::uint8_t {
	visit = 1,
	import = 2,
	remove = 3,
};

// kind (1) + when (8); an import adds its rank (8). The path is the rest.
constexpr std::size_t k_visit_header = 9;
constexpr std::size_t k_import_header = 17;

constexpr std::uint64_t k_hour = 60 * 60;
constexpr std::uint64_t k_day = 24 * k_hour;
constexpr std::uint64_t k_week = 7 * k_day;

// When the log holds this many frames more than the table has entries, the
// next commit compacts it. A visit frame is ~70 bytes, so the floor is a few
// hundred kilobytes of log - read whole at every shell's start.
constexpr std::size_t k_compaction_floor = 4096;

[[nodiscard]] std::uint64_t fnv1a(std::string_view bytes) noexcept {
	std::uint64_t hash = 0xcbf2'9ce4'8422'2325ull;
	for (const char c : bytes) {
		hash ^= static_cast<unsigned char>(c);
		hash *= 0x0100'0000'01b3ull;
	}
	return hash;
}

void put_u64(tl::vector<std::byte>& out, std::uint64_t value) {
	for (int shift = 0; shift < 64; shift += 8)
		out.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
}

[[nodiscard]] std::uint64_t get_u64(const std::byte* at) noexcept {
	std::uint64_t value = 0;
	for (int i = 7; i >= 0; --i)
		value = (value << 8) | std::to_integer<std::uint8_t>(at[i]);
	return value;
}

[[nodiscard]] bool acceptable_path(std::string_view path) noexcept {
	// zoxide's `is_excluded` refuses `\n` and `\r` (its file is line-based);
	// lesh's is not, but a database that must round-trip through zoxide's own
	// format and through `z -l`'s lines keeps the same rule. Absolute, because
	// a relative `$PWD` names nothing.
	return !path.empty() && path.front() == '/'
	       && path.find_first_of("\n\r") == std::string_view::npos;
}

[[nodiscard]] bool is_directory(const tl::small_string& path) noexcept {
	// zoxide's `fs::metadata(..).is_dir()`: follows symlinks.
	struct ::stat st{};
	return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

[[nodiscard]] bool write_all(int fd, std::span<const std::byte> bytes) noexcept {
	// ONE `write` FOR A FRAME, for `log.h`'s reason: an `O_APPEND` write lands
	// whole against every other appender. A short write is not finished - the
	// torn frame stays and every reader resyncs past it.
	::ssize_t written = -1;
	do {
		written = ::write(fd, bytes.data(), bytes.size());
	} while (written == -1 && errno == EINTR);
	return written == static_cast<::ssize_t>(bytes.size());
}

[[nodiscard]] bool make_directory(const tl::small_string& path) {
	// `mkdir -p`, 0700 for the last component as the history's `open` does.
	for (std::size_t at = 1; at <= path.size(); ++at) {
		if (at != path.size() && path[at] != '/')
			continue;
		const tl::small_string prefix = path.substr(0, at);
		if (::mkdir(prefix.c_str(), at == path.size() ? 0700 : 0755) != 0 && errno != EEXIST)
			return false;
	}
	struct ::stat st{};
	return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

// ---------------------------------------------------------------------------
// zoxide's rules
// ---------------------------------------------------------------------------

double frecency(double rank, std::uint64_t last_accessed, std::uint64_t now) noexcept {
	const std::uint64_t age = now > last_accessed ? now - last_accessed : 0;
	if (age < k_hour)
		return rank * 4.0;
	if (age < k_day)
		return rank * 2.0;
	if (age < k_week)
		return rank * 0.5;
	return rank * 0.25;
}

namespace {

// `rfind`, behind a forward `find`. libc++'s `rfind` of a multi-byte needle is
// a naive backward scan, which made a MISS - every path tested, none matching -
// cost 4x a hit over 10k directories; `find` is `memchr`-driven and answers a
// miss fast, and a hit's `rfind` usually stops near the end of the path.
[[nodiscard]] std::size_t last_occurrence(std::string_view hay, std::string_view needle) noexcept {
	if (hay.find(needle) == std::string_view::npos)
		return std::string_view::npos;
	return hay.rfind(needle);
}

} // namespace

bool matches_keywords(std::string_view path, std::span<const tl::small_string> words) noexcept {
	return matches_keywords(path, words, std::span<std::size_t>{});
}

bool matches_keywords(std::string_view path, std::span<const tl::small_string> words,
                      std::span<std::size_t> starts) noexcept {
	const bool record = starts.size() >= words.size();
	if (words.empty())
		return true;
	// The LAST word first, and its LAST occurrence: nothing after it may be a
	// separator, which is "it matches within the last component".
	const tl::small_string& last = words.back();
	const std::size_t at = last_occurrence(path, last);
	if (at == std::string_view::npos)
		return false;
	if (path.find('/', at + last.size()) != std::string_view::npos)
		return false;
	if (record)
		starts[words.size() - 1] = at;
	path = path.substr(0, at);
	// Then every earlier word, right to left, each strictly before the one after
	// it - which is "in order" and is why `foo o bar` does not match `/foo/bar`.
	for (std::size_t i = words.size() - 1; i-- > 0;) {
		const std::size_t found = last_occurrence(path, words[i]);
		if (found == std::string_view::npos)
			return false;
		if (record)
			starts[i] = found;
		path = path.substr(0, found);
	}
	return true;
}

void fold_case(std::string_view in, tl::small_string& out) {
	out.assign(in);
	for (char& c : out)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
}

// ---------------------------------------------------------------------------
// The table
// ---------------------------------------------------------------------------

directory_store::directory_store() = default;

directory_store::~directory_store() {
	if (_fd >= 0)
		::close(_fd);
}

std::uint32_t directory_store::find(std::string_view path, std::uint64_t hash) const noexcept {
	if (_slots.empty())
		return UINT32_MAX;
	const std::size_t mask = _slots.size() - 1;
	for (std::size_t i = hash & mask;; i = (i + 1) & mask) {
		const std::uint32_t slot = _slots[i];
		if (slot == 0)
			return UINT32_MAX;
		const entry_t& one = _entries[slot - 1];
		if (one.hash == hash && one.path == path)
			return slot - 1;
	}
}

void directory_store::rebuild_index() {
	std::fill(_slots.begin(), _slots.end(), 0u);
	const std::size_t mask = _slots.size() - 1;
	for (std::size_t index = 0; index < _entries.size(); ++index) {
		std::size_t i = _entries[index].hash & mask;
		while (_slots[i] != 0)
			i = (i + 1) & mask;
		_slots[i] = static_cast<std::uint32_t>(index + 1);
	}
}

std::uint32_t directory_store::insert(std::string_view path, std::uint64_t hash, double rank,
                                      std::uint64_t last_accessed) {
	// Load at most one half, so a probe is short and a miss ends early.
	if ((_entries.size() + 1) * 2 > _slots.size()) {
		_slots.assign(std::max<std::size_t>(64, _slots.size() * 2), 0u);
		++_index_growths;
		rebuild_index();
	}
	entry_t& one = _entries.emplace_back();
	one.path.assign(path);
	fold_case(path, one.folded);
	one.rank = rank;
	one.last_accessed = last_accessed;
	one.hash = hash;
	const std::size_t mask = _slots.size() - 1;
	std::size_t i = hash & mask;
	while (_slots[i] != 0)
		i = (i + 1) & mask;
	const auto index = static_cast<std::uint32_t>(_entries.size() - 1);
	_slots[i] = index + 1;
	return index;
}

void directory_store::remove_at(std::uint32_t index) {
	_total -= _entries[index].rank;
	if (index + 1 != _entries.size())
		_entries[index] = std::move(_entries.back());
	_entries.pop_back();
	rebuild_index();
}

void directory_store::clear_table() {
	_entries.clear();
	std::fill(_slots.begin(), _slots.end(), 0u);
	_total = 0;
	// Every caller re-reads the log from zero, which finds them again.
	_foreign.clear();
	_foreign_frames = 0;
}

void directory_store::age() {
	// zoxide's `Database::age`, to the iteration order: the total is summed
	// fresh, scaled to 90% of the limit, and walked from the back with
	// `swap_remove`, so the survivors sit where zoxide's would.
	double sum = 0;
	for (const entry_t& one : _entries)
		sum += one.rank;
	_total = sum;
	if (sum <= k_directory_max_age)
		return;
	const double factor = 0.9 * k_directory_max_age / sum;
	for (std::size_t index = _entries.size(); index-- > 0;) {
		_entries[index].rank *= factor;
		if (_entries[index].rank < 1.0) {
			if (index + 1 != _entries.size())
				_entries[index] = std::move(_entries.back());
			_entries.pop_back();
		}
	}
	rebuild_index();
	_total = 0;
	for (const entry_t& one : _entries)
		_total += one.rank;
}

std::optional<std::pair<double, std::uint64_t>> directory_store::entry(std::string_view path) const {
	const std::uint32_t index = find(path, fnv1a(path));
	if (index == UINT32_MAX)
		return std::nullopt;
	return std::pair{_entries[index].rank, _entries[index].last_accessed};
}

// ---------------------------------------------------------------------------
// The fold
// ---------------------------------------------------------------------------

bool directory_store::fold(std::span<const std::byte> payload) {
	if (payload.size() < k_visit_header)
		return false;
	const auto kind = static_cast<frame_kind>(std::to_integer<std::uint8_t>(payload[0]));
	const std::uint64_t when = get_u64(payload.data() + 1);
	std::size_t header = k_visit_header;
	double rank = 0;
	if (kind == frame_kind::import) {
		if (payload.size() < k_import_header)
			return false;
		rank = std::bit_cast<double>(get_u64(payload.data() + 9));
		if (!std::isfinite(rank) || rank < 0)
			return false;
		header = k_import_header;
	} else if (kind != frame_kind::visit && kind != frame_kind::remove) {
		return false;
	}
	const std::string_view path{reinterpret_cast<const char*>(payload.data() + header),
	                            payload.size() - header};
	if (!acceptable_path(path))
		return false;

	const std::uint64_t hash = fnv1a(path);
	const std::uint32_t index = find(path, hash);
	switch (kind) {
	case frame_kind::visit:
		// zoxide's `add_update`: one more, and now is the last access.
		if (index == UINT32_MAX) {
			insert(path, hash, 1.0, when);
		} else {
			_entries[index].rank += 1.0;
			_entries[index].last_accessed = when;
		}
		_total += 1.0;
		// zoxide ages on every `add`; the running total is the cheap gate, and
		// `age` re-sums before it believes it.
		if (_total > k_directory_max_age)
			age();
		break;
	case frame_kind::import:
		// MAX, both fields: the merge that makes a second import a no-op and
		// never lowers what this shell's own visits earned.
		if (index == UINT32_MAX) {
			insert(path, hash, rank, when);
			_total += rank;
		} else {
			entry_t& one = _entries[index];
			if (rank > one.rank) {
				_total += rank - one.rank;
				one.rank = rank;
			}
			one.last_accessed = std::max(one.last_accessed, when);
		}
		break;
	case frame_kind::remove:
		if (index != UINT32_MAX)
			remove_at(index);
		break;
	}
	return true;
}

// ---------------------------------------------------------------------------
// The file
// ---------------------------------------------------------------------------

void directory_store::encode_visit(std::string_view path, std::uint64_t now) {
	_payload.clear();
	_payload.push_back(static_cast<std::byte>(frame_kind::visit));
	put_u64(_payload, now);
	const auto* bytes = reinterpret_cast<const std::byte*>(path.data());
	_payload.append(bytes, path.size());
}

void directory_store::encode_import(std::string_view path, double rank,
                                    std::uint64_t last_accessed) {
	_payload.clear();
	_payload.push_back(static_cast<std::byte>(frame_kind::import));
	put_u64(_payload, last_accessed);
	put_u64(_payload, std::bit_cast<std::uint64_t>(rank));
	const auto* bytes = reinterpret_cast<const std::byte*>(path.data());
	_payload.append(bytes, path.size());
}

void directory_store::encode_remove(std::string_view path) {
	_payload.clear();
	_payload.push_back(static_cast<std::byte>(frame_kind::remove));
	put_u64(_payload, 0);
	const auto* bytes = reinterpret_cast<const std::byte*>(path.data());
	_payload.append(bytes, path.size());
}

directory_open_report directory_store::open(const tl::small_string& directory) {
	directory_open_report out;
	if (_fd >= 0) {
		::close(_fd);
		_fd = -1;
	}
	_watch.close();
	clear_table();
	if (!make_directory(directory)) {
		out.directory_unusable = true;
		return out;
	}
	_directory = directory;
	_log_path = directory + "/" + k_file_name;
	reopen();
	out.log_writable = _fd >= 0;
	out.watching = _watch.is_open();
	out.entries = _entries.size();
	out.frames = _frames;
	return out;
}

bool directory_store::still_the_log() const noexcept {
	struct ::stat by_fd{};
	struct ::stat by_name{};
	if (::fstat(_fd, &by_fd) != 0 || ::stat(_log_path.c_str(), &by_name) != 0)
		return false;
	return by_fd.st_dev == by_name.st_dev && by_fd.st_ino == by_name.st_ino;
}

void directory_store::reopen() {
	if (_fd >= 0)
		::close(_fd);
	clear_table();
	_offset = 0;
	_frames = 0;
	// ONE DESCRIPTOR FOR BOTH SIDES: `O_APPEND` puts every write at the end
	// whatever the offset, and `pread` reads the tail without moving it. CLOEXEC
	// because every command line forks.
	_fd = ::open(_log_path.c_str(), O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	if (_fd < 0) {
		_watch.close();
		return;
	}
	// The log's contents (a sibling's append) and the directory's entries (a
	// sibling's compaction renames a new log over this one, which the old inode
	// never hears). Either refusal leaves a store that `stat`s on every use.
	if (_watch.open()
	    && !(_watch.add_directory(_directory.c_str()) && _watch.add_file(_fd, _log_path.c_str())))
		_watch.close();
	read_tail();
}

void directory_store::read_tail() {
	struct ::stat st{};
	if (::fstat(_fd, &st) != 0)
		return;
	const auto size = static_cast<std::size_t>(st.st_size);
	if (size < _offset) {
		// Shorter than what was taken: not something any writer does, so the
		// fold is no longer the file's - start again.
		clear_table();
		_offset = 0;
		_frames = 0;
		++_rereads;
	}
	if (size == _offset)
		return;
	_read.resize(size - _offset);
	std::size_t got = 0;
	while (got < _read.size()) {
		const ::ssize_t n = ::pread(_fd, _read.data() + got, _read.size() - got,
		                            static_cast<::off_t>(_offset + got));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += static_cast<std::size_t>(n);
	}
	const std::span<const std::byte> bytes{_read.data(), got};
	const log_scan scan = for_each_frame(bytes, [this](std::uint8_t version,
	                                                   std::span<const std::byte> payload) {
		// A frame of another version, or one this build cannot read, is still a
		// frame: walked over by its length, never resynced through - and KEPT,
		// byte for byte, because a compaction by this build must not erase what
		// a newer one wrote. Re-encoding the same version and payload gives the
		// same length and CRC, so the copy is the frame verbatim.
		if (version != k_directory_log_version || !fold(payload)) {
			encode_frame(_foreign, payload, version);
			++_foreign_frames;
			return frame_verdict::skipped;
		}
		return frame_verdict::taken;
	});
	// Only past whole frames: a torn tail - a sibling mid-write on a lockless
	// filesystem - is read again, whole, next time.
	_offset += got - scan.tail_bytes;
	_frames += scan.frames + scan.skipped_frames;
}

void directory_store::commit(double lock_wait) {
	if (_fd < 0) {
		// Memory only: the frames are folded as if they had been read back.
		(void)for_each_frame(std::span<const std::byte>{_framed},
		                     [this](std::uint8_t, std::span<const std::byte> payload) {
			                     (void)fold(payload);
			                     return frame_verdict::taken;
		                     });
		_framed.clear();
		return;
	}
	// WHAT AN EARLIER COMMIT COULD NOT WRITE GOES FIRST (#265), so the log keeps
	// this session's frames in the order they were made.
	_pending.append(_framed.data(), _framed.size());
	_framed.clear();
	// A FEW TRIES AND NOT 1024: a retry means a sibling compacted between our
	// open and our lock, which a sibling does once per thousands of visits.
	for (int attempt = 0; attempt < 4 && _fd >= 0; ++attempt) {
		const int held = _fd;
		const lock_result lock = lock_exclusive(held, lock_wait);
		if (lock == lock_result::busy) {
			// A SIBLING HOLDS IT - compacting, most likely, in which case the
			// log this descriptor names is about to be renamed away and a write
			// now would land in an unlinked inode (#366). Pending, like the
			// exhausted retries below; the next commit or refresh tries again.
			return;
		}
		const bool locked = lock == lock_result::held;
		if (!still_the_log()) {
			if (locked)
				unlock(held);
			++_rereads;
			reopen();
			continue;
		}
		const bool written = write_all(held, _pending);
		// Ours, and any sibling's that landed before it, in file order.
		read_tail();
		if (!written)
			(void)for_each_frame(std::span<const std::byte>{_pending},
			                     [this](std::uint8_t, std::span<const std::byte> payload) {
				                     (void)fold(payload);
				                     return frame_verdict::taken;
			                     });
		// Carried frames are part of the compacted log too, so they count on
		// the table's side: a log of them alone never compacts every commit.
		if (_frames > std::max(k_compaction_floor, 4 * (_entries.size() + _foreign_frames)))
			compact_locked();
		if (locked)
			unlock(held);
		if (held != _fd)
			::close(held);
		_pending.clear();
		return;
	}
	// COULD NOT HOLD THE LOG STILL: siblings compacted on every try (#265). The
	// frames stay PENDING and go out ahead of the next commit or refresh. They
	// are not folded now: the table is a fold of the file, the next reopen clears
	// it - which is how a visit folded "in memory only" used to vanish - and a
	// fold now plus the read of the same frames once written would count twice.
	// A log that could not even be reopened is memory-only from here, and that is
	// the one case the table takes them directly.
	if (_fd >= 0)
		return;
	(void)for_each_frame(std::span<const std::byte>{_pending},
	                     [this](std::uint8_t, std::span<const std::byte> payload) {
		                     (void)fold(payload);
		                     return frame_verdict::taken;
	                     });
	_pending.clear();
}

void directory_store::compact_locked() {
	// THE TABLE AS IMPORT FRAMES, in table order: a fold of the new file from
	// empty inserts them in this order with these ranks, so every sibling that
	// re-reads it holds exactly this table - including the order aging walks.
	tl::vector<std::byte> out;
	out.reserve(_entries.size() * 80);
	for (const entry_t& one : _entries) {
		encode_import(one.path, one.rank, one.last_accessed);
		encode_frame(out, _payload, k_directory_log_version);
	}
	// THEN EVERY FRAME THIS BUILD SKIPPED, verbatim and in their order. A newer
	// lesh's frames mean nothing to this table, so this build cannot fold them
	// into it - but dropping them would have an older binary erase a newer
	// one's history. Their place relative to the table is lost, which nothing
	// can avoid: the table they were interleaved with is now one frame each.
	out.append(_foreign.data(), _foreign.size());
	tl::small_string temp = _log_path + ".compact.";
	temp.append(tl::decimal{::getpid()});
	const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	const bool written = write_all(fd, out);
	const bool closed = ::close(fd) == 0;
	if (!written || !closed || ::rename(temp.c_str(), _log_path.c_str()) != 0) {
		::unlink(temp.c_str());
		return;
	}
	if (_compaction_hook)
		_compaction_hook();
	const int fresh = ::open(_log_path.c_str(), O_RDWR | O_APPEND | O_CLOEXEC);
	if (fresh < 0)
		return;
	// The caller holds the old descriptor's lock and closes it after the unlock;
	// a sibling waiting on that lock finds a different inode and re-reads.
	_fd = fresh;
	_offset = out.size();
	_frames = _entries.size() + _foreign_frames;
	_total = 0;
	for (const entry_t& one : _entries)
		_total += one.rank;
	++_compactions;
	// THE WATCH IS ARMED FIRST AND THE TAIL READ AFTER, so no append goes
	// unseen. The new name has been the log since the rename, and a sibling
	// that already moved to it holds no lock this store holds: its append can
	// land at any point from the rename on. One that landed before the watch
	// existed raised no event this store will drain, so the read below takes
	// it; one after it raises an event. Arming last left a window in which a
	// visit sat in the file unseen until some later, unrelated event.
	if (_watch.open()
	    && !(_watch.add_directory(_directory.c_str()) && _watch.add_file(_fd, _log_path.c_str())))
		_watch.close();
	read_tail();
}

void directory_store::compact_now() {
	if (_fd < 0)
		return;
	const int held = _fd;
	const lock_result lock = lock_exclusive(held, k_lock_wait_seconds);
	if (lock == lock_result::busy)
		return;
	const bool locked = lock == lock_result::held;
	if (still_the_log()) {
		read_tail();
		compact_locked();
	}
	if (locked)
		unlock(held);
	if (held != _fd)
		::close(held);
}

void directory_store::refresh() {
	if (_fd < 0)
		return;
	// A visit a commit gave up on (#265) goes out now, and the commit reads the
	// tail - every sibling's frame with it. The watch is drained as usual below,
	// which costs a tail read of nothing new.
	// ONE TRY AND NO WAIT: a refresh runs on the query path, and a lock that is
	// still busy leaves the visit pending for the next one.
	if (!_pending.empty()) {
		_framed.clear();
		commit(0.0);
	}
	// THE WATCH SAYS WHETHER TO LOOK. Nothing fired: no syscall beyond the drain.
	if (_watch.is_open() && _watch.drain() == 0)
		return;
	if (!still_the_log()) {
		++_rereads;
		reopen();
		return;
	}
	read_tail();
}

// ---------------------------------------------------------------------------
// The verbs
// ---------------------------------------------------------------------------

void directory_store::visit(std::string_view path, std::uint64_t now, std::string_view excluded) {
	if (!acceptable_path(path))
		return;
	_framed.clear();
	if (!excluded.empty() && path == excluded) {
		// zoxide's `add` of an excluded path REMOVES it.
		if (find(path, fnv1a(path)) == UINT32_MAX)
			return;
		encode_remove(path);
	} else {
		encode_visit(path, now);
	}
	encode_frame(_framed, _payload, k_directory_log_version);
	if (_gate != nullptr && _fd >= 0 && !_gate(_gate_userdata)) {
		_pending.append(_framed.data(), _framed.size());
		_framed.clear();
		return;
	}
	commit(k_lock_wait_seconds);
}

void directory_store::query(const directory_query& question,
                            tl::function_ref<bool(std::string_view, double)> fn) {
	refresh();
	_words.resize(question.words.size());
	for (std::size_t i = 0; i < question.words.size(); ++i)
		fold_case(question.words[i], _words[i]);

	_candidates.clear();
	for (std::size_t index = 0; index < _entries.size(); ++index) {
		const entry_t& one = _entries[index];
		if (matches_keywords(one.folded, _words))
			_candidates.push_back({frecency(one.rank, one.last_accessed, question.now),
			                       one.last_accessed, static_cast<std::uint32_t>(index)});
	}
	// A HEAP, NOT A SORT: `z` wants the first existing match and stops, so the
	// cost is one O(n) heapify plus log n per directory it looks at.
	const auto worse = [](const candidate& a, const candidate& b) {
		if (a.score != b.score)
			return a.score < b.score;
		if (a.last_accessed != b.last_accessed)
			return a.last_accessed < b.last_accessed;
		return a.index > b.index;
	};
	std::make_heap(_candidates.begin(), _candidates.end(), worse);

	_drops.clear();
	const std::uint64_t expired =
		question.now > k_directory_ttl_seconds ? question.now - k_directory_ttl_seconds : 0;
	while (!_candidates.empty()) {
		std::pop_heap(_candidates.begin(), _candidates.end(), worse);
		const candidate best = _candidates.back();
		_candidates.pop_back();
		const entry_t& one = _entries[best.index];
		// zoxide checks existence LAST and only for what it is about to yield.
		if (question.existing_only && !is_directory(one.path)) {
			if (one.last_accessed < expired)
				_drops.push_back(one.path);
			continue;
		}
		if (!fn(one.path, best.score))
			break;
	}

	if (_drops.empty())
		return;
	_framed.clear();
	for (const tl::small_string& gone : _drops) {
		encode_remove(gone);
		encode_frame(_framed, _payload, k_directory_log_version);
	}
	commit(0.0);  // the query path: drops are not worth a wait
}

jump_outcome directory_store::best(const directory_query& question, std::string_view exclude,
                                   tl::small_string& out) {
	// zoxide's `query_first`: nothing at all is "no match found"; only the
	// current directory is "you are already in the only match".
	bool any = false;
	bool found = false;
	query(question, [&](std::string_view path, double) {
		any = true;
		if (path == exclude)
			return true;
		out.assign(path);
		found = true;
		return false;
	});
	if (found)
		return jump_outcome::found;
	return any ? jump_outcome::only_excluded : jump_outcome::no_match;
}

directory_import_report directory_store::import(std::span<const imported_directory> rows,
                                                std::string_view excluded) {
	directory_import_report report;
	refresh();
	_framed.clear();
	for (const imported_directory& row : rows) {
		++report.read;
		if (!acceptable_path(row.path) || (!excluded.empty() && row.path == excluded)
		    || !std::isfinite(row.rank) || row.rank < 0) {
			++report.skipped;
			continue;
		}
		const std::uint32_t index = find(row.path, fnv1a(row.path));
		if (index == UINT32_MAX) {
			++report.added;
		} else if (row.rank > _entries[index].rank
		           || row.last_accessed > _entries[index].last_accessed) {
			++report.raised;
		} else {
			++report.unchanged;
			continue;
		}
		encode_import(row.path, row.rank, row.last_accessed);
		encode_frame(_framed, _payload, k_directory_log_version);
	}
	if (!_framed.empty())
		commit(k_lock_wait_seconds);
	return report;
}

// ---------------------------------------------------------------------------
// zoxide's files
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] std::string_view trim_start(std::string_view s) noexcept {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\v'
	                      || s.front() == '\f'))
		s.remove_prefix(1);
	return s;
}

[[nodiscard]] bool split_word(std::string_view s, std::string_view& word, std::string_view& rest) {
	const std::size_t at = s.find_first_of(" \t\v\f");
	if (at == std::string_view::npos)
		return false;
	word = s.substr(0, at);
	rest = s.substr(at);
	return true;
}

} // namespace

void parse_zoxide_text(std::string_view text, tl::vector<imported_directory>& out,
                       std::size_t& bad) {
	constexpr std::string_view bom = "\xEF\xBB\xBF";
	if (text.starts_with(bom))
		text.remove_prefix(bom.size());
	tl::small_string number;
	while (!text.empty()) {
		const std::size_t end = text.find('\n');
		std::string_view line = text.substr(0, end);
		text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
		if (line.ends_with('\r'))
			line.remove_suffix(1);
		line = trim_start(line);
		if (line.empty())
			continue;

		std::string_view epoch;
		std::string_view rank;
		std::string_view rest;
		if (!split_word(line, epoch, rest) || !split_word(trim_start(rest), rank, rest)) {
			++bad;
			continue;
		}
		const std::string_view path = trim_start(rest);

		imported_directory row;
		// The epoch is digits and nothing else, through the one digit scanner.
		const digit_run when = scan_digits(epoch, 10, UINT64_MAX);
		if (when.consumed == 0 || when.consumed != epoch.size() || when.overflowed) {
			++bad;
			continue;
		}
		char* stop = nullptr;
		number.assign(rank);
		const double value = std::strtod(number.c_str(), &stop);
		if (number.empty() || *stop != '\0' || std::isnan(value) || path.empty()) {
			++bad;
			continue;
		}
		row.last_accessed = when.value;
		// zoxide's MIN_RANK and MAX_RANK, which its reader clamps to.
		row.rank = std::clamp(value, 0.01, 9'999'999.99);
		row.path.assign(path);
		out.push_back(std::move(row));
	}
}

bool parse_zoxide_binary(std::span<const std::byte> bytes, tl::vector<imported_directory>& out) {
	std::size_t at = 0;
	const auto take = [&](std::size_t n, std::uint64_t& value) {
		if (bytes.size() - at < n)
			return false;
		value = 0;
		for (std::size_t i = n; i-- > 0;)
			value = (value << 8) | std::to_integer<std::uint8_t>(bytes[at + i]);
		at += n;
		return true;
	};
	std::uint64_t version = 0;
	std::uint64_t count = 0;
	if (!take(4, version) || version != 3 || !take(8, count))
		return false;
	// Every directory is at least 24 bytes, so a count the file cannot hold is
	// damage rather than a reason to reserve gigabytes.
	if (count > (bytes.size() - at) / 24)
		return false;
	const std::size_t first = out.size();
	for (std::uint64_t i = 0; i < count; ++i) {
		std::uint64_t length = 0;
		if (!take(8, length) || length > bytes.size() - at) {
			out.resize(first);
			return false;
		}
		imported_directory row;
		row.path.assign(reinterpret_cast<const char*>(bytes.data() + at), length);
		at += length;
		std::uint64_t rank_bits = 0;
		std::uint64_t when = 0;
		if (!take(8, rank_bits) || !take(8, when)) {
			out.resize(first);
			return false;
		}
		row.rank = std::bit_cast<double>(rank_bits);
		row.last_accessed = when;
		out.push_back(std::move(row));
	}
	return true;
}

tl::vector<tl::small_string> zoxide_database_candidates(std::string_view zo_data_dir,
                                                    std::string_view xdg_data_home,
                                                    std::string_view home) {
	tl::vector<tl::small_string> out;
	const auto both = [&](const tl::small_string& dir) {
		out.push_back(dir + "/db.txt");
		out.push_back(dir + "/db.zo");
	};
	// `_ZO_DATA_DIR` replaces every default, the legacy one included.
	if (!zo_data_dir.empty()) {
		both(tl::small_string{zo_data_dir});
		return out;
	}
	if (!xdg_data_home.empty() && xdg_data_home.front() == '/')
		both(tl::small_string{xdg_data_home} + "/zoxide");
	else if (!home.empty())
		both(tl::small_string{home} + "/.local/share/zoxide");
#if defined(__APPLE__)
	if (!home.empty())
		out.push_back(tl::small_string{home} + "/Library/Application Support/zoxide/db.zo");
#endif
	return out;
}

} // namespace lesh::ui::history
